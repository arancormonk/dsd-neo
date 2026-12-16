// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <ctype.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/gain_setting.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/lrrp_ports.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/core/udp_comp_ports.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/ecdsa.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_replay_opts.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/io/iq_wav.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/key_profile_ref.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "argv_internal.h"
#include "oneshot_dmr_t3.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <unistd.h>
#include "dsd-neo/core/real_if_settings.h"
#endif

// Local helpers --------------------------------------------------------------
static int dsd_parse_short_opts(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_exit_rc,
                                int* out_chan_csv_cli_seen, unsigned int* out_force_choices);
extern int optind;
extern char* optarg;

/* A command-line value a diagnostic quotes (issue #1037): ` "value"` when dsd_cli_value_is_printable() says the whole
   original value may be shown, nothing otherwise, so a swallowed option (an attached key, an `--api-token=` token) or a
   control sequence is never printed. Use as `"Invalid %s value" CLI_Q " (expected ...)\n", opt, CLI_QA(v)`. */
#define CLI_Q "%s%s%s"
#define CLI_QA(v)                                                                                                      \
    (dsd_cli_value_is_printable(v) ? " \"" : ""), (dsd_cli_value_is_printable(v) ? (v) : ""),                          \
        (dsd_cli_value_is_printable(v) ? "\"" : "")
/* The same, in single quotes (` 'value'`), where the message has always quoted that way. */
#define CLI_QA1(v)                                                                                                     \
    (dsd_cli_value_is_printable(v) ? " '" : ""), (dsd_cli_value_is_printable(v) ? (v) : ""),                           \
        (dsd_cli_value_is_printable(v) ? "'" : "")

static void
cli_set_exit_rc(int* out_exit_rc, int rc) {
    if (out_exit_rc) {
        *out_exit_rc = rc;
    }
}

static int
cli_collect_hex_digits(const char* in, char* out, size_t out_cap, size_t* out_len) {
    if (!in || !out || out_cap == 0) {
        return 0;
    }
    size_t w = 0;
    const char* p = in;
    while (*p && dsd_ascii_isspace((unsigned char)*p)) {
        ++p;
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    for (; *p; ++p) {
        if (dsd_ascii_isspace((unsigned char)*p)) {
            continue;
        }
        if (!isxdigit((unsigned char)*p)) {
            return 0;
        }
        if (w + 1 >= out_cap) {
            return 0;
        }
        out[w++] = *p;
    }
    out[w] = '\0';
    if (out_len) {
        *out_len = w;
    }
    return 1;
}

/* The 16 octets of a --dmr-hytera-ota-key value: 32 hex digits, an optional 0x prefix, whitespace ignored. 0 when it is
   not that; the digits are wiped either way and @p out only on failure. */
static int
cli_parse_hytera_ota_key(const char* text, uint8_t out[16]) {
    char digits[40];
    size_t len = 0;
    const int ok = cli_collect_hex_digits(text, digits, sizeof digits, &len) && len == 32U
                   && dsd_parse_hex_bytes_exact(digits, len, out, 16U) == 0;
    DSD_SECURE_ZERO(digits, sizeof digits);
    if (!ok) {
        DSD_SECURE_ZERO(out, 16U);
    }
    return ok;
}

/* Installs a --dmr-hytera-ota-key value as the session's OTA key (each occurrence replaces the last). 0, with exit
   code 1 and a message naming the grammar, never the value, when it is not 32 hex digits. */
static int
cli_apply_hytera_ota_key(dsd_state* state, const char* text, int* out_exit_rc) {
    uint8_t key[16];
    if (!cli_parse_hytera_ota_key(text, key)) {
        LOG_ERROR("Invalid --dmr-hytera-ota-key value: 32 hex digits expected (optional 0x prefix)\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    dsd_key_set_dmr_ota(state, key);
    DSD_SECURE_ZERO(key, sizeof key);
    return 1;
}

static int
cli_parse_force_algid(const char* text, uint64_t* algid) {
    char hex[3];
    size_t digits = 0;
    return cli_collect_hex_digits(text, hex, sizeof(hex), &digits) && digits > 0
           && dsd_parse_hex_u64_n(hex, digits, algid) == 0;
}

static int
cli_force_algid_changed(const char* previous, const char* next) {
    uint64_t old_value = 0, new_value = 0;
    return previous && cli_parse_force_algid(previous, &old_value) && cli_parse_force_algid(next, &new_value)
           && old_value != new_value;
}

static int
cli_parse_decimal_u32(const char* in, unsigned long* out) {
    if (!in || !out || in[0] == '\0') {
        return 0;
    }
    for (const char* p = in; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return 0;
        }
    }
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(in, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

static int
cli_is_numeric_ipv4_address(const char* in) {
    if (!in || in[0] == '\0') {
        return 0;
    }
    int octets = 0;
    const char* p = in;
    while (*p) {
        if (!isdigit((unsigned char)*p)) {
            return 0;
        }
        unsigned long value = 0;
        int digits = 0;
        while (isdigit((unsigned char)*p)) {
            value = (value * 10UL) + (unsigned long)(*p - '0');
            if (value > 255UL) {
                return 0;
            }
            ++digits;
            ++p;
        }
        if (digits == 0) {
            return 0;
        }
        ++octets;
        if (*p == '.') {
            ++p;
            if (*p == '\0') {
                return 0;
            }
            continue;
        }
        if (*p != '\0') {
            return 0;
        }
    }
    return octets == 4;
}

/* The network-control options (--rtl-udp-control*, --api*) the long-option pre-scan collects and applies after it. */
typedef struct {
    int rtl_udp_seen;
    unsigned long rtl_udp_port;
    const char* rtl_udp_bindaddr;
    const char* api_port;
    const char* api_bind;
    const char* api_token;
    const char* api_token_file;
} cli_net_args;

/* The call recording options (--wav-journal, --record-unknown-only; issue #708) the long-option pre-scan collects and
   applies after it. */
typedef struct {
    const char* wav_journal;
    int record_unknown_only;
} cli_recording_args;

/* First octet of an address cli_is_numeric_ipv4_address() accepted is 127. */
static int
cli_ipv4_is_loopback(const char* in) {
    return in && in[0] == '1' && in[1] == '2' && in[2] == '7' && in[3] == '.';
}

/* One line of 1..cap-1 bytes, trailing whitespace dropped; anything else is not a token. */
static int
cli_read_api_token_file(const char* path, char* out, size_t cap) {
    char opened[2048];
    FILE* fp = dsd_path_fopen_user_read_file(path, opened, sizeof opened);
    if (!fp) {
        return -1;
    }
    char buf[512];
    size_t n = fread(buf, 1U, sizeof buf - 1U, fp);
    const int failed = ferror(fp) || !feof(fp);
    (void)fclose(fp);
    buf[n] = '\0';
    while (n > 0U && (buf[n - 1U] == '\n' || buf[n - 1U] == '\r' || buf[n - 1U] == ' ' || buf[n - 1U] == '\t')) {
        buf[--n] = '\0';
    }
    const int ok = !failed && n > 0U && n < cap && strlen(buf) == n && strpbrk(buf, "\r\n") == NULL;
    if (ok) {
        DSD_MEMCPY(out, buf, n + 1U);
    }
    DSD_SECURE_ZERO(buf, sizeof buf);
    return ok ? 0 : -1;
}

/* An option's session override (#782): 0, or -1 logged when the store refuses it. A numeric option that cannot set its
   variable is refused (issue #1037 D7): the config that reads the variable would run with the value it had. */
static int
cli_env_override(const char* name, const char* value) {
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, name, value) != 0) {
        LOG_ERROR("Could not set %s for this session (%s)\n", name,
                  errno == EINVAL ? "invalid name" : "too many variables changed");
        return -1;
    }
    return 0;
}

/* @p value for a notice: the text that reads back as it exactly, or, when there is none in the thread's rounding mode
   (a value from the environment, which never came through cli_env_override_number()), "%.17g" in the "C" locale. */
static void
cli_notice_number(char* out, size_t out_size, double value) {
    if (dsd_format_double_round_trip_c(out, out_size, value) < 0) {
        (void)dsd_format_double_c(out, out_size, 17, value);
    }
}

/* A numeric option's parsed value as its session override: the shortest text in the "C" locale that reads back as the
   same double, checked by reading it back (dsd_format_double_round_trip_c(); a host rounding mode other than
   to-nearest can make even 17 digits read back as another value). 0, or -1 (logged, exit 1) when it cannot be
   written exactly or set. */
static int
cli_env_override_number(const char* name, double value, int* out_exit_rc) {
    char buf[40];
    const int len = dsd_format_double_round_trip_c(buf, sizeof buf, value);
    if (len < 0 || (size_t)len >= sizeof buf) {
        LOG_ERROR("Could not write %s for this session (the number does not read back as itself)\n", name);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    if (cli_env_override(name, buf) != 0) {
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    return 0;
}

/* The runtime config as the environment and the session's overrides now say, published (dsd_neo_config_init_checked()):
   0, or -1 logged with exit 1 when it cannot be (issue #1037). */
static int
cli_publish_config(int* out_exit_rc) {
    if (dsd_neo_config_init_checked() == 0) {
        return 0;
    }
    LOG_ERROR("Could not publish the runtime config\n");
    cli_set_exit_rc(out_exit_rc, 1);
    return -1;
}

/* @p text as the numeric option @p option takes it, by the value pass's own rule (dsd_cli_parse_number_value()): 1
   with *@p out set, or 0 with the pass's value-free refusal logged and exit 1. @p index is the option's argv index
   for the message, 0 when it is not known (getopt's options). */
static int
cli_number_value(const char* option, int index, const char* text, double* out, int* out_exit_rc) {
    if (dsd_cli_parse_number_value(option, text, out)) {
        return 1;
    }
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    chk.status = DSD_CLI_ARGV_BAD_NUMBER;
    chk.index = index;
    DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", option);
    char msg[192];
    dsd_cli_format_bad_number(&chk, msg, sizeof msg);
    LOG_ERROR("%s\n", msg);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* The P25 timing options the pre-scan applies at each occurrence: the variable the runtime reads (NULL for the grant
   timeout, which the P25 state machine reads from opts), and the notice (NULL for the three nothing reads, issue #1037
   O3). */
static const struct {
    const char* option;
    const char* env;
    const char* notice;
    const char* unit;
} k_p25_timing_options[] = {
    {"--p25-vc-grace", "DSD_NEO_P25_VC_GRACE", "P25: VC grace", "s"},
    {"--p25-min-follow-dwell", "DSD_NEO_P25_MIN_FOLLOW_DWELL", NULL, ""},
    {"--p25-grant-voice-timeout", NULL, "P25: Grant->Voice timeout", "s"},
    {"--p25-mac-hold", "DSD_NEO_P25_MAC_HOLD", "P25: MAC hold", "s"},
    {"--p25-cc-grace", "DSD_NEO_P25_CC_GRACE", "P25: CC grace", "s"},
    {"--p25-force-release-extra", "DSD_NEO_P25_FORCE_RELEASE_EXTRA", NULL, ""},
    {"--p25-force-release-margin", "DSD_NEO_P25_FORCE_RELEASE_MARGIN", NULL, ""},
    {"--p25-p1-err-hold-pct", "DSD_NEO_P25P1_ERR_HOLD_PCT", "P25p1: Error-hold threshold", "%"},
    {"--p25-p1-err-hold-sec", "DSD_NEO_P25P1_ERR_HOLD_S", "P25p1: Error-hold seconds", "s"},
};

/* The opts field a P25 timing option also keeps, or NULL (MAC hold and CC grace live in the runtime config only). */
static double*
cli_p25_timing_field(dsd_opts* opts, const char* option) {
    if (strcmp(option, "--p25-vc-grace") == 0) {
        return &opts->p25_vc_grace_s;
    }
    if (strcmp(option, "--p25-min-follow-dwell") == 0) {
        return &opts->p25_min_follow_dwell_s;
    }
    if (strcmp(option, "--p25-grant-voice-timeout") == 0) {
        return &opts->p25_grant_voice_to_s;
    }
    if (strcmp(option, "--p25-force-release-extra") == 0) {
        return &opts->p25_force_release_extra_s;
    }
    if (strcmp(option, "--p25-force-release-margin") == 0) {
        return &opts->p25_force_release_margin_s;
    }
    if (strcmp(option, "--p25-p1-err-hold-pct") == 0) {
        return &opts->p25_p1_err_hold_pct;
    }
    if (strcmp(option, "--p25-p1-err-hold-sec") == 0) {
        return &opts->p25_p1_err_hold_s;
    }
    return NULL;
}

static int
cli_p25_timing_row(const char* option) {
    for (size_t k = 0; k < sizeof k_p25_timing_options / sizeof k_p25_timing_options[0]; k++) {
        if (strcmp(option, k_p25_timing_options[k].option) == 0) {
            return (int)k;
        }
    }
    return -1;
}

/* One occurrence of the P25 timing option @p option at argv index @p index, its value @p text: checked, kept in opts
   where the option keeps it, set for the session, and said. 1, or 0 refused (logged, exit 1). */
static int
cli_apply_p25_timing(dsd_opts* opts, const char* option, int index, const char* text, int* out_exit_rc) {
    const int row = cli_p25_timing_row(option);
    if (row < 0) {
        return 0;
    }
    const char* env = k_p25_timing_options[row].env;
    double v = 0.0;
    if (!cli_number_value(option, index, text, &v, out_exit_rc)
        || (env != NULL && cli_env_override_number(env, v, out_exit_rc) != 0)) {
        return 0;
    }
    if (strcmp(option, "--p25-grant-voice-timeout") == 0 && !(v > 0.0)) {
        v = 3.0; /* an explicit 0 is the default it has always meant, told from no option (issue #1037 D5) */
    }
    double* field = cli_p25_timing_field(opts, option);
    if (field != NULL) {
        *field = v;
    }
    if (k_p25_timing_options[row].notice == NULL) {
        LOG_INFO("NOTICE: %s has no effect and will be removed\n", option);
    } else {
        char shown[40];
        cli_notice_number(shown, sizeof shown, v); /* the value applied */
        LOG_INFO("NOTICE: %s set to %s%s (CLI).\n", k_p25_timing_options[row].notice, shown,
                 k_p25_timing_options[row].unit);
    }
    return 1;
}

/* Room for an API option's environment fallback, terminator included. A longer value is refused, never cut: a cut
   token-file path would name another file. */
#define CLI_API_ENV_CAP DSD_ENV_PATH_MAX

/* An option's CLI value, else (when @p use_env) its non-empty environment fallback, copied into @p env_buf
   (CLI_API_ENV_CAP bytes), in *out (NULL when neither is set); *src names the one used. -1, logged, when the fallback
   does not fit; its text is never printed, since it may be the token. */
static int
cli_api_value(const char* cli, const char* cli_name, const char* env_name, int use_env, const char** src, char* env_buf,
              const char** out) {
    *src = cli_name;
    *out = cli;
    if (cli || !use_env) {
        return 0;
    }
    *src = env_name;
    errno = 0;
    const char* value = dsd_env_read(env_name, env_buf, CLI_API_ENV_CAP);
    if (!value && errno == ERANGE) {
        LOG_ERROR("%s is too long (at most %u bytes)\n", env_name, (unsigned)(CLI_API_ENV_CAP - 1));
        return -1;
    }
    *out = (value && value[0] != '\0') ? value : NULL;
    return 0;
}

static int
cli_resolve_api_port(dsd_opts* opts, const char* cli) {
    const char* src = NULL;
    char env_buf[CLI_API_ENV_CAP];
    const char* port = NULL;
    if (cli_api_value(cli, "--api", "DSD_NEO_API_PORT", 1, &src, env_buf, &port) != 0) {
        return -1;
    }
    unsigned long parsed = 0;
    if (!port) {
        return 0;
    }
    if (!cli_parse_decimal_u32(port, &parsed) || parsed > 65535UL) {
        LOG_ERROR("Invalid %s value" CLI_Q " (expected port 0..65535)\n", src, CLI_QA(port));
        return -1;
    }
    opts->api_port = (int)parsed;
    return 0;
}

static int
cli_resolve_api_bind(dsd_opts* opts, const char* cli, int enabled) {
    const char* src = NULL;
    char env_buf[CLI_API_ENV_CAP];
    const char* bind = NULL;
    if (cli_api_value(cli, "--api-bind", "DSD_NEO_API_BIND", enabled, &src, env_buf, &bind) != 0) {
        return -1;
    }
    if (!bind) {
        return 0;
    }
    if (!cli_is_numeric_ipv4_address(bind) || strlen(bind) >= sizeof opts->api_bindaddr) {
        LOG_ERROR("Invalid %s value" CLI_Q " (expected numeric IPv4 address)\n", src, CLI_QA(bind));
        return -1;
    }
    DSD_SNPRINTF(opts->api_bindaddr, sizeof opts->api_bindaddr, "%s", bind);
    return 0;
}

/* Token precedence: --api-token, DSD_NEO_API_TOKEN, --api-token-file, DSD_NEO_API_TOKEN_FILE. */
static int
cli_resolve_api_token(dsd_opts* opts, const cli_net_args* net, int enabled) {
    const unsigned max_len = (unsigned)(sizeof opts->api_token - 1U);
    const char* src = NULL;
    char env_buf[CLI_API_ENV_CAP];
    const char* token = NULL;
    if (cli_api_value(net->api_token, "--api-token", "DSD_NEO_API_TOKEN", enabled, &src, env_buf, &token) != 0) {
        DSD_SECURE_ZERO(env_buf, sizeof env_buf);
        return -1;
    }
    if (token) {
        const int ok = token[0] != '\0' && strlen(token) <= max_len;
        if (ok) {
            DSD_SNPRINTF(opts->api_token, sizeof opts->api_token, "%s", token);
        }
        DSD_SECURE_ZERO(env_buf, sizeof env_buf);
        if (!ok) {
            LOG_ERROR("%s must be 1 to %u bytes\n", src, max_len);
            return -1;
        }
        return 0;
    }
    const char* file = NULL;
    if (cli_api_value(net->api_token_file, "--api-token-file", "DSD_NEO_API_TOKEN_FILE", enabled, &src, env_buf, &file)
        != 0) {
        return -1;
    }
    if (file && cli_read_api_token_file(file, opts->api_token, sizeof opts->api_token) != 0) {
        /* A command-line path passed the value check (no leading '-', no control character), so it is named as given,
           UTF-8 included; the environment's only when it may be printed (issue #1037). */
        const int named =
            strcmp(src, "--api-token-file") == 0 ? !dsd_text_has_control_byte(file) : dsd_cli_value_is_printable(file);
        if (named) {
            LOG_ERROR("Cannot read an API token from %s \"%s\" (expected one line of 1 to %u bytes)\n", src, file,
                      max_len);
        } else {
            LOG_ERROR("Cannot read an API token from %s (expected one line of 1 to %u bytes)\n", src, max_len);
        }
        return -1;
    }
    return 0;
}

/* The control/telemetry API options (docs/api.md). Each CLI value wins over its DSD_NEO_API_* fallback, and the
   fallbacks are read only when the API is enabled. The token file is read here, so a missing or unreadable one is an
   argument error rather than a server running without the token that was asked for. */
static int
cli_resolve_api_options(dsd_opts* opts, const cli_net_args* net) {
    if (cli_resolve_api_port(opts, net->api_port) != 0) {
        return -1;
    }
    const int enabled = opts->api_port > 0;
    if (cli_resolve_api_bind(opts, net->api_bind, enabled) != 0 || cli_resolve_api_token(opts, net, enabled) != 0) {
        return -1;
    }
    if (enabled && opts->api_bindaddr[0] != '\0' && !cli_ipv4_is_loopback(opts->api_bindaddr)
        && opts->api_token[0] == '\0') {
        LOG_ERROR("API bind address %s is not loopback; set --api-token or --api-token-file\n", opts->api_bindaddr);
        return -1;
    }
    return 0;
}

static int
cli_parse_decimal_u64(const char* in, uint64_t* out) {
    if (!in || !out || in[0] == '\0') {
        return 0;
    }
    for (const char* p = in; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return 0;
        }
    }
    errno = 0;
    char* end = NULL;
    unsigned long long v = strtoull(in, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return 0;
    }
    *out = (uint64_t)v;
    return 1;
}

/*
 * Record one extra UDP port to route onto the LRRP decoder. The option repeats, so a site with
 * more than one location port lists them all; the table is small and fixed so a typo cannot grow
 * it without bound. The first occurrence on the command line empties the table, so a CLI list
 * replaces whatever mode.dmr_lrrp_ports put there rather than extending it. Returns 0 and reports
 * the reason when the value cannot be accepted.
 */
static int
cli_add_lrrp_extra_port(dsd_opts* opts, const char* value, int* seen_on_cli, int* out_exit_rc) {
    unsigned long parsed_port = 0;
    if (!cli_parse_decimal_u32(value, &parsed_port)) {
        LOG_ERROR("Invalid --lrrp-extra-port value" CLI_Q " (expected decimal port)\n", CLI_QA(value));
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (seen_on_cli && !*seen_on_cli) {
        opts->lrrp_extra_port_count = 0;
        *seen_on_cli = 1;
    }
    switch (dsd_lrrp_port_list_add(opts->lrrp_extra_ports, &opts->lrrp_extra_port_count, DSD_LRRP_EXTRA_PORT_MAX,
                                   parsed_port)) {
        case DSD_LRRP_PORT_RANGE:
            LOG_ERROR("Invalid --lrrp-extra-port value" CLI_Q " (expected port 1..65535)\n", CLI_QA(value));
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        case DSD_LRRP_PORT_FULL:
            LOG_ERROR("Too many --lrrp-extra-port values (at most %d)\n", DSD_LRRP_EXTRA_PORT_MAX);
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        case DSD_LRRP_PORT_ADDED:
        case DSD_LRRP_PORT_DUPLICATE:
        default: return 1;
    }
}

_Static_assert(DSD_UDP_COMP_PORT_MAP_ENTRIES == DSD_UDP_COMP_PORT_MAP_SIZE,
               "dsd_opts::dmr_udp_comp_ports must hold one entry per index 95..127");

/*
 * Link one manufacturer-specific DMR compressed-UDP port index (95-127) to a UDP port. The option
 * repeats, one "<index>=<port>" per occurrence. The first occurrence on the command line empties
 * the map, so a CLI list replaces whatever mode.dmr_udp_comp_ports put there rather than
 * extending it. Giving an index a second, different port is an error; repeating the same pair is
 * not. Returns 0 and reports the reason when the value cannot be accepted.
 */
static int
cli_add_dmr_udp_comp_port(dsd_opts* opts, const char* value, int* seen_on_cli, int* out_exit_rc) {
    /* Check the entry on its own first, so a bad value is reported before the map is touched. */
    uint16_t entry[DSD_UDP_COMP_PORT_MAP_SIZE];
    DSD_MEMSET(entry, 0, sizeof entry);
    switch (dsd_udp_comp_port_map_add_text(entry, value)) {
        case DSD_UDP_COMP_PORT_ADDED: break;
        case DSD_UDP_COMP_PORT_BAD_INDEX:
            LOG_ERROR("Invalid --dmr-udp-comp-port value" CLI_Q " (index must be %u..%u: 0-2 are ETSI-defined and "
                      "3-94 reserved)\n",
                      CLI_QA(value), DSD_UDP_COMP_PORT_IDX_FIRST, DSD_UDP_COMP_PORT_IDX_LAST);
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        case DSD_UDP_COMP_PORT_BAD_PORT:
            LOG_ERROR("Invalid --dmr-udp-comp-port value" CLI_Q " (expected port 1..65535)\n", CLI_QA(value));
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        case DSD_UDP_COMP_PORT_SAME:
        case DSD_UDP_COMP_PORT_CONFLICT:
        case DSD_UDP_COMP_PORT_SYNTAX:
        default:
            LOG_ERROR("Invalid --dmr-udp-comp-port value" CLI_Q " (expected <index>=<port>, e.g. 97=4005)\n",
                      CLI_QA(value));
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
    }
    unsigned idx = 0U;
    uint16_t port = 0U;
    for (unsigned i = 0; i < DSD_UDP_COMP_PORT_MAP_SIZE; i++) {
        if (entry[i] != 0U) {
            idx = DSD_UDP_COMP_PORT_IDX_FIRST + i;
            port = entry[i];
            break;
        }
    }
    if (seen_on_cli && !*seen_on_cli) {
        DSD_MEMSET(opts->dmr_udp_comp_ports, 0, sizeof opts->dmr_udp_comp_ports);
        *seen_on_cli = 1;
    }
    if (dsd_udp_comp_port_map_add(opts->dmr_udp_comp_ports, idx, port) == DSD_UDP_COMP_PORT_CONFLICT) {
        LOG_ERROR("Conflicting --dmr-udp-comp-port value" CLI_Q " (index %u is already linked to port %u)\n",
                  CLI_QA(value), idx, (unsigned)dsd_udp_comp_port_lookup(opts->dmr_udp_comp_ports, idx));
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    return 1;
}

/* Whether bootstrap runs a config one-shot for this argv. Every long option's value is stepped over by the parser's
   arity (dsd_cli_long_option_span()), as bootstrap steps over it (issue #931), so a value that reads like a one-shot
   ("--rdio-api-key --print-config", a profile named "--print-config") is a value; the options end at a "--" that is no
   value. */
static int
cli_has_config_one_shot_arg(int argc, char** argv) {
    if (argc <= 1 || !argv) {
        return 0;
    }
    for (int i = 1, advance = 1; i < argc; i += advance) {
        const char* arg = argv[i];
        if (!arg) {
            break;
        }
        if (strcmp(arg, "--") == 0) {
            break;
        }
        if (strcmp(arg, "--validate-config") == 0 || strcmp(arg, "--print-config") == 0
            || strcmp(arg, "--list-profiles") == 0 || strcmp(arg, "--dump-config-template") == 0) {
            return 1;
        }
        const int span = dsd_cli_long_option_span(argc, argv, i);
        advance = span > 0 ? span : 1;
    }
    return 0;
}

/* A hold names a target of the trunk scan's lists, which the command line or a config must give: say why none runs.
   An option of this command line turned off the scan a config enabled, the config's lists are off, or there are no
   lists. */
static void
cli_refuse_trunk_scan_hold_without_scan(const dsd_opts* opts, int* out_exit_rc) {
    if (opts->trunk_scan_off_by_cli) {
        LOG_ERROR("--trunk-scan-hold needs a trunk scan: an option on this command line (such as -T, -Y or -i) turned "
                  "off the config's trunk scan; drop it, or give --trunk-scan <targets.csv>\n");
    } else if (opts->trunk_scan_list_count > 0) {
        LOG_ERROR(
            "--trunk-scan-hold needs a trunk scan: the config's [trunk_scan] lists are off (enabled = false); set "
            "enabled = true, or give --trunk-scan <targets.csv>\n");
    } else {
        LOG_ERROR("--trunk-scan-hold needs a trunk scan: give --trunk-scan <targets.csv>, or a config with "
                  "[trunk_scan] lists\n");
    }
    cli_set_exit_rc(out_exit_rc, 1);
}

static int
cli_validate_trunk_scan_runtime_args(dsd_opts* opts, int trunk_scan_cli_seen, int chan_csv_cli_seen,
                                     int p25_bandplan_cli_seen, int config_one_shot_cli_seen, int* out_exit_rc) {
    if (!opts || config_one_shot_cli_seen) {
        return DSD_PARSE_CONTINUE;
    }
    if (opts->trunk_scan_hold_id[0] != '\0' && !opts->trunk_scan_enabled) {
        cli_refuse_trunk_scan_hold_without_scan(opts, out_exit_rc);
        return DSD_PARSE_ERROR;
    }
    if (!opts->trunk_scan_enabled) {
        return DSD_PARSE_CONTINUE;
    }
    if (opts->scanner_mode == 1) {
        LOG_ERROR("--trunk-scan cannot be combined with -Y scanner mode\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    if (trunk_scan_cli_seen && !chan_csv_cli_seen) {
        opts->chan_in_file[0] = '\0';
    }
    if (opts->chan_in_file[0] != '\0') {
        LOG_ERROR("--trunk-scan cannot be combined with global -C/channel-map config; use per-target chan_csv\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    /* Same rule for a config-file [trunking] p25_bandplan_csv: an explicit CLI --trunk-scan
       disowns the inherited plan (targets carry their own), an inherited one is a conflict. */
    if (trunk_scan_cli_seen && !p25_bandplan_cli_seen) {
        opts->p25_bandplan_in_file[0] = '\0';
    }
    if (opts->p25_bandplan_in_file[0] != '\0') {
        LOG_ERROR("--p25-bandplan cannot be combined with --trunk-scan; use per-target p25_bandplan_csv\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    char why[160];
    if (dsd_trunk_scan_lists_describe_fault(opts->trunk_scan_lists, opts->trunk_scan_list_count, why, sizeof why)
        != 0) {
        LOG_ERROR("%s\n", why);
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    return DSD_PARSE_CONTINUE;
}

static int
cli_parse_long_base(const char* in, int base, long* out) {
    if (!in || !out || in[0] == '\0') {
        return 0;
    }
    errno = 0;
    char* end = NULL;
    long v = strtol(in, &end, base);
    if (errno != 0 || end == in || (end && *end != '\0')) {
        return 0;
    }
    *out = v;
    return 1;
}

static long
cli_parse_long_or_default(const char* in, int base, long fallback) {
    long value = fallback;
    if (!cli_parse_long_base(in, base, &value)) {
        return fallback;
    }
    return value;
}

static int
cli_parse_ulong_base(const char* in, int base, unsigned long* out) {
    if (!in || !out || in[0] == '\0') {
        return 0;
    }
    errno = 0;
    char* end = NULL;
    unsigned long value = strtoul(in, &end, base);
    if (errno != 0 || end == in || (end && *end != '\0')) {
        return 0;
    }
    *out = value;
    return 1;
}

static int
cli_parse_double_strict(const char* in, double* out) {
    if (!in || !out || in[0] == '\0') {
        return 0;
    }
    errno = 0;
    char* end = NULL;
    double value = dsd_strtod_c(in, &end); /* the "C" locale's '.', whatever LC_NUMERIC the host set */
    if (errno != 0 || end == in || (end && *end != '\0')) {
        return 0;
    }
    /* Finite, and no subnormal, by its bits, as the value pass reads numbers: under denormals-are-zero a subnormal
       compares as 0, and a nonzero -g would turn into auto (issue #1037). */
    const dsd_double_kind kind = dsd_double_kind_of(value, NULL);
    if (kind != DSD_DOUBLE_ZERO && kind != DSD_DOUBLE_NORMAL) {
        return 0;
    }
    *out = value;
    return 1;
}

static int
cli_parse_frontend_kind(const char* in, dsd_frontend_kind* out) {
    if (!in || !*in || !out) {
        return 0;
    }
    if (dsd_strcasecmp(in, "none") == 0) {
        *out = DSD_FRONTEND_NONE;
        return 1;
    }
    if (dsd_strcasecmp(in, "terminal") == 0) {
        *out = DSD_FRONTEND_TERMINAL;
        return 1;
    }
    if (dsd_strcasecmp(in, "native") == 0) {
        /* The former native provider was a non-rendering scaffold. Keep the
         * accepted spelling by mapping it to the equivalent headless frontend. */
        *out = DSD_FRONTEND_NONE;
        return 1;
    }
    return 0;
}

static const char*
cli_frontend_kind_name(dsd_frontend_kind frontend) {
    switch (frontend) {
        case DSD_FRONTEND_TERMINAL: return "terminal";
        case DSD_FRONTEND_NONE:
        default: return "none";
    }
}

static int
cli_parse_long_option(const char* option_name, const char* in, int base, long* out, int* out_exit_rc) {
    if (cli_parse_long_base(in, base, out)) {
        return 1;
    }
    if (strcmp(option_name, "-b") == 0) {
        LOG_ERROR("Invalid -b value (expected 8-bit decimal key)\n");
    } else if (strcmp(option_name, "-R") == 0) {
        LOG_ERROR("Invalid -R value (expected 15-bit decimal key)\n");
    } else {
        LOG_ERROR("Invalid %s value" CLI_Q "\n", option_name, CLI_QA(in ? in : ""));
    }
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* -U: a rigctl port from 1 to 65535, or 0 for the SDR++ default 4532. A port past 65535 was narrowed to 16 bits and
   connected elsewhere (105660 reached 40124), and a negative one read as the default (issue #743 B15). */
static int
cli_parse_rigctl_port(const char* value, dsd_opts* opts, int* out_exit_rc) {
    long port = 0;
    if (!cli_parse_long_option("-U", value, 10, &port, out_exit_rc)) {
        return 0;
    }
    if (port < 0 || port > 65535) {
        LOG_ERROR("Invalid -U value" CLI_Q " (expected port 1..65535, or 0 for the default 4532)\n", CLI_QA(value));
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    opts->rigctlportno = port == 0 ? 4532 : (int)port;
    return 1;
}

/* -I: a talkgroup or radio ID to hold, 0..16777215 (0: no hold). The value was stored from a long into the uint32
   hold, so -I -1 held 4294967295 and a value past 32 bits wrapped, on LP64, to an unrelated ID or to no hold. */
static int
cli_parse_tg_hold(const char* value, dsd_state* state, int* out_exit_rc) {
    long tg = 0;
    if (!cli_parse_long_option("-I", value, 10, &tg, out_exit_rc)) {
        return 0;
    }
    if (tg < 0 || (unsigned long)tg > DSD_TG_HOLD_ID_MAX) {
        LOG_ERROR("Invalid -I value" CLI_Q " (expected a talkgroup or radio ID 1..%u, or 0 for no hold)\n",
                  CLI_QA(value), (unsigned)DSD_TG_HOLD_ID_MAX);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    state->tg_hold = (uint32_t)tg;
    return 1;
}

/* @p value clamped to @p lo..@p hi while still a long, then narrowed: a value past int's range clamps to the nearer
   bound instead of wrapping to an unrelated one in the range (issue #756). */
static int
cli_clamp_long_to_int(long value, int lo, int hi) {
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return (int)value;
}

/* Whether a long option at argv[@p i] has its value, the next argument: given last, without one, it is refused (issue
   #756), never dropped as if it had not been given. */
static int
cli_has_value(const char* option_name, int i, int argc, int* out_exit_rc) {
    if (i + 1 < argc) {
        return 1;
    }
    LOG_ERROR("%s requires a value\n", option_name);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* --rdio-api-url's value, the argument after it: refused when it is left out, empty, or starts with '-' (another option
   or `--`; the one URL that does, a scheme-less one whose user name starts with '-', is written with its http://),
   rather than taken as the endpoint, which drops that option and sends every upload to a URL that cannot work (issue
   #931). The value is not echoed: a URL can carry credentials. */
static int
cli_rdio_api_url_value_ok(char** argv, int i, int argc, int* out_exit_rc) {
    if (!cli_has_value("--rdio-api-url", i, argc, out_exit_rc)) {
        return 0;
    }
    if (argv[i + 1][0] == '\0') {
        LOG_ERROR(
            "--rdio-api-url requires a URL, not an empty value; leave the option out to keep the configured URL\n");
    } else if (argv[i + 1][0] == '-') {
        LOG_ERROR("--rdio-api-url requires a URL, not an argument starting with '-' (another option?); leave the "
                  "option out to keep the configured URL, and write a URL that starts with '-' with its http://\n");
    } else {
        return 1;
    }
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* A one-letter choice for @p option (-m, -x): exactly one of @p letters. Anything else (another letter, an empty value,
   more than one character, as `-x dmr` that read as `-xd`) is refused before the option changes a setting, rather than
   ignored. The value is not echoed: it can be another option's value that the choice took in place of its own. */
static int
cli_letter_choice_ok(const char* option, const char* value, const char* letters, const char* listed, int* out_exit_rc) {
    if (value[0] != '\0' && value[1] == '\0' && strchr(letters, value[0]) != NULL) {
        return 1;
    }
    LOG_ERROR("%s takes one of %s; see dsd-neo -h\n", option, listed);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* -M's M17 encoder user data: refused unless it starts with M17: (in any case) and fits the 49 bytes it is kept in,
   rather than ignored at startup or cut short. The value is not echoed. */
static int
cli_m17_user_data_ok(const char* value, size_t capacity, int* out_exit_rc) {
    if (dsd_strncasecmp(value, "M17:", 4) != 0) {
        LOG_ERROR("-M takes M17:CAN:SRC:DST[:INPUT_RATE[:VOX]]\n");
    } else if (strlen(value) >= capacity) {
        LOG_ERROR("-M value is longer than %d bytes\n", (int)capacity - 1);
    } else {
        return 1;
    }
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

static int
cli_parse_ulong_option(const char* option_name, const char* in, int base, unsigned long* out, int* out_exit_rc) {
    if (cli_parse_ulong_base(in, base, out)) {
        return 1;
    }
    if (strcmp(option_name, "-_") == 0) {
        LOG_ERROR("Invalid -_ value (expected 9-bit decimal seed)\n");
    } else {
        LOG_ERROR("Invalid %s value" CLI_Q "\n", option_name, CLI_QA(in ? in : ""));
    }
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* A vendor key option's refusal when its loader refused the value (a direct parse; the value pass refuses it before
   anything runs on the command line): the value pass's own words, never the value. */
static void
cli_refuse_vendor_key(const char* option, int reason, int* out_exit_rc) {
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    chk.status = DSD_CLI_ARGV_BAD_KEY;
    chk.detail = reason;
    DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", option);
    char msg[160];
    dsd_cli_format_bad_key(&chk, msg, sizeof msg);
    LOG_ERROR("%s\n", msg);
    cli_set_exit_rc(out_exit_rc, 1);
}

/* A --key-profile-ref outside the reference grammar, in the value pass's own words (issue #1037 B4). The pass refuses
   it first in every parse; this stays for a caller that reaches the parser without it. */
static void
cli_refuse_key_profile_ref(int* out_exit_rc) {
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    chk.status = DSD_CLI_ARGV_BAD_REFERENCE;
    DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", "--key-profile-ref");
    char msg[160];
    dsd_cli_format_bad_reference(&chk, msg, sizeof msg);
    LOG_ERROR("%s\n", msg);
    cli_set_exit_rc(out_exit_rc, 1);
}

/* -!, -@, -5, -9, -A and -S through their checked loaders (issue #1037): a value is loaded whole or not at all, and the
   key loaded before stays when it is not. The value pass took every value; the one failure left is -@'s key schedule
   allocation, which ends the parse before any one-shot runs. Returns 1 when loaded, else 0 with *out_exit_rc 1. */
static int
cli_load_vendor_key(char letter, const char* text, int show_keys, dsd_state* state, int* out_exit_rc) {
    int reason = 0;
    int result = DSD_KEY_LOAD_INVALID;
    switch (letter) {
        case '!': result = tyt_ap_pc4_key_load_checked(state, text, show_keys); break;
        case '@': result = retevis_rc2_key_load_checked(state, text, show_keys); break;
        case '5': result = tyt_ep_aes_key_load_checked(state, text, show_keys); break;
        case '9': result = ken_dmr_scrambler_key_load_checked(state, text, show_keys); break;
        case 'A': result = anytone_bp_key_load_checked(state, text, show_keys); break;
        case 'S': result = straight_mod_xor_key_load_checked(state, text, show_keys, &reason); break;
        default: break;
    }
    if (result == DSD_KEY_LOAD_OK) {
        return 1;
    }
    const char option[3] = {'-', letter, '\0'};
    if (result == DSD_KEY_LOAD_NO_MEMORY) {
        LOG_ERROR("%s: out of memory while loading the key\n", option);
        cli_set_exit_rc(out_exit_rc, 1);
    } else {
        cli_refuse_vendor_key(option, reason, out_exit_rc);
    }
    return 0;
}

/* -2, the TYT Basic Privacy key (issue #1037), through dsd_cli_install_tyt_bp() (tyt_bp_install.c). Returns 1 when
   loaded, else 0 with *out_exit_rc 1 and the value pass's own words. */
static int
cli_install_tyt_bp(const char* text, int show_keys, dsd_state* state, int* out_exit_rc) {
    if (!dsd_cli_install_tyt_bp(text, show_keys, state)) {
        cli_refuse_vendor_key("-2", 0, out_exit_rc);
        return 0;
    }
    return 1;
}

/* -g: 0 is auto, otherwise a fixed multiplier in DSD_DIGITAL_GAIN_MIN..MAX. Checked in double before it narrows to
   the float setting, so 1e-50 is refused instead of rounding to 0 (auto); nan and inf are refused too, which needs this
   file's IEEE semantics (src/runtime/CMakeLists.txt). Out-of-range values are refused, never clamped. */
static int
cli_apply_digital_gain(const char* in, dsd_opts* opts, int* out_exit_rc) {
    double g = 0.0;
    if (!cli_parse_double_strict(in, &g) || !dsd_digital_gain_setting(g, &g)) {
        char lo[32];
        char hi[32];
        (void)dsd_format_double_c(lo, sizeof lo, 6, DSD_DIGITAL_GAIN_MIN); /* written as the parser reads them */
        (void)dsd_format_double_c(hi, sizeof hi, 6, DSD_DIGITAL_GAIN_MAX);
        LOG_ERROR("Invalid -g value" CLI_Q " (expected 0 for auto, or %s..%s)\n", CLI_QA(in ? in : ""), lo, hi);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    opts->audio_gain = (float)g;
    opts->audio_gainR = (float)g;
    if (g > 0.0) {
        char shown[32];
        (void)dsd_format_double_c(shown, sizeof shown, 6, g);
        LOG_INFO("NOTICE: Setting audio out gain to %s\n", shown);
    } else {
        LOG_INFO("NOTICE: Enabling audio out auto-gain\n");
    }
    return 1;
}

/* -n: anything under 1 (0 included) is auto, the analog AGC; 1..100 is a fixed gain, 50 the reference level. NaN,
   infinities and values above 100 are refused, never clamped. */
static int
cli_apply_analog_gain(const char* in, dsd_opts* opts, int* out_exit_rc) {
    double g = 0.0;
    if (!cli_parse_double_strict(in, &g) || !dsd_analog_gain_setting(g, &g)) {
        char lo[32];
        char hi[32];
        (void)dsd_format_double_c(lo, sizeof lo, 6, DSD_ANALOG_GAIN_MIN); /* written as the parser reads them */
        (void)dsd_format_double_c(hi, sizeof hi, 6, DSD_ANALOG_GAIN_MAX);
        LOG_ERROR("Invalid -n value" CLI_Q " (expected under %s (0) for auto, %s..%s, or m)\n", CLI_QA(in ? in : ""),
                  lo, lo, hi);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    opts->audio_gainA = (float)g;
    if (g > 0.0) {
        char shown[32];
        (void)dsd_format_double_c(shown, sizeof shown, 6, g);
        LOG_INFO("NOTICE: Analog Audio Out Gain set to %s;\n", shown);
    } else {
        LOG_INFO("NOTICE: Analog Audio Out Gain set to auto;\n");
    }
    return 1;
}

/* A whole number in @p min_value..@p max_value: refused, never clamped, with a message naming the range. */
static int
cli_parse_int_range_option(const char* option_name, const char* in, int min_value, int max_value, int* out,
                           int* out_exit_rc) {
    long parsed = 0;
    if (!cli_parse_long_option(option_name, in, 10, &parsed, out_exit_rc)) {
        return 0;
    }
    if (parsed < min_value || parsed > max_value) {
        LOG_ERROR("Invalid %s value" CLI_Q " (expected %d..%d)\n", option_name, CLI_QA(in ? in : ""), min_value,
                  max_value);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    *out = (int)parsed;
    return 1;
}

/* --rdio-system-id and --rdio-analog-system-id (issue #931): an rdio-scanner system ID is a whole number
   0..2147483647, the largest one every server's database holds. Anything else is refused with that range named, a value
   past a 32-bit long's range included, never clamped. */
static int
cli_parse_rdio_system_id_option(const char* option_name, const char* in, int* out, int* out_exit_rc) {
    int parsed = 0;
    if (dsd_parse_int_strict(in, 10, 0, 2147483647, &parsed) != 0) {
        LOG_ERROR("Invalid %s value (expected 0..2147483647)\n", option_name); /* never the value (issue #931) */
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    *out = parsed;
    return 1;
}

/* --rdio-mode (issue #931): one of off|dirwatch|api|both in any case. Each occurrence is checked as it is read, so a
   later valid one does not hide an earlier typo, and an empty value is refused rather than read as off. */
static int
cli_parse_rdio_mode_option(const char* value, int* out, int* out_exit_rc) {
    int mode = DSD_RDIO_MODE_OFF;
    if (value && value[0] != '\0' && dsd_rdio_mode_from_string(value, &mode) == 0) {
        *out = mode;
        return 1;
    }
    LOG_ERROR("Invalid --rdio-mode value (expected off|dirwatch|api|both)\n"); /* never the value (issue #931) */
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* --frontend (issue #931): each occurrence, in either form, is checked as it is read, so a later valid one does not
   hide an earlier invalid one. */
static int
cli_parse_frontend_option(const char* value, dsd_frontend_kind* out, int* out_exit_rc) {
    if (cli_parse_frontend_kind(value, out)) {
        return 1;
    }
    LOG_ERROR("Invalid --frontend value (expected none|terminal|native)\n"); /* never the value (issue #931) */
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

static int
cli_parse_ms_range_option(const char* option_name, const char* in, int min_ms, int max_ms, int* out, int* out_exit_rc) {
    return cli_parse_int_range_option(option_name, in, min_ms, max_ms, out, out_exit_rc);
}

/* Same window check as cli_parse_ms_range_option(), except an explicit 0 is always accepted.
 * Opt-in limits whose active window starts well above 1 use 0 to mean "off", so 0 must not be
 * read as an out-of-range request. */
static int
cli_parse_ms_range_or_off_option(const char* option_name, const char* in, int min_ms, int max_ms, int* out,
                                 int* out_exit_rc) {
    long parsed = 0;
    if (!cli_parse_long_option(option_name, in, 10, &parsed, out_exit_rc)) {
        return 0;
    }
    if (parsed != 0 && (parsed < min_ms || parsed > max_ms)) {
        LOG_ERROR("Invalid %s value" CLI_Q " (expected 0 or %d..%d)\n", option_name, CLI_QA(in ? in : ""), min_ms,
                  max_ms);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    *out = (int)parsed;
    return 1;
}

/* An analog channel width in whole Hz (runtime/analog_channel.h): refused, never clamped, with a message that names
 * the option, the kind's range and the value given. */
static int
cli_parse_analog_width_option(const char* option_name, int kind, const char* in, int* out, int* out_exit_rc) {
    if (!in) {
        LOG_ERROR("%s requires a width in Hz (%d to %d)\n", option_name, dsd_analog_width_min_hz(kind),
                  dsd_analog_width_max_hz(kind));
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (dsd_analog_width_parse(kind, in, out, err, sizeof err) != 0) {
        if (!dsd_cli_value_is_printable(in)) {
            /* The parser's text quotes the value: one that may not be shown gets the option's words alone. */
            LOG_ERROR("%s requires a width in Hz (%d to %d)\n", option_name, dsd_analog_width_min_hz(kind),
                      dsd_analog_width_max_hz(kind));
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        }
        LOG_ERROR("%s: %s\n", option_name, err);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    return 1;
}

/* --squelch <setting> (issue #518 follow-up): the squelch grammar (off, a level in dB or as a linear power, auto[+N],
 * noise[+N]). It wins over an input spec's sql field, which is read later (dsd_squelch_spec_field_apply()). The refusal
 * names the grammar, never the text. */
static int
cli_parse_squelch_option(const char* in, dsd_opts* opts, int* out_exit_rc) {
    if (!in) {
        LOG_ERROR("--squelch requires a setting: off, a level in dB, auto[+N] or noise[+N]\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    dsd_squelch_setting setting;
    char err[96];
    if (dsd_squelch_setting_parse(in, &setting, err, sizeof err) != 0) {
        LOG_ERROR("--squelch: %s\n", err);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    /* An explicit squelch: the analog default stays out for the session (issue #899). */
    dsd_squelch_analog_default_end(opts);
    dsd_squelch_setting_store(opts, &setting);
    opts->rtl_squelch_cli_set = 1;
    return 1;
}

/* --squelch-analog-default <auto[+N]|noise[+N]> (issue #899): the squelch an analog channel of a radio input runs
 * while no squelch was set explicitly. Off and a level are refused (no default is the option left out); the refusal
 * names the grammar, never the text. */
static int
cli_parse_squelch_analog_default_option(const char* in, dsd_opts* opts, int* out_exit_rc) {
    char err[96];
    if (!in) {
        LOG_ERROR("--squelch-analog-default requires a setting: auto[+N] or noise[+N]\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (dsd_squelch_analog_default_parse(opts, in, err, sizeof err) != 0) {
        LOG_ERROR("--squelch-analog-default: %s\n", err);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    return 1;
}

/* The bit of dsd_parse_args()' analog_cli_seen set once a tone switch was given; the bits below it are the analog width
   options, 1 << dsd_analog_demod. The CLI_SCAN_* bits above it mark the scan options argv set, as opposed to the config
   file, and pick the name a "no effect" warning uses. The bits from CLI_TRUNK_SCAN_SEEN up mark the tuning options argv
   set beyond what the options say, which a fixed live stream input refuses (cli_refuse_tuning_on_fixed_stream()). */
enum {
    CLI_TONE_FILTER_SEEN = 1 << 8,
    CLI_SCAN_VOICE_ONLY_SEEN = 1 << 9,
    CLI_SCAN_MAX_VISIT_SEEN = 1 << 10,
    CLI_SCAN_SKIP_SILENT_SEEN = 1 << 11,
    CLI_SCAN_SKIP_SILENT_MS_SEEN = 1 << 12,
    CLI_TRUNK_SCAN_SEEN = 1 << 13, /* --trunk-scan or --trunk-scan-off */
    CLI_RTL_UDP_CONTROL_SEEN = 1 << 14,
    CLI_AUTO_PPM_SEEN = 1 << 15,
    CLI_RTLTCP_AUTOTUNE_SEEN = 1 << 16,
    CLI_IF_SETTINGS_SEEN = 1 << 17, /* --if-hz, --if-spectrum or --if-channel, without --iq-replay-if */
};

/**
 * The WAV recording mode the command line chose. -P and -w refuse each other on one command line but each replaces a
 * mode a config file chose, so the parser keeps which one the command line gave. -P opens nothing while it is parsed:
 * the engine opens the per-call files at start, in the folder the whole command line names (issue #708).
 */
enum cli_wav_mode {
    CLI_WAV_MODE_NONE = 0,     ///< neither -P nor -w: a config's mode, if any, stands
    CLI_WAV_MODE_STATIC = 1,   ///< -w <file>
    CLI_WAV_MODE_PER_CALL = 2, ///< -P
};

/* A tone-policy switch (issue #527): --tone-allow and --tone-block take a '/'-separated tone list, --no-tone-filter
 * turns the policy off and keeps the list. One of the three per command line, as on a scan row, where the three share
 * one option. A refused list is named by entry number, never echoed. */
static int
cli_parse_tone_filter_option(const char* option_name, int mode, const char* list, dsd_opts* opts, int* analog_cli_seen,
                             int* out_exit_rc) {
    if (*analog_cli_seen & CLI_TONE_FILTER_SEEN) {
        LOG_ERROR("%s: --tone-allow, --tone-block and --no-tone-filter may be given only once\n", option_name);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    *analog_cli_seen |= CLI_TONE_FILTER_SEEN;
    if (mode == DSD_TONE_FILTER_OFF) {
        opts->analog_tone_filter = DSD_TONE_FILTER_OFF;
        return 1;
    }
    char err[DSD_TONE_LIST_ERROR_SIZE];
    dsd_tone_set set;
    if (!list) {
        LOG_ERROR("%s requires a '/'-separated list of CTCSS tones and DCS codes (e.g. 67.0/100.0/D023N)\n",
                  option_name);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (dsd_tone_set_parse(list, &set, err, sizeof err) != 0) {
        LOG_ERROR("%s: %s\n", option_name, err);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    opts->analog_tone_filter = mode;
    opts->analog_tone_set = set;
    return 1;
}

/* The tone policy judges only what received-tone detection hears: the analog FM monitor, and an nfm row of a scan,
 * whose own policy or the configured one applies while it is on air. Configured for a session that has neither (the
 * AM monitor or a digital mode without a scan, or a -Y list none of whose rows runs the FM monitor), it can do nothing,
 * which is said once (issue #527). On a -Y list only the rows count: a typed row runs its own mode, so under -fA a
 * list whose rows all declare a digital mode hears no tone either (dsd_channel_modes_conventional_hear_tones()). A -Y
 * scan with no list to come stays on the configured decode mode, and is weighed by it. A -Y list the engine still
 * imports (a config file's, or one the command line read no row from) is checked when the engine imports it, and
 * --trunk-scan targets when that scan starts. */
static void
cli_warn_tone_filter_without_fm_monitor(const dsd_opts* opts, const dsd_state* state) {
    const int list_to_come = opts->scanner_mode == 1 && state->lcn_freq_count <= 0 && opts->chan_in_file[0] != '\0';
    if (opts->trunk_scan_enabled == 1 || list_to_come) {
        return;
    }
    (void)dsd_scan_mode_warn_tone_filter_unused(opts, state, dsd_channel_modes_conventional_hear_tones(opts, state));
}

/* The analog channel width is the radio front end's filter. PCM inputs (Pulse, files, UDP and TCP audio) arrive
 * already demodulated, so a width given for one of them parses but cannot act as a filter. Either width still reaches
 * a rigctl peer (-U) there, which demodulates what DSD-neo hears, so with one it is said as what it does: the AM width
 * is the AM passband an am scan row or am-conventional target without a width of its own asks the peer for (issue
 * #526), and the NFM width is the FM passband the peer is asked for, in place of -B, wherever the FM monitor runs
 * without a row width of its own (issue #621). */
static void
cli_warn_analog_width_without_radio(const dsd_opts* opts, int kind, const char* option_name) {
    const char* dev = opts->audio_in_dev;
    if (opts->iq_replay_requested || dsd_opts_audio_in_dev_is_rtl_spec(dev) || dsd_opts_audio_in_dev_is_rtltcp_spec(dev)
        || dsd_opts_audio_in_dev_is_soapy_spec(dev) || dsd_opts_audio_in_dev_is_airspy_spec(dev)
        || dsd_opts_audio_in_dev_is_iqreplay_spec(dev) || dsd_opts_audio_in_dev_is_fixed_stream_spec(dev)) {
        return;
    }
    if (kind == DSD_ANALOG_DEMOD_AM && opts->use_rigctl == 1) {
        LOG_INFO("NOTICE: %s filters nothing on PCM input; with rigctl (-U) it is the AM passband the peer is asked "
                 "for on am scan rows and am-conventional targets that set no width of their own.\n",
                 option_name);
        return;
    }
    if (opts->use_rigctl == 1) {
        LOG_INFO("NOTICE: %s filters nothing on PCM input; with rigctl (-U) it is the FM passband the peer is asked "
                 "for, in place of -B, while the FM monitor runs.\n",
                 option_name);
        return;
    }
    LOG_WARN("WARNING: %s has no effect on PCM input; it sets the channel filter of a radio input (RTL-SDR, rtl_tcp, "
             "SoapySDR, Airspy or --iq-replay).\n",
             option_name);
}

/* AM needs an IQ radio input (issue #524). -fM on a PCM input is an error. [mode] decode = am from a loaded config (the
 * only other way a parse ends on AM) falls back to the Analog monitor for the session instead, and autosave is turned
 * off for it so the saved decode = am is not replaced by the fallback (dsd_decode_mode_keep_saved_am(), which a runtime
 * config apply of such a config calls too). That turns off saving every other change the session makes too, so it is
 * said where the operator looks, not only in the log: a toast the frontends show once they are up. (Keeping autosave
 * and writing decode = am back would need the session to remember the preset it fell back from, a state field this
 * change does not add.) */
static int
cli_check_am_input(dsd_opts* opts, dsd_state* state, int cli_chose_am, int* out_exit_rc) {
    /* The input is not open yet: its spec (or --iq-replay) says whether it will deliver I/Q. */
    if (dsd_infer_decode_mode_preset_exact(opts) != DSDCFG_MODE_AM || dsd_decode_mode_input_spec_is_iq(opts)) {
        return 0;
    }
    if (cli_chose_am) {
        LOG_ERROR("-fM: %s\n", DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    LOG_WARN("WARNING: [mode] decode = am: %s. Using the Analog monitor for this session.\n",
             DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT);
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CONFIG, opts, state);
    if (dsd_decode_mode_keep_saved_am(state)) {
        LOG_INFO("NOTICE: %s.\n", DSD_DECODE_MODE_KEEP_SAVED_AM_NOTICE);
    }
    return 0;
}

/* A hand-rolled preset's own modulation (-fp, -fh, -fH, -fe, -fE), unless a -m lock already names one: the lock holds
   whichever side of the preset it is written on, as dsd_apply_decode_mode_preset()'s presets keep it. */
static void
cli_preset_modulation(dsd_opts* opts, dsd_state* state, int rf_mod) {
    if (opts->mod_cli_lock) {
        return;
    }
    opts->mod_c4fm = rf_mod == 0;
    opts->mod_qpsk = rf_mod == 1;
    opts->mod_gfsk = rf_mod == 2;
    state->rf_mod = rf_mod;
}

/* TETRA decodes from an I/Q radio input or a symbol capture only (dsd_decode_mode_runs_on_input_spec()): discriminator
 * audio has lost the phase steps of its pi/4-DQPSK. -fT on a PCM input is an error, as -fM is. [mode] decode = tetra
 * from a loaded config keeps the mode, which has no Analog sibling to fall back to as AM has, and says that nothing will
 * decode on this input. */
static int
cli_check_tetra_input(const dsd_opts* opts, int cli_chose_tetra, int* out_exit_rc) {
    if (dsd_infer_decode_mode_preset_exact(opts) != DSDCFG_MODE_TETRA
        || dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_TETRA, opts)) {
        return 0;
    }
    if (cli_chose_tetra) {
        LOG_ERROR("-fT: %s\n", DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    LOG_WARN("WARNING: [mode] decode = tetra: %s. Nothing decodes on this input.\n",
             DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT);
    return 0;
}

/* The presets an input cannot carry (cli_check_am_input(), cli_check_tetra_input()), with @p cli_mode the preset a -f
   selector chose, DSDCFG_MODE_UNSET for none. */
static int
cli_check_preset_input(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode cli_mode, int* out_exit_rc) {
    if (cli_check_am_input(opts, state, cli_mode == DSDCFG_MODE_AM, out_exit_rc) != 0) {
        return -1;
    }
    return cli_check_tetra_input(opts, cli_mode == DSDCFG_MODE_TETRA, out_exit_rc);
}

/* -i ifaudio[:FREQ[:DEVICE]] (issue #947): read and kept in its canonical form, as an I/Q stream's spec is
   (the I/Q stream reader above it), and refused in a build without radio support or with an audio backend that cannot open
   a sound card input exactly (AAudio, the null backend). Returns 0 when -i named no IF audio input or one it took, -1
   when refused. */
static int
cli_read_if_audio_spec(dsd_opts* opts, int* out_exit_rc) {
    if (!dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) {
        return 0;
    }
    char why[DSD_IF_AUDIO_SPEC_TEXT_MAX + 128];
    dsd_if_audio_spec spec;
    if (dsd_if_audio_spec_parse(opts->audio_in_dev, &spec, why, sizeof why) != 0) {
        LOG_ERROR("-i: %s\n", why);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    char canonical[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    if (dsd_if_audio_spec_format(&spec, canonical, sizeof canonical) < 0) {
        LOG_ERROR("-i: the input is not an IF audio spec\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", canonical);
#ifdef USE_RADIO
    const char* refusal = dsd_if_audio_backend_refusal(dsd_audio_backend_name());
    if (refusal) {
        LOG_ERROR("-i ifaudio: %s\n", refusal);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    return 0;
#else
    LOG_ERROR("-i ifaudio: requires a build with radio pipeline support\n");
    cli_set_exit_rc(out_exit_rc, 1);
    return -1;
#endif
}

/* -i iqtcp:... / -i iqudp:... (issue #743): the spec is read here, so a field it refuses fails the parse naming that
   field, and is kept in its canonical form, which every later comparison of the input reads. A build without radio
   support reads it and refuses the input, as it refuses --iq-replay. Returns 0 when -i named no stream or a stream it
   took, -1 when refused. */
static int
cli_read_iq_stream_spec(dsd_opts* opts, int* out_exit_rc) {
    if (!dsd_opts_audio_in_dev_is_iq_stream_spec(opts->audio_in_dev)) {
        return 0;
    }
    char why[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    dsd_iq_net_spec spec;
    if (dsd_iq_net_spec_parse(opts->audio_in_dev, &spec, why, sizeof why) != 0) {
        LOG_ERROR("-i: %s\n", why);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    char canonical[DSD_IQ_NET_SPEC_TEXT_MAX];
    if (dsd_iq_net_spec_format(&spec, canonical, sizeof canonical) < 0) {
        LOG_ERROR("-i: %s is not an I/Q stream spec\n", opts->audio_in_dev);
        cli_set_exit_rc(out_exit_rc, 1);
        return -1;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", canonical);
#ifdef USE_RADIO
    return 0;
#else
    LOG_ERROR("-i %s: requires a build with radio pipeline support\n",
              spec.kind == DSD_IQ_NET_KIND_TCP ? "iqtcp" : "iqudp");
    cli_set_exit_rc(out_exit_rc, 1);
    return -1;
#endif
}

/* The first tuning option argv gave that a fixed live stream refuses, or NULL; @p seen is dsd_parse_args()'
   analog_cli_seen. -T and -Y each set trunk_cli_seen and clear the other, so the one in force is the one given last. */
static const char*
cli_fixed_stream_refused_flag(const dsd_opts* opts, int seen) {
    if (opts->trunk_cli_seen && opts->trunk_enable == 1) {
        return "-T";
    }
    if (opts->trunk_cli_seen && opts->scanner_mode == 1) {
        return "-Y";
    }
    if (seen & CLI_TRUNK_SCAN_SEEN) {
        return "--trunk-scan";
    }
    if (opts->use_rigctl == 1) {
        return "-U";
    }
    if (seen & CLI_RTL_UDP_CONTROL_SEEN) {
        return "--rtl-udp-control";
    }
    if (seen & CLI_AUTO_PPM_SEEN) {
        return "--auto-ppm";
    }
    if (seen & CLI_RTLTCP_AUTOTUNE_SEEN) {
        return "--rtltcp-autotune";
    }
    return NULL;
}

/* A fixed live stream input (an I/Q stream, issue #743) decodes the one channel a device outside DSD-neo picks: the
   command line's tuning, trunking and scanning options are refused naming the flag, its tuner options as tuner
   controls that device has, before anything opens, and so is --iq-capture (a stream is recorded where it is sent; D5).
   A config's trunking or scanning is refused at startup too (dsd_runtime_bootstrap()). */
static int
cli_refuse_tuning_on_fixed_stream(const dsd_opts* opts, int seen, int parse_rc, int* out_exit_rc) {
    if (parse_rc != DSD_PARSE_CONTINUE || !dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev)) {
        return parse_rc;
    }
    const dsd_fixed_stream_words* words =
        dsd_fixed_stream_words_of(dsd_opts_audio_in_dev_fixed_stream_kind(opts->audio_in_dev));
    const char* flag = cli_fixed_stream_refused_flag(opts, seen);
    if (flag && (strcmp(flag, "--auto-ppm") == 0 || strcmp(flag, "--rtltcp-autotune") == 0)) {
        /* A tuner setting, not a retune: the stream has no tuner here to set. */
        LOG_ERROR("%s: %s has no tuner controls; %s.\n", flag, words->a_name, words->tuner_advice);
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    if (flag) {
        LOG_ERROR("%s: %s cannot retune; it decodes only %s.\n", flag, words->a_name, words->channel);
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    if (opts->iq_capture_requested) {
        LOG_ERROR("--iq-capture: %s cannot be recorded here; %s (%s).\n", words->a_name, words->record_advice,
                  words->record_hint);
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    return parse_rc;
}

/* A receiver's real IF input as the command line describes it (issue #947), before it is checked. */
typedef struct {
    int iq_replay_if;
    const char* iq_replay_freq;
    const char* if_hz;
    const char* if_spectrum;
    const char* if_channel;
} cli_real_if_args;

/* Whether an IF option's value is another option (none of them takes a value starting with '-'): its own value was left
   out, and what it holds (an API token, a key) is not echoed. Logs the refusal. The prescan already refuses a separate
   value that starts with '-'; this catches the --option=value form. */
static int
cli_real_if_value_missing(const char* option, const char* value) {
    if (value[0] == '-') {
        LOG_ERROR("%s requires a value (it is followed by another option)\n", option);
        return 1;
    }
    return 0;
}

/* --if-spectrum and --if-channel into @p out: 0, or -1 with the reason logged. */
static int
cli_apply_real_if_words(const cli_real_if_args* a, dsd_real_if_settings* out) {
    if ((a->if_spectrum && cli_real_if_value_missing("--if-spectrum", a->if_spectrum))
        || (a->if_channel && cli_real_if_value_missing("--if-channel", a->if_channel))) {
        return -1;
    }
    if (a->if_spectrum) {
        if (strcmp(a->if_spectrum, "upright") == 0 || strcmp(a->if_spectrum, "inverted") == 0) {
            out->inverted = a->if_spectrum[0] == 'i' ? 1U : 0U;
        } else {
            LOG_ERROR("--if-spectrum:" CLI_Q " is not upright or inverted\n", CLI_QA1(a->if_spectrum));
            return -1;
        }
    }
    if (a->if_channel) {
        if (strcmp(a->if_channel, "mix") == 0) {
            out->lane = (uint8_t)DSD_REAL_IF_SETTINGS_LANE_MIX;
        } else if (strcmp(a->if_channel, "left") == 0) {
            out->lane = (uint8_t)DSD_REAL_IF_SETTINGS_LANE_LEFT;
        } else if (strcmp(a->if_channel, "right") == 0) {
            out->lane = (uint8_t)DSD_REAL_IF_SETTINGS_LANE_RIGHT;
        } else {
            LOG_ERROR("--if-channel:" CLI_Q " is not mix, left or right\n", CLI_QA1(a->if_channel));
            return -1;
        }
    }
    return 0;
}

/* --iq-replay-freq into @p opts: "0" for unknown, else a frequency as typed elsewhere (MHz, or a unit). */
static int
cli_apply_replay_freq(dsd_opts* opts, const char* text) {
    if (cli_real_if_value_missing("--iq-replay-freq", text)) {
        return -1;
    }
    uint32_t hz = 0U;
    if (strcmp(text, "0") != 0) {
        const int rc = dsd_parse_freq_entry_hz(text, &hz);
        if (rc != DSD_FREQ_ENTRY_OK) {
            const char* why = dsd_freq_entry_result_text(rc);
            LOG_ERROR("--iq-replay-freq:" CLI_Q " %s\n", CLI_QA1(text), why[0] ? why : "is not a frequency");
            return -1;
        }
    }
    opts->iq_replay_freq_set = 1;
    opts->iq_replay_freq_hz = hz;
    return 0;
}

/* What the IF options need: a replay for --iq-replay-if and --iq-replay-freq (@p have_replay: --iq-replay or --iq-info
 * was given). --if-* need --iq-replay-if or an IF audio input, which -i may give after them (cli_finish_parse()). 0, or
 * -1 with the reason logged. */
static int
cli_check_real_if_needs(const cli_real_if_args* a, int have_replay) {
    if ((a->iq_replay_if || a->iq_replay_freq) && !have_replay) {
        LOG_ERROR("%s describes the recording --iq-replay plays; give --iq-replay too\n",
                  a->iq_replay_if ? "--iq-replay-if" : "--iq-replay-freq");
        return -1;
    }
    return 0;
}

/* The first --if-* option @p a holds, or NULL. */
static const char*
cli_real_if_settings_word(const cli_real_if_args* a) {
    return a->if_hz ? "--if-hz" : (a->if_spectrum ? "--if-spectrum" : (a->if_channel ? "--if-channel" : NULL));
}

/* --iq-info reads a recording's metadata, never a live input: --if-* describe it only beside --iq-replay-if. 0, or -1
   with the reason logged. */
static int
cli_refuse_if_settings_for_iq_info(const cli_real_if_args* a) {
    const char* word = cli_real_if_settings_word(a);
    if (word && !a->iq_replay_if) {
        LOG_ERROR("%s describes a receiver's IF output: use it with --iq-replay-if\n", word);
        return -1;
    }
    return 0;
}

/* The value of the last -i on the command line, read from @p argv before any short option runs (issue #947), as getopt
   will read it: in its own token (-iVALUE, or after other flags, -NiVALUE) or the next one; long options are stepped
   over by their arity (dsd_cli_long_option_span()), and the options end at "--". NULL when there is none. */
static const char*
cli_argv_last_input(int argc, char** argv) {
    const char* last = NULL;
    for (int i = 1, advance = 1; i < argc && argv[i] != NULL; i += advance) {
        const char* arg = argv[i];
        advance = 1;
        if (strcmp(arg, "--") == 0) {
            break;
        }
        if (arg[0] == '-' && arg[1] == '-') {
            const int span = dsd_cli_long_option_span(argc, argv, i);
            advance = span > 0 ? span : 1;
            continue;
        }
        if (arg[0] != '-') {
            continue;
        }
        for (const char* p = arg + 1; *p != '\0'; p++) {
            if (!dsd_cli_short_option_takes_value(*p)) {
                continue;
            }
            const char* value = p[1] != '\0' ? p + 1 : (i + 1 < argc ? argv[i + 1] : NULL);
            advance = p[1] != '\0' ? 1 : 2;
            if (*p == 'i' && value != NULL) {
                last = value;
            }
            break;
        }
    }
    return last;
}

/* Whether the input the command line leaves is a receiver's IF audio input, before any short option has run: never
   with --iq-replay, which runs in place of any -i; else its last -i in any case (dsd_input_spec_normalize_scheme()), or,
   with no -i, the input in force (a config's). */
static int
cli_input_will_be_if_audio(const dsd_opts* opts, int argc, char** argv) {
    if (opts->iq_replay_requested) {
        return 0;
    }
    const char* input = cli_argv_last_input(argc, argv);
    if (input == NULL) {
        return dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev);
    }
    char spec[32];
    DSD_SNPRINTF(spec, sizeof spec, "%s", input);
    dsd_input_spec_normalize_scheme(spec);
    return dsd_opts_audio_in_dev_is_if_audio_spec(spec);
}

static const char k_if_settings_need_if[] =
    "--if-hz, --if-spectrum and --if-channel describe a receiver's IF output: use them with --iq-replay-if or "
    "-i ifaudio\n";

/* --if-* with neither --iq-replay-if nor an IF audio input the command line will run, refused before any short option
   runs: one that opens an output (-6, -c, -w) would otherwise touch the file first. 0, or -1 with the reason logged. */
static int
cli_refuse_if_settings_before_short_opts(const dsd_opts* opts, const cli_real_if_args* a, int argc, char** argv) {
    if (cli_real_if_settings_word(a) == NULL || a->iq_replay_if || cli_input_will_be_if_audio(opts, argc, argv)) {
        return 0;
    }
    LOG_ERROR("%s", k_if_settings_need_if);
    return -1;
}

/* --if-* given (CLI_IF_SETTINGS_SEEN) with neither --iq-replay-if nor an IF audio input (-i ifaudio) to describe: the
   input the parse settled on, which the check before the short options read ahead
   (cli_refuse_if_settings_before_short_opts()). */
static int
cli_refuse_if_settings_without_if(const dsd_opts* opts, int seen, int parse_rc, int* out_exit_rc) {
    if (parse_rc != DSD_PARSE_CONTINUE || (seen & CLI_IF_SETTINGS_SEEN) == 0 || opts->iq_replay_real_if
        || (!opts->iq_replay_requested && dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev))) {
        return parse_rc;
    }
    LOG_ERROR("%s", k_if_settings_need_if);
    cli_set_exit_rc(out_exit_rc, 1);
    return DSD_PARSE_ERROR;
}

/* Check the IF options and store them (issue #947). 0, or -1 with the reason logged. */
static int
cli_apply_real_if_args(dsd_opts* opts, const cli_real_if_args* a, int have_replay) {
    if (cli_check_real_if_needs(a, have_replay) != 0) {
        return -1;
    }
    /* A recording's IF starts from the replay defaults (issue #947): the IF settings in the options may be a config's
       live IF audio [input]'s, which the replay overrides and the session keeps for its save; only this command line
       describes the recording. A live IF audio input takes --if-* over the settings its config named. */
    dsd_real_if_settings settings = opts->real_if;
    if (a->iq_replay_if) {
        dsd_real_if_settings_default(&settings);
    }
    if (a->if_hz) {
        if (cli_real_if_value_missing("--if-hz", a->if_hz)) {
            return -1;
        }
        const uint32_t hz = dsd_parse_freq_hz(a->if_hz);
        if (hz == 0U) {
            LOG_ERROR("--if-hz:" CLI_Q " is not a frequency (Hz, or a number with k)\n", CLI_QA1(a->if_hz));
            return -1;
        }
        settings.if_hz = hz;
    }
    if (cli_apply_real_if_words(a, &settings) != 0) {
        return -1;
    }
    if (a->iq_replay_freq && cli_apply_replay_freq(opts, a->iq_replay_freq) != 0) {
        return -1;
    }
    opts->real_if = settings;
    if (a->iq_replay_if) {
        opts->iq_replay_real_if = 1;
    }
    return 0;
}

static int
cli_set_iqreplay_audio_dev(dsd_opts* opts, const char* path) {
    if (!opts || !path) {
        return -1;
    }
    size_t path_len = strlen(path);
    if (!dsd_opts_iqreplay_path_fits(path_len)) {
        return -1;
    }
    DSD_MEMCPY(opts->audio_in_dev, "iqreplay:", strlen("iqreplay:"));
    DSD_MEMCPY(opts->audio_in_dev + strlen("iqreplay:"), path, path_len + 1);
    return 0;
}

#ifdef USE_RADIO
/* What --iq-replay is about to replay when it names a WAV recording (issue #701): its encoding, rate and length, and
 * its centre with where that came from. */
static void
cli_log_iq_replay_wav_summary(const dsd_iq_replay_config* cfg, uint64_t effective_bytes, int truncated) {
    const dsd_iq_wav_info* w = &cfg->wav;
    const uint64_t frames = effective_bytes / 8U;
    const double seconds = cfg->sample_rate_hz ? (double)frames / (double)cfg->sample_rate_hz : 0.0;
    char centre[96];
    const int real_if = cfg->open_opts.real_if;
    if (w->center_source == DSD_IQ_WAV_FROM_OPTION && w->center_frequency_hz == 0U) {
        DSD_SNPRINTF(centre, sizeof(centre), "%s", "centre unknown (--iq-replay-freq 0)");
    } else if (w->center_source != DSD_IQ_WAV_FROM_NONE) {
        DSD_SNPRINTF(centre, sizeof(centre), "centre %.6f MHz (%s)", (double)w->center_frequency_hz / 1000000.0,
                     dsd_iq_wav_source_name(w->center_source));
    } else {
        DSD_SNPRINTF(centre, sizeof(centre), "%s",
                     real_if ? "centre unknown (the recording gives none; give it with --iq-replay-freq)"
                             : "centre unknown (no auxi chunk, none in the file name)");
    }
    LOG_INFO("IQ replay: WAV %s, %u-channel %s, %u Hz, ~%.1f s, %s.\n", dsd_iq_wav_container_name(w->container),
             (unsigned)w->channels, dsd_iq_wav_encoding_name(w->encoding), cfg->sample_rate_hz, seconds, centre);
    if (real_if) {
        const dsd_real_if_settings* ifs = &cfg->open_opts.if_settings;
        LOG_INFO("IQ replay: a receiver's IF output at %u Hz, %s spectrum, %s%s; mixed to complex baseband.\n",
                 (unsigned)ifs->if_hz, ifs->inverted ? "inverted" : "upright",
                 w->channels == 1U ? "one channel" : "channel ",
                 w->channels == 1U ? "" : dsd_real_if_settings_lane_name(ifs->lane));
    }
    if (truncated) {
        LOG_WARN("IQ replay: the WAV header declares %" PRIu64 " data bytes, more than the file holds (a truncated "
                 "recording); replaying the %" PRIu64 " whole frames present.\n",
                 w->declared_data_bytes, frames);
    }
    if (w->unfinalized) {
        LOG_WARN("IQ replay: the WAV header was never finalized (an interrupted recording); replaying to the end of "
                 "the file.\n");
    }
    if (w->container_clamped) {
        LOG_WARN("IQ replay: the WAV data chunk declares %" PRIu64 " bytes but its %s container ends %" PRIu64
                 " bytes into it (a writer inconsistency); replaying only the data inside the container.\n",
                 w->declared_data_bytes, dsd_iq_wav_container_name(w->container),
                 w->container_end > w->data_offset ? w->container_end - w->data_offset : 0U);
    }
}
#endif

#define DSD_CLI_LOCAL_PATH_MAX 2048

/* A @p value that does not fit @p capacity bytes is refused, never cut short to a file or device the user did not
   name; @p noun says what it is ("path", or "value" for an option that also takes a device spec). */
static int
cli_value_fits(const char* option_name, const char* noun, const char* value, size_t capacity, int* out_exit_rc) {
    if (strlen(value) < capacity) {
        return 1;
    }
    LOG_ERROR("%s %s is too long\n", option_name, noun);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* A `pulse:NAME` spec for @p option_name (-i, -o) whose NAME (everything after `pulse:`) is longer than the longest name
   a device is opened by is refused here, naming the limit, rather than as an over-long value or at startup. */
static int
cli_device_spec_fits(const char* option_name, const char* value, int* out_exit_rc) {
    if (dsd_strncasecmp(value, "pulse:", 6) != 0 || strlen(value + 6) <= DSD_AUDIO_DEVICE_NAME_MAX) {
        return 1;
    }
    LOG_ERROR("%s: the device name after pulse: is longer than %d bytes\n", option_name, DSD_AUDIO_DEVICE_NAME_MAX);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

static int
cli_path_fits(const char* option_name, const char* path, size_t capacity, int* out_exit_rc) {
    return cli_value_fits(option_name, "path", path, capacity, out_exit_rc);
}

/* --trunk-scan and --trunk-scan-off add one list each, in command-line order (issue #697). The first replaces the
   lists a config file handed down, as a whole; a ninth list, a path that does not fit and a path given twice are
   refused. */
static int
cli_add_trunk_scan_list(dsd_opts* opts, const char* option_name, const char* path, int start_off,
                        int* trunk_scan_cli_seen, int* out_exit_rc) {
    if (!*trunk_scan_cli_seen) {
        DSD_MEMSET(opts->trunk_scan_lists, 0, sizeof opts->trunk_scan_lists);
        opts->trunk_scan_list_count = 0;
    }
    if (path[0] == '\0') {
        LOG_ERROR("%s requires a target CSV path\n", option_name);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (!cli_path_fits(option_name, path, sizeof opts->trunk_scan_lists[0].path, out_exit_rc)) {
        return 0;
    }
    if (opts->trunk_scan_list_count >= DSD_TRUNK_SCAN_MAX_LISTS) {
        LOG_ERROR("%s: at most %d trunk-scan lists\n", option_name, DSD_TRUNK_SCAN_MAX_LISTS);
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    for (int k = 0; k < opts->trunk_scan_list_count; k++) {
        if (strcmp(opts->trunk_scan_lists[k].path, path) == 0) {
            LOG_ERROR("%s: %s is trunk-scan list %d already\n", option_name, path, k + 1);
            cli_set_exit_rc(out_exit_rc, 1);
            return 0;
        }
    }
    dsd_trunk_scan_list_spec* list = &opts->trunk_scan_lists[opts->trunk_scan_list_count++];
    DSD_SNPRINTF(list->path, sizeof list->path, "%s", path);
    list->start_off = start_off ? 1U : 0U;
    opts->trunk_scan_enabled = 1;
    *trunk_scan_cli_seen = 1;
    opts->trunk_cli_seen = 1;
    return 1;
}

/* --trunk-scan-hold (issue #644): the id of the target a trunk scan starts held on. Which target it names, and
   whether the scan can hold it, waits for the lists to load (dsd_engine_trunk_scan_init()). */
static int
cli_set_trunk_scan_hold(dsd_opts* opts, const char* id, int* out_exit_rc) {
    if (id == NULL || id[0] == '\0') {
        LOG_ERROR("--trunk-scan-hold requires a target id\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (!cli_value_fits("--trunk-scan-hold", "target id", id, sizeof opts->trunk_scan_hold_id, out_exit_rc)) {
        return 0;
    }
    DSD_SNPRINTF(opts->trunk_scan_hold_id, sizeof opts->trunk_scan_hold_id, "%s", id);
    return 1;
}

/* @p requested opened as cli_resolve_existing_local_file_option() checks it, the stream kept: NULL (logged, exit 1)
   when it names no regular file. */
static FILE*
cli_open_existing_local_file_option(const char* option_name, const char* requested, char* opened, size_t opened_size,
                                    int* out_exit_rc) {
    FILE* fp = dsd_path_fopen_user_read_file(requested, opened, opened_size);
    if (fp == NULL) {
        LOG_ERROR("%s must name an existing regular file\n", option_name);
        cli_set_exit_rc(out_exit_rc, 1);
    }
    return fp;
}

/* The DMR Tier III calculator on @p fp, which it closes: the calculator's exit code. */
static int
cli_calc_on_stream(FILE* fp, const char* name) {
    const int rc = dsd_cli_calc_dmr_t3_lcn_from_stream(fp, name);
    (void)fclose(fp);
    return rc;
}

static int
cli_resolve_existing_local_file_option(const char* option_name, const char* requested, char* resolved,
                                       size_t resolved_size, int* out_exit_rc) {
    if (dsd_path_resolve_user_read_file(requested, resolved, resolved_size) == 0) {
        return 1;
    }
    LOG_ERROR("%s must name an existing regular file\n", option_name);
    cli_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* --dmr-chan-overrides (discussion #900 F3): only kept here. The engine decides at start whether the session takes it
   (one that decodes DMR and runs no trunk scan) and only then opens it, so a session that ignores the option never
   needs the file; one that takes it refuses a file it cannot open (dmr_t3_overlay_load_csv()). */
static int
cli_set_dmr_chan_overrides(dsd_opts* opts, const char* path, int* out_exit_rc) {
    if (path == NULL || path[0] == '\0') {
        LOG_ERROR("--dmr-chan-overrides requires a CSV path\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    if (strlen(path) >= sizeof opts->dmr_chan_overrides_file) {
        LOG_ERROR("--dmr-chan-overrides path is too long\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    DSD_SNPRINTF(opts->dmr_chan_overrides_file, sizeof opts->dmr_chan_overrides_file, "%s", path);
    return 1;
}

// Parse long-style options and environment mapping; also supports the
// one-shot LCN calculator. Short-option parsing has been migrated here
// to centralize all CLI handling in runtime.

static const char*
cli_next_arg(char** argv, int i, int* arg_advance) {
    *arg_advance = 2;
    return argv[i + 1];
}

#define DSD_PARSE_ARGS_NEXT_ARG() cli_next_arg(argv, i, &arg_advance)

#define DSD_CLI_PARSE_LONG_OR_RETURN(option_name, value, base, target)                                                 \
    do {                                                                                                               \
        long dsd_cli_parsed_value = 0;                                                                                 \
        if (!cli_parse_long_option((option_name), (value), (base), &dsd_cli_parsed_value, out_exit_rc)) {              \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        (target) = dsd_cli_parsed_value;                                                                               \
    } while (0)

#define DSD_CLI_PARSE_ULONG_OR_RETURN(option_name, value, base, target)                                                \
    do {                                                                                                               \
        unsigned long dsd_cli_parsed_value = 0;                                                                        \
        if (!cli_parse_ulong_option((option_name), (value), (base), &dsd_cli_parsed_value, out_exit_rc)) {             \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        (target) = dsd_cli_parsed_value;                                                                               \
    } while (0)

static int
cli_parse_airspy_option(int argc, char** argv, int i, dsd_opts* opts) {
    if (strcmp(argv[i], "--airspy-list") == 0) {
        opts->airspy_list = 1;
        return 1;
    }
    char key[80];
    const char* name = argv[i] + 2;
    const char* eq = strchr(name, '=');
    size_t len = eq ? (size_t)(eq - name) : strlen(name);
    if (len >= sizeof key) {
        return -1;
    }
    for (size_t j = 0; j < len; ++j) {
        key[j] = name[j] == '-' ? '_' : name[j];
    }
    key[len] = '\0';
    const char* value = eq ? eq + 1 : (i + 1 < argc ? argv[i + 1] : NULL);
    if (!value || dsd_airspy_config_set(&opts->airspy, key, value) != 0) {
        LOG_ERROR("Invalid Airspy option: --%.*s\n", (int)len, name); /* the option, never its value */
        return -1;
    }
    if (strcmp(key, "airspy_serial") == 0) {
        opts->airspy_config_error = 0;
    }
    return eq ? 1 : 2;
}

/* --tetra-net mcc,mnc,colour: the TETRA network identity scrambling starts from until a BSCH supplies one (an uplink
   or a late-joined session never sees the BSCH). MCC is 10 bits, MNC 14 bits and the colour code 6 bits (EN 300 392-2
   clause 8.2.5.2); the colour takes decimal or 0x hexadecimal. */
static int
cli_parse_tetra_net(const char* spec, dsd_opts* opts) {
    char buf[48];
    uint16_t mcc = 0;
    uint16_t mnc = 0;
    uint8_t colour = 0;
    const size_t len = strlen(spec);
    if (len >= sizeof(buf)) {
        return -1;
    }
    DSD_MEMCPY(buf, spec, len + 1U);
    char* const mnc_text = strchr(buf, ',');
    char* const colour_text = mnc_text ? strchr(mnc_text + 1, ',') : NULL;
    if (!colour_text) {
        return -1;
    }
    *mnc_text = '\0';
    *colour_text = '\0';
    const char* colour_digits = colour_text + 1;
    int colour_base = 10;
    if (colour_digits[0] == '0' && (colour_digits[1] == 'x' || colour_digits[1] == 'X')) {
        colour_digits += 2;
        colour_base = 16;
    }
    if (dsd_parse_uint16_strict(buf, 10, 0x3FFU, &mcc) != 0
        || dsd_parse_uint16_strict(mnc_text + 1, 10, 0x3FFFU, &mnc) != 0
        || dsd_parse_uint8_strict(colour_digits, colour_base, 0x3FU, &colour) != 0) {
        return -1;
    }
    opts->tetra_net_mcc = mcc;
    opts->tetra_net_mnc = mnc;
    opts->tetra_net_colour = colour;
    opts->tetra_net_preset = 1;
    return 0;
}

#define DSD_PARSE_ARGS_PRESCAN_BLOCK()                                                                                 \
    cli_real_if_args real_if_cli = {0, NULL, NULL, NULL, NULL};                                                        \
    for (int i = 1, arg_advance = 1; i < argc; i += arg_advance) {                                                     \
        arg_advance = 1;                                                                                               \
        if (argv[i] == NULL) {                                                                                         \
            break;                                                                                                     \
        }                                                                                                              \
        if (strcmp(argv[i], "--") == 0) {                                                                              \
            break;                                                                                                     \
        }                                                                                                              \
        if (strcmp(argv[i], "--profile") == 0) { /* bootstrap reads the name (bootstrap_cli_try_profile_option()) */   \
            if (i + 1 < argc) {                                                                                        \
                arg_advance = 2;                                                                                       \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--airspy-", 9) == 0) {                                                                   \
            arg_advance = cli_parse_airspy_option(argc, argv, i, opts);                                                \
            if (arg_advance < 0) {                                                                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--lrrp-extra-port") == 0) {                                                               \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--lrrp-extra-port requires a port value\n");                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* lrrp_extra_port_arg = DSD_PARSE_ARGS_NEXT_ARG();                                               \
            if (!cli_add_lrrp_extra_port(opts, lrrp_extra_port_arg, &lrrp_extra_ports_cli_seen, out_exit_rc)) {        \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--lrrp-extra-port=", 18) == 0) {                                                         \
            if (!cli_add_lrrp_extra_port(opts, argv[i] + 18, &lrrp_extra_ports_cli_seen, out_exit_rc)) {               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-udp-comp-port") == 0) {                                                             \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-udp-comp-port requires an <index>=<port> value\n");                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* dmr_udp_comp_port_arg = DSD_PARSE_ARGS_NEXT_ARG();                                             \
            if (!cli_add_dmr_udp_comp_port(opts, dmr_udp_comp_port_arg, &dmr_udp_comp_ports_cli_seen, out_exit_rc)) {  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-udp-comp-port=", 20) == 0) {                                                       \
            if (!cli_add_dmr_udp_comp_port(opts, argv[i] + 20, &dmr_udp_comp_ports_cli_seen, out_exit_rc)) {           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rtl-list") == 0) {                                                                      \
            opts->rtl_list = 1;                                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rtltcp-autotune") == 0) {                                                               \
            opts->rtltcp_autotune = 1;                                                                                 \
            analog_cli_seen |= CLI_RTLTCP_AUTOTUNE_SEEN;                                                               \
            if (cli_env_override("DSD_NEO_TCP_AUTOTUNE", "1") != 0) {                                                  \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rtl-udp-control") == 0) {                                                               \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--rtl-udp-control requires a port value\n");                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* port_arg = DSD_PARSE_ARGS_NEXT_ARG();                                                          \
            unsigned long parsed_port = 0;                                                                             \
            if (!cli_parse_decimal_u32(port_arg, &parsed_port)) {                                                      \
                LOG_ERROR("Invalid --rtl-udp-control value" CLI_Q " (expected decimal port)\n", CLI_QA(port_arg));     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (parsed_port > 65535UL) {                                                                               \
                LOG_ERROR("Invalid --rtl-udp-control value" CLI_Q " (expected port 0..65535)\n", CLI_QA(port_arg));    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.rtl_udp_seen = 1;                                                                                  \
            net_cli.rtl_udp_port = parsed_port;                                                                        \
            analog_cli_seen |= CLI_RTL_UDP_CONTROL_SEEN;                                                               \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--rtl-udp-control=", 18) == 0) {                                                         \
            const char* port_arg = argv[i] + 18;                                                                       \
            unsigned long parsed_port = 0;                                                                             \
            if (!cli_parse_decimal_u32(port_arg, &parsed_port)) {                                                      \
                LOG_ERROR("Invalid --rtl-udp-control value" CLI_Q " (expected decimal port)\n", CLI_QA(port_arg));     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (parsed_port > 65535UL) {                                                                               \
                LOG_ERROR("Invalid --rtl-udp-control value" CLI_Q " (expected port 0..65535)\n", CLI_QA(port_arg));    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.rtl_udp_seen = 1;                                                                                  \
            net_cli.rtl_udp_port = parsed_port;                                                                        \
            analog_cli_seen |= CLI_RTL_UDP_CONTROL_SEEN;                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rtl-udp-control-bind") == 0) {                                                          \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--rtl-udp-control-bind requires a numeric IPv4 address\n");                                 \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* bind_arg = DSD_PARSE_ARGS_NEXT_ARG();                                                          \
            if (!cli_is_numeric_ipv4_address(bind_arg)) {                                                              \
                LOG_ERROR("Invalid --rtl-udp-control-bind value" CLI_Q " (expected numeric IPv4 address)\n",           \
                          CLI_QA(bind_arg));                                                                           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.rtl_udp_bindaddr = bind_arg;                                                                       \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--rtl-udp-control-bind=", 23) == 0) {                                                    \
            const char* bind_arg = argv[i] + 23;                                                                       \
            if (!cli_is_numeric_ipv4_address(bind_arg)) {                                                              \
                LOG_ERROR("Invalid --rtl-udp-control-bind value" CLI_Q " (expected numeric IPv4 address)\n",           \
                          CLI_QA(bind_arg));                                                                           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.rtl_udp_bindaddr = bind_arg;                                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--api") == 0) {                                                                           \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--api requires a port value\n");                                                            \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.api_port = DSD_PARSE_ARGS_NEXT_ARG();                                                              \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--api=", 6) == 0) {                                                                      \
            net_cli.api_port = argv[i] + 6;                                                                            \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--api-bind") == 0) {                                                                      \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--api-bind requires a numeric IPv4 address\n");                                             \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* bind_arg = DSD_PARSE_ARGS_NEXT_ARG();                                                          \
            if (!cli_is_numeric_ipv4_address(bind_arg)) {                                                              \
                LOG_ERROR("Invalid --api-bind value" CLI_Q " (expected numeric IPv4 address)\n", CLI_QA(bind_arg));    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.api_bind = bind_arg;                                                                               \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--api-bind=", 11) == 0) {                                                                \
            const char* bind_arg = argv[i] + 11;                                                                       \
            if (!cli_is_numeric_ipv4_address(bind_arg)) {                                                              \
                LOG_ERROR("Invalid --api-bind value" CLI_Q " (expected numeric IPv4 address)\n", CLI_QA(bind_arg));    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.api_bind = bind_arg;                                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--api-token") == 0) {                                                                     \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--api-token requires a value\n");                                                           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.api_token = DSD_PARSE_ARGS_NEXT_ARG();                                                             \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--api-token=", 12) == 0) {                                                               \
            net_cli.api_token = argv[i] + 12;                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--api-token-file") == 0) {                                                                \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--api-token-file requires a path\n");                                                       \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            net_cli.api_token_file = DSD_PARSE_ARGS_NEXT_ARG();                                                        \
            arg_advance = 2;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--api-token-file=", 17) == 0) {                                                          \
            net_cli.api_token_file = argv[i] + 17;                                                                     \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-capture") == 0) {                                                                    \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-capture requires a path value\n");                                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_capture_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-capture=", 13) == 0) {                                                              \
            iq_capture_cli = argv[i] + 13;                                                                             \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-capture-format") == 0) {                                                             \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-capture-format requires a value (cu8|cf32)\n");                                        \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_capture_format_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-capture-format=", 20) == 0) {                                                       \
            iq_capture_format_cli = argv[i] + 20;                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-capture-max-mb") == 0) {                                                             \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-capture-max-mb requires a decimal value\n");                                           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_capture_max_mb_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-capture-max-mb=", 20) == 0) {                                                       \
            iq_capture_max_mb_cli = argv[i] + 20;                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--symbol-capture-format") == 0) {                                                         \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--symbol-capture-format requires a value (soft|legacy)\n");                                 \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            symbol_capture_format_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                     \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--symbol-capture-format=", 24) == 0) {                                                   \
            symbol_capture_format_cli = argv[i] + 24;                                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-replay") == 0) {                                                                     \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-replay requires a path value\n");                                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_replay_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-replay=", 12) == 0) {                                                               \
            iq_replay_cli = argv[i] + 12;                                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-replay-rate") == 0) {                                                                \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-replay-rate requires a value (fast|realtime)\n");                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_replay_rate_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                            \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-replay-rate=", 17) == 0) {                                                          \
            iq_replay_rate_cli = argv[i] + 17;                                                                         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-loop") == 0) {                                                                       \
            iq_loop_cli = 1;                                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-replay-if") == 0) {                                                                  \
            real_if_cli.iq_replay_if = 1;                                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-replay-freq") == 0) {                                                                \
            if (i + 1 >= argc || argv[i + 1][0] == '-') {                                                              \
                LOG_ERROR("--iq-replay-freq requires a value\n");                                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            real_if_cli.iq_replay_freq = DSD_PARSE_ARGS_NEXT_ARG();                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-replay-freq=", 17) == 0) {                                                          \
            real_if_cli.iq_replay_freq = argv[i] + 17;                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--if-hz") == 0) {                                                                         \
            if (i + 1 >= argc || argv[i + 1][0] == '-') {                                                              \
                LOG_ERROR("--if-hz requires a value\n");                                                               \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            real_if_cli.if_hz = DSD_PARSE_ARGS_NEXT_ARG();                                                             \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--if-hz=", 8) == 0) {                                                                    \
            real_if_cli.if_hz = argv[i] + 8;                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--if-spectrum") == 0) {                                                                   \
            if (i + 1 >= argc || argv[i + 1][0] == '-') {                                                              \
                LOG_ERROR("--if-spectrum requires a value\n");                                                         \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            real_if_cli.if_spectrum = DSD_PARSE_ARGS_NEXT_ARG();                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--if-spectrum=", 14) == 0) {                                                             \
            real_if_cli.if_spectrum = argv[i] + 14;                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--if-channel") == 0) {                                                                    \
            if (i + 1 >= argc || argv[i + 1][0] == '-') {                                                              \
                LOG_ERROR("--if-channel requires a value\n");                                                          \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            real_if_cli.if_channel = DSD_PARSE_ARGS_NEXT_ARG();                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--if-channel=", 13) == 0) {                                                              \
            real_if_cli.if_channel = argv[i] + 13;                                                                     \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--tetra-uplink") == 0) {                                                                  \
            opts->tetra_uplink = 1;                                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--tetra-net") == 0 || strncmp(argv[i], "--tetra-net=", 12) == 0) {                        \
            const char* net = argv[i][11] == '=' ? argv[i] + 12 : NULL;                                                \
            if (net == NULL) {                                                                                         \
                if (i + 1 >= argc) {                                                                                   \
                    LOG_ERROR("--tetra-net requires mcc,mnc,colour (for example 262,1001,0x19)\n");                    \
                    cli_set_exit_rc(out_exit_rc, 1);                                                                   \
                    return DSD_PARSE_ERROR;                                                                            \
                }                                                                                                      \
                net = DSD_PARSE_ARGS_NEXT_ARG();                                                                       \
            }                                                                                                          \
            if (cli_parse_tetra_net(net, opts) != 0) {                                                                 \
                LOG_ERROR("--tetra-net requires mcc,mnc,colour: MCC 0-1023, MNC 0-16383, colour 0-63 (decimal or "     \
                          "0x hex)\n");                                                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--tetra-key") == 0 || strncmp(argv[i], "--tetra-key=", 12) == 0) {                        \
            const char* spec = argv[i][11] == '=' ? argv[i] + 12 : NULL;                                               \
            if (spec == NULL) {                                                                                        \
                if (i + 1 >= argc) {                                                                                   \
                    LOG_ERROR("--tetra-key requires a key (see --help)\n");                                            \
                    cli_set_exit_rc(out_exit_rc, 1);                                                                   \
                    return DSD_PARSE_ERROR;                                                                            \
                }                                                                                                      \
                spec = DSD_PARSE_ARGS_NEXT_ARG();                                                                      \
            }                                                                                                          \
            if (dsd_key_apply_direct(state, DSD_KEY_TYPE_TETRA_AIR, spec, DSD_KEY_APPLY_OVERLAY)                       \
                != DSD_KEY_DIRECT_OK) {                                                                                \
                LOG_ERROR("--tetra-key requires mcc,mnc,<20 hex digits>[,tea1|tea2|tea3] or a TEA1 reduced key, "      \
                          "mcc,mnc,<8 hex digits>,la=N,cc=N,carrier=N (MCC 0-1023, MNC 0-16383, LA 0-16383, CC 0-63, " \
                          "carrier 0-4095; at most 16 keys)\n");                                                       \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--iq-info") == 0) {                                                                       \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--iq-info requires a path value\n");                                                        \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            iq_info_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                   \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--iq-info=", 10) == 0) {                                                                 \
            iq_info_cli = argv[i] + 10;                                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-vc-grace") == 0) {                                                                  \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-min-follow-dwell") == 0) {                                                          \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-grant-voice-timeout") == 0) {                                                       \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-mac-hold") == 0) {                                                                  \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-cc-grace") == 0) {                                                                  \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-force-release-extra") == 0) {                                                       \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-force-release-margin") == 0) {                                                      \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-p1-err-hold-pct") == 0) {                                                           \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-p1-err-hold-sec") == 0) {                                                           \
            if (!cli_has_value(argv[i], i, argc, out_exit_rc)                                                          \
                || !cli_apply_p25_timing(opts, argv[i], i, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--calc-lcn") == 0) {                                                                      \
            if (!cli_has_value("--calc-lcn", i, argc, out_exit_rc)) {                                                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            calc_csv_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--calc-step") == 0) {                                                                     \
            if (!cli_has_value("--calc-step", i, argc, out_exit_rc)) {                                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            calc_step_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--calc-cc-freq") == 0) {                                                                  \
            if (!cli_has_value("--calc-cc-freq", i, argc, out_exit_rc)) {                                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            calc_ccf_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--calc-cc-lcn") == 0) {                                                                   \
            if (!cli_has_value("--calc-cc-lcn", i, argc, out_exit_rc)) {                                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            calc_ccl_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--calc-start-lcn") == 0) {                                                                \
            if (!cli_has_value("--calc-start-lcn", i, argc, out_exit_rc)) {                                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            calc_start_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--trunk-scan") == 0 || strcmp(argv[i], "--trunk-scan-off") == 0) {                        \
            const int start_off = strcmp(argv[i], "--trunk-scan-off") == 0;                                            \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("%s requires a target CSV path\n", argv[i]);                                                 \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_add_trunk_scan_list(opts, argv[i], DSD_PARSE_ARGS_NEXT_ARG(), start_off, &trunk_scan_cli_seen,    \
                                         out_exit_rc)) {                                                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_TRUNK_SCAN_SEEN;                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--trunk-scan=", 13) == 0) {                                                              \
            if (!cli_add_trunk_scan_list(opts, "--trunk-scan", argv[i] + 13, 0, &trunk_scan_cli_seen, out_exit_rc)) {  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_TRUNK_SCAN_SEEN;                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--trunk-scan-off=", 17) == 0) {                                                          \
            if (!cli_add_trunk_scan_list(opts, "--trunk-scan-off", argv[i] + 17, 1, &trunk_scan_cli_seen,              \
                                         out_exit_rc)) {                                                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_TRUNK_SCAN_SEEN;                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--trunk-scan-hold") == 0) {                                                               \
            if (!cli_set_trunk_scan_hold(opts, i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL, out_exit_rc)) {        \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--trunk-scan-hold=", 18) == 0) {                                                         \
            if (!cli_set_trunk_scan_hold(opts, argv[i] + 18, out_exit_rc)) {                                           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--trunk-scan-dwell-ms") == 0) {                                                           \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--trunk-scan-dwell-ms requires a millisecond value\n");                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--trunk-scan-dwell-ms", DSD_PARSE_ARGS_NEXT_ARG(), 250, 600000,            \
                                           &opts->trunk_scan_idle_dwell_ms, out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--trunk-scan-dwell-ms=", 22) == 0) {                                                     \
            if (!cli_parse_ms_range_option("--trunk-scan-dwell-ms", argv[i] + 22, 250, 600000,                         \
                                           &opts->trunk_scan_idle_dwell_ms, out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--trunk-scan-activity-hold-ms") == 0) {                                                   \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--trunk-scan-activity-hold-ms requires a millisecond value\n");                             \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--trunk-scan-activity-hold-ms", DSD_PARSE_ARGS_NEXT_ARG(), 250, 600000,    \
                                           &opts->trunk_scan_activity_hold_ms, out_exit_rc)) {                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--trunk-scan-activity-hold-ms=", 30) == 0) {                                             \
            if (!cli_parse_ms_range_option("--trunk-scan-activity-hold-ms", argv[i] + 30, 250, 600000,                 \
                                           &opts->trunk_scan_activity_hold_ms, out_exit_rc)) {                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-force-key") == 0) {                                                                  \
            no_force_key_cli = 1;                                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--strict-crc") == 0) {                                                                    \
            strict_crc_cli = 1;                                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-scan-voice-only") == 0) {                                                            \
            opts->scan_voice_only = 0;                                                                                 \
            analog_cli_seen &= ~CLI_SCAN_VOICE_ONLY_SEEN;                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-voice-only") == 0) {                                                               \
            opts->scan_voice_only = 1;                                                                                 \
            analog_cli_seen |= CLI_SCAN_VOICE_ONLY_SEEN;                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-scan-skip-silent") == 0) {                                                           \
            opts->scan_skip_silent = 0;                                                                                \
            analog_cli_seen &= ~CLI_SCAN_SKIP_SILENT_SEEN;                                                             \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-skip-silent") == 0) {                                                              \
            opts->scan_skip_silent = 1;                                                                                \
            analog_cli_seen |= CLI_SCAN_SKIP_SILENT_SEEN;                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-skip-silent-ms") == 0) {                                                           \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--scan-skip-silent-ms requires a millisecond value\n");                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--scan-skip-silent-ms", DSD_PARSE_ARGS_NEXT_ARG(),                         \
                                           DSD_SCAN_SKIP_SILENT_MS_MIN, DSD_SCAN_SKIP_SILENT_MS_MAX,                   \
                                           &opts->scan_skip_silent_ms, out_exit_rc)) {                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_SCAN_SKIP_SILENT_MS_SEEN;                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--scan-skip-silent-ms=", 22) == 0) {                                                     \
            if (!cli_parse_ms_range_option("--scan-skip-silent-ms", argv[i] + 22, DSD_SCAN_SKIP_SILENT_MS_MIN,         \
                                           DSD_SCAN_SKIP_SILENT_MS_MAX, &opts->scan_skip_silent_ms, out_exit_rc)) {    \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_SCAN_SKIP_SILENT_MS_SEEN;                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-voice-qualify-ms") == 0) {                                                         \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--scan-voice-qualify-ms requires a millisecond value\n");                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--scan-voice-qualify-ms", DSD_PARSE_ARGS_NEXT_ARG(), 100, 600000,          \
                                           &opts->scan_voice_qualify_ms, out_exit_rc)) {                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--scan-voice-qualify-ms=", 24) == 0) {                                                   \
            if (!cli_parse_ms_range_option("--scan-voice-qualify-ms", argv[i] + 24, 100, 600000,                       \
                                           &opts->scan_voice_qualify_ms, out_exit_rc)) {                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-voice-hold-ms") == 0) {                                                            \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--scan-voice-hold-ms requires a millisecond value\n");                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--scan-voice-hold-ms", DSD_PARSE_ARGS_NEXT_ARG(), 100, 600000,             \
                                           &opts->scan_voice_hold_ms, out_exit_rc)) {                                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--scan-voice-hold-ms=", 21) == 0) {                                                      \
            if (!cli_parse_ms_range_option("--scan-voice-hold-ms", argv[i] + 21, 100, 600000,                          \
                                           &opts->scan_voice_hold_ms, out_exit_rc)) {                                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--scan-max-visit-ms") == 0) {                                                             \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--scan-max-visit-ms requires a millisecond value\n");                                       \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_or_off_option("--scan-max-visit-ms", DSD_PARSE_ARGS_NEXT_ARG(), 1000, 3600000,     \
                                                  &opts->scan_max_visit_ms, out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_SCAN_MAX_VISIT_SEEN;                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--scan-max-visit-ms=", 20) == 0) {                                                       \
            if (!cli_parse_ms_range_or_off_option("--scan-max-visit-ms", argv[i] + 20, 1000, 3600000,                  \
                                                  &opts->scan_max_visit_ms, out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= CLI_SCAN_MAX_VISIT_SEEN;                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--nfm-bandwidth-hz") == 0 || strncmp(argv[i], "--nfm-bandwidth-hz=", 19) == 0) {          \
            const char* value = argv[i][18] == '=' ? argv[i] + 19 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!cli_parse_analog_width_option("--nfm-bandwidth-hz", DSD_ANALOG_DEMOD_FM, value,                       \
                                               &opts->analog_nfm_bandwidth_hz, out_exit_rc)) {                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= 1 << DSD_ANALOG_DEMOD_FM;                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--am-bandwidth-hz") == 0 || strncmp(argv[i], "--am-bandwidth-hz=", 18) == 0) {            \
            const char* value = argv[i][17] == '=' ? argv[i] + 18 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!cli_parse_analog_width_option("--am-bandwidth-hz", DSD_ANALOG_DEMOD_AM, value,                        \
                                               &opts->analog_am_bandwidth_hz, out_exit_rc)) {                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            analog_cli_seen |= 1 << DSD_ANALOG_DEMOD_AM;                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--squelch") == 0 || strncmp(argv[i], "--squelch=", 10) == 0) {                            \
            const char* value = argv[i][9] == '=' ? argv[i] + 10 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL);  \
            if (!cli_parse_squelch_option(value, opts, out_exit_rc)) {                                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--squelch-analog-default") == 0                                                           \
            || strncmp(argv[i], "--squelch-analog-default=", 25) == 0) {                                               \
            const char* value = argv[i][24] == '=' ? argv[i] + 25 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!cli_parse_squelch_analog_default_option(value, opts, out_exit_rc)) {                                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        {                                                                                                              \
            char receive_option[32];                                                                                   \
            size_t receive_length = strcspn(argv[i], "=");                                                             \
            if (receive_length < sizeof(receive_option)) {                                                             \
                DSD_MEMCPY(receive_option, argv[i], receive_length);                                                   \
                receive_option[receive_length] = '\0';                                                                 \
                int receive_argument = dsd_receive_option_argument(receive_option);                                    \
                if (receive_argument >= 0) {                                                                           \
                    const char* value = argv[i][receive_length] == '='                                                 \
                                            ? argv[i] + receive_length + 1                                             \
                                            : (receive_argument && i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL);   \
                    char error[160];                                                                                   \
                    if (dsd_receive_option_apply(&opts->receive, &receive_cli_seen, receive_option, value, error,      \
                                                 sizeof(error))                                                        \
                        != 0) {                                                                                        \
                        LOG_ERROR("%s: %s\n", receive_option, error);                                                  \
                        cli_set_exit_rc(out_exit_rc, 1);                                                               \
                        return DSD_PARSE_ERROR;                                                                        \
                    }                                                                                                  \
                    continue;                                                                                          \
                }                                                                                                      \
            }                                                                                                          \
        }                                                                                                              \
        if (strcmp(argv[i], "--tone-allow") == 0 || strncmp(argv[i], "--tone-allow=", 13) == 0) {                      \
            const char* value = argv[i][12] == '=' ? argv[i] + 13 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!cli_parse_tone_filter_option("--tone-allow", DSD_TONE_FILTER_ALLOW, value, opts, &analog_cli_seen,    \
                                              out_exit_rc)) {                                                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--tone-block") == 0 || strncmp(argv[i], "--tone-block=", 13) == 0) {                      \
            const char* value = argv[i][12] == '=' ? argv[i] + 13 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!cli_parse_tone_filter_option("--tone-block", DSD_TONE_FILTER_BLOCK, value, opts, &analog_cli_seen,    \
                                              out_exit_rc)) {                                                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-tone-filter") == 0) {                                                                \
            if (!cli_parse_tone_filter_option("--no-tone-filter", DSD_TONE_FILTER_OFF, NULL, opts, &analog_cli_seen,   \
                                              out_exit_rc)) {                                                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--auto-ppm") == 0) {                                                                      \
            opts->rtl_auto_ppm = 1;                                                                                    \
            analog_cli_seen |= CLI_AUTO_PPM_SEEN;                                                                      \
            if (cli_env_override("DSD_NEO_AUTO_PPM", "1") != 0) {                                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--frontend") == 0) {                                                                      \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--frontend requires a value (none|terminal|native)\n");                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            frontend_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                  \
            if (!cli_parse_frontend_option(frontend_cli, &opts->frontend_kind, out_exit_rc)) {                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--frontend=", 11) == 0) {                                                                \
            frontend_cli = argv[i] + 11;                                                                               \
            if (!cli_parse_frontend_option(frontend_cli, &opts->frontend_kind, out_exit_rc)) {                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--input-volume") == 0) {                                                                  \
            if (!cli_has_value("--input-volume", i, argc, out_exit_rc)) {                                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            input_vol_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--input-level-warn-db") == 0) {                                                           \
            if (!cli_has_value("--input-level-warn-db", i, argc, out_exit_rc)) {                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            input_warn_db_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                             \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--frame-log") == 0) {                                                                     \
            if (!cli_has_value("--frame-log", i, argc, out_exit_rc)) {                                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            frame_log_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--wav-journal") == 0) {                                                                   \
            if (!cli_has_value("--wav-journal", i, argc, out_exit_rc)) {                                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            recording_cli.wav_journal = DSD_PARSE_ARGS_NEXT_ARG();                                                     \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-sm-log") == 0) {                                                                    \
            if (!cli_has_value("--p25-sm-log", i, argc, out_exit_rc)) {                                                \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            p25_sm_log_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-mode") == 0) {                                                                     \
            if (!cli_has_value("--rdio-mode", i, argc, out_exit_rc)) {                                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_mode_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                 \
            if (!cli_parse_rdio_mode_option(rdio_mode_cli, &opts->rdio_mode, out_exit_rc)) {                           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-system-id") == 0) {                                                                \
            if (!cli_has_value("--rdio-system-id", i, argc, out_exit_rc)) {                                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_system_id_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                            \
            if (!cli_parse_rdio_system_id_option("--rdio-system-id", rdio_system_id_cli, &opts->rdio_system_id,        \
                                                 out_exit_rc)) {                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-api-url") == 0) {                                                                  \
            if (!cli_rdio_api_url_value_ok(argv, i, argc, out_exit_rc)) {                                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_api_url_cli = DSD_PARSE_ARGS_NEXT_ARG(); /* refused, never cut to another endpoint (issue #931) */    \
            if (!cli_value_fits("--rdio-api-url", "value", rdio_api_url_cli, sizeof opts->rdio_api_url,                \
                                out_exit_rc)) {                                                                        \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-api-key") == 0) {                                                                  \
            if (!cli_has_value("--rdio-api-key", i, argc, out_exit_rc)) {                                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_api_key_cli = DSD_PARSE_ARGS_NEXT_ARG(); /* refused, never cut to another key (issue #931) */         \
            if (!cli_value_fits("--rdio-api-key", "value", rdio_api_key_cli, sizeof opts->rdio_api_key,                \
                                out_exit_rc)) {                                                                        \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-upload-timeout-ms") == 0) {                                                        \
            if (!cli_has_value("--rdio-upload-timeout-ms", i, argc, out_exit_rc)) {                                    \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_upload_timeout_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-upload-retries") == 0) {                                                           \
            if (!cli_has_value("--rdio-upload-retries", i, argc, out_exit_rc)) {                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            rdio_upload_retries_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-api-delete-after-upload") == 0) {                                                  \
            rdio_api_delete_after_upload_cli = 1;                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-analog-system-id") == 0) {                                                         \
            if (!cli_has_value("--rdio-analog-system-id", i, argc, out_exit_rc)                                        \
                || !cli_parse_rdio_system_id_option("--rdio-analog-system-id", DSD_PARSE_ARGS_NEXT_ARG(),              \
                                                    &opts->rdio_analog_system_id, out_exit_rc)) {                      \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-analog-talkgroup") == 0) {                                                         \
            if (!cli_has_value("--rdio-analog-talkgroup", i, argc, out_exit_rc)                                        \
                || !cli_parse_int_range_option("--rdio-analog-talkgroup", DSD_PARSE_ARGS_NEXT_ARG(), 0, 2147483647,    \
                                               &opts->rdio_analog_talkgroup, out_exit_rc)) {                           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-unknown-talkgroup") == 0) {                                                        \
            if (!cli_has_value("--rdio-unknown-talkgroup", i, argc, out_exit_rc)                                       \
                || !cli_parse_int_range_option("--rdio-unknown-talkgroup", DSD_PARSE_ARGS_NEXT_ARG(), 0, 2147483647,   \
                                               &opts->rdio_unknown_talkgroup, out_exit_rc)) {                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--rdio-system-by-frequency") == 0) {                                                      \
            opts->rdio_system_by_frequency = 1;                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-rdio-system-by-frequency") == 0) {                                                   \
            opts->rdio_system_by_frequency = 0;                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--record-unknown-only") == 0) {                                                           \
            recording_cli.record_unknown_only = 1;                                                                     \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--analog-record-max-gap-ms") == 0) {                                                      \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--analog-record-max-gap-ms requires a millisecond value\n");                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--analog-record-max-gap-ms", DSD_PARSE_ARGS_NEXT_ARG(), 0,                 \
                                           DSD_ANALOG_RECORD_MAX_GAP_MAX_MS, &opts->analog_record_max_gap_ms,          \
                                           out_exit_rc)) {                                                             \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--analog-record-max-gap-ms=", 27) == 0) {                                                \
            if (!cli_parse_ms_range_option("--analog-record-max-gap-ms", argv[i] + 27, 0,                              \
                                           DSD_ANALOG_RECORD_MAX_GAP_MAX_MS, &opts->analog_record_max_gap_ms,          \
                                           out_exit_rc)) {                                                             \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--analog-record-preroll-ms") == 0) {                                                      \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--analog-record-preroll-ms requires a millisecond value\n");                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_parse_ms_range_option("--analog-record-preroll-ms", DSD_PARSE_ARGS_NEXT_ARG(), 0,                 \
                                           DSD_ANALOG_RECORD_PREROLL_MAX_MS, &opts->analog_record_preroll_ms,          \
                                           out_exit_rc)) {                                                             \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--analog-record-preroll-ms=", 27) == 0) {                                                \
            if (!cli_parse_ms_range_option("--analog-record-preroll-ms", argv[i] + 27, 0,                              \
                                           DSD_ANALOG_RECORD_PREROLL_MAX_MS, &opts->analog_record_preroll_ms,          \
                                           out_exit_rc)) {                                                             \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-debug-burst") == 0) {                                                               \
            opts->dmr_debug_burst = 1;                                                                                 \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-debug-unsynced") == 0) {                                                            \
            opts->dmr_debug_unsynced = 1;                                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--show-keys") == 0) {                                                                     \
            opts->show_keys = 1;                                                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-baofeng-pc5") == 0) {                                                               \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-baofeng-pc5 requires a hex key value\n");                                             \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dmr_baofeng_pc5_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-baofeng-pc5=", 18) == 0) {                                                         \
            dmr_baofeng_pc5_cli = argv[i] + 18;                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-hytera-ota-key") == 0) {                                                            \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-hytera-ota-key requires a hex key value\n");                                          \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_apply_hytera_ota_key(state, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-hytera-ota-key=", 21) == 0) {                                                      \
            if (!cli_apply_hytera_ota_key(state, argv[i] + 21, out_exit_rc)) {                                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-csi-ee72") == 0) {                                                                  \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-csi-ee72 requires a hex key value\n");                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dmr_csi_ee72_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-csi-ee72=", 15) == 0) {                                                            \
            dmr_csi_ee72_cli = argv[i] + 15;                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-vertex-ks-csv") == 0) {                                                             \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-vertex-ks-csv requires a CSV path\n");                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dmr_vertex_ks_csv_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-vertex-ks-csv=", 20) == 0) {                                                       \
            dmr_vertex_ks_csv_cli = argv[i] + 20;                                                                      \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-tg-key-csv") == 0) {                                                                \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-tg-key-csv requires a CSV path\n");                                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dmr_tg_key_csv_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                            \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-tg-key-csv=", 17) == 0) {                                                          \
            dmr_tg_key_csv_cli = argv[i] + 17;                                                                         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-chan-overrides") == 0) {                                                            \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-chan-overrides requires a CSV path\n");                                               \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_set_dmr_chan_overrides(opts, DSD_PARSE_ARGS_NEXT_ARG(), out_exit_rc)) {                           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-chan-overrides=", 21) == 0) {                                                      \
            if (!cli_set_dmr_chan_overrides(opts, argv[i] + 21, out_exit_rc)) {                                        \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-bandplan") == 0) {                                                                  \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--p25-bandplan requires a CSV path\n");                                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            p25_bandplan_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                              \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--p25-bandplan=", 15) == 0) {                                                            \
            p25_bandplan_cli = argv[i] + 15;                                                                           \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--p25-bandplan-export") == 0) {                                                           \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--p25-bandplan-export requires an output CSV path\n");                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            p25_bandplan_export_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                       \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--p25-bandplan-export=", 22) == 0) {                                                     \
            p25_bandplan_export_cli = argv[i] + 22;                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--src-csv") == 0) {                                                                       \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--src-csv requires a CSV path\n");                                                          \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            src_csv_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                                   \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--src-csv=", 10) == 0) {                                                                 \
            src_csv_cli = argv[i] + 10;                                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-force-algid") == 0) {                                                               \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--dmr-force-algid requires a hex ALGID value\n");                                           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const char* value = DSD_PARSE_ARGS_NEXT_ARG();                                                             \
            long_force_conflict_cli |= cli_force_algid_changed(dmr_force_algid_cli, value);                            \
            dmr_force_algid_cli = value;                                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--dmr-force-algid=", 18) == 0) {                                                         \
            long_force_conflict_cli |= cli_force_algid_changed(dmr_force_algid_cli, argv[i] + 18);                     \
            dmr_force_algid_cli = argv[i] + 18;                                                                        \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--key-profile-ref") == 0 || strncmp(argv[i], "--key-profile-ref=", 18) == 0) {            \
            key_profile_ref_cli =                                                                                      \
                argv[i][17] == '=' ? argv[i] + 18 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL);                 \
            if (!dsd_key_profile_ref_valid(key_profile_ref_cli)) {                                                     \
                cli_refuse_key_profile_ref(out_exit_rc);                                                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--no-decryption-keys") == 0) {                                                            \
            no_decryption_keys_cli = 1;                                                                                \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--dmr-tg-key-clear") == 0) {                                                              \
            dmr_tg_key_clear_cli = 1;                                                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--m17-scrambler-key") == 0 || strncmp(argv[i], "--m17-scrambler-key=", 20) == 0) {        \
            const char* value = argv[i][19] == '=' ? argv[i] + 20 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!value                                                                                                 \
                || dsd_key_apply_direct(state, DSD_KEY_TYPE_M17_SCRAMBLER, value, DSD_KEY_APPLY_OVERLAY)               \
                       != DSD_KEY_DIRECT_OK) {                                                                         \
                LOG_ERROR("--m17-scrambler-key expects a nonzero 2/4/6-digit hex seed\n");                             \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--m17-aes-key") == 0 || strncmp(argv[i], "--m17-aes-key=", 14) == 0) {                    \
            const char* value = argv[i][13] == '=' ? argv[i] + 14 : (i + 1 < argc ? DSD_PARSE_ARGS_NEXT_ARG() : NULL); \
            if (!value                                                                                                 \
                || dsd_key_apply_direct(state, DSD_KEY_TYPE_M17_AES, value, DSD_KEY_APPLY_OVERLAY)                     \
                       != DSD_KEY_DIRECT_OK) {                                                                         \
                LOG_ERROR("--m17-aes-key expects a nonzero 32/48/64-digit hex key\n");                                 \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--m17-signature-public-key") == 0) {                                                      \
            if (i + 1 >= argc) {                                                                                       \
                LOG_ERROR("--m17-signature-public-key requires a 64-byte hex P-256 public key\n");                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            m17_signature_public_key_cli = DSD_PARSE_ARGS_NEXT_ARG();                                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strncmp(argv[i], "--m17-signature-public-key=", 27) == 0) {                                                \
            m17_signature_public_key_cli = argv[i] + 27;                                                               \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--auto-ppm-snr") == 0) {                                                                  \
            if (!cli_has_value("--auto-ppm-snr", i, argc, out_exit_rc)) {                                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            double snr_db = 0.0;                                                                                       \
            if (!cli_number_value("--auto-ppm-snr", i, DSD_PARSE_ARGS_NEXT_ARG(), &snr_db, out_exit_rc)                \
                || cli_env_override_number("DSD_NEO_AUTO_PPM_SNR_DB", snr_db, out_exit_rc) != 0) {                     \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--tg-lockout-session") == 0 || strcmp(argv[i], "--tg-lockout-persist") == 0) {            \
            opts->persist_tg_lockouts = strcmp(argv[i], "--tg-lockout-persist") == 0;                                  \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--enc-lockout") == 0) {                                                                   \
            opts->trunk_tune_enc_calls = 0;                                                                            \
            LOG_INFO("NOTICE: P25: Encrypted call lockout: On (silently classify and follow usable keys).\n");         \
            continue;                                                                                                  \
        }                                                                                                              \
        if (strcmp(argv[i], "--enc-follow") == 0) {                                                                    \
            opts->trunk_tune_enc_calls = 1;                                                                            \
            LOG_INFO("NOTICE: P25: Encrypted call lockout: Off (follow encrypted).\n");                                \
            continue;                                                                                                  \
        }                                                                                                              \
    }

#define DSD_PARSE_ARGS_IQ_PRE_BLOCK()                                                                                  \
    if (iq_capture_cli) {                                                                                              \
        char err_buf[256];                                                                                             \
        char data_path[2048];                                                                                          \
        char meta_path[2048];                                                                                          \
        int rc = dsd_iq_capture_derive_paths(iq_capture_cli, data_path, sizeof(data_path), meta_path,                  \
                                             sizeof(meta_path), err_buf, sizeof(err_buf));                             \
        if (rc != DSD_IQ_OK) {                                                                                         \
            LOG_ERROR("Invalid --iq-capture path: %s\n", err_buf[0] ? err_buf : "failed to derive paths");             \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        opts->iq_capture_requested = 1;                                                                                \
        DSD_SNPRINTF(opts->iq_capture_path, sizeof(opts->iq_capture_path), "%s", iq_capture_cli);                      \
    }                                                                                                                  \
                                                                                                                       \
    if (iq_capture_format_cli) {                                                                                       \
        if (strcmp(iq_capture_format_cli, "cu8") == 0) {                                                               \
            opts->iq_capture_format = DSD_IQ_FORMAT_CU8;                                                               \
        } else if (strcmp(iq_capture_format_cli, "cf32") == 0) {                                                       \
            opts->iq_capture_format = DSD_IQ_FORMAT_CF32;                                                              \
        } else {                                                                                                       \
            LOG_ERROR("Invalid --iq-capture-format value" CLI_Q " (expected cu8 or cf32)\n",                           \
                      CLI_QA(iq_capture_format_cli));                                                                  \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
    }                                                                                                                  \
                                                                                                                       \
    if (iq_capture_max_mb_cli) {                                                                                       \
        uint64_t mb = 0;                                                                                               \
        if (!cli_parse_decimal_u64(iq_capture_max_mb_cli, &mb)) {                                                      \
            LOG_ERROR("Invalid --iq-capture-max-mb value" CLI_Q " (expected decimal MB)\n",                            \
                      CLI_QA(iq_capture_max_mb_cli));                                                                  \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        if (mb > (UINT64_MAX / (1024ULL * 1024ULL))) {                                                                 \
            LOG_ERROR("--iq-capture-max-mb value is too large\n");                                                     \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        opts->iq_capture_max_bytes = mb * 1024ULL * 1024ULL;                                                           \
    }                                                                                                                  \
                                                                                                                       \
    if (symbol_capture_format_cli) {                                                                                   \
        if (strcmp(symbol_capture_format_cli, "soft") != 0 && strcmp(symbol_capture_format_cli, "legacy") != 0) {      \
            LOG_ERROR("Invalid --symbol-capture-format value" CLI_Q " (expected soft or legacy)\n",                    \
                      CLI_QA(symbol_capture_format_cli));                                                              \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
        LOG_INFO("NOTICE: Symbol capture format: soft/v2%s\n",                                                         \
                 strcmp(symbol_capture_format_cli, "legacy") == 0 ? " (legacy spelling accepted)" : "");               \
    }                                                                                                                  \
                                                                                                                       \
    if (iq_replay_cli) {                                                                                               \
        opts->iq_replay_requested = 1;                                                                                 \
        DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", iq_replay_cli);                         \
    }                                                                                                                  \
    if (iq_loop_cli) {                                                                                                 \
        opts->iq_replay_loop = 1;                                                                                      \
    }                                                                                                                  \
    if (cli_apply_real_if_args(opts, &real_if_cli, iq_replay_cli != NULL || iq_info_cli != NULL) != 0) {               \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    if (cli_real_if_settings_word(&real_if_cli) && !real_if_cli.iq_replay_if) {                                        \
        analog_cli_seen |= CLI_IF_SETTINGS_SEEN;                                                                       \
    }                                                                                                                  \
    if (iq_replay_rate_cli) {                                                                                          \
        if (strcmp(iq_replay_rate_cli, "fast") == 0) {                                                                 \
            opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;                                                       \
        } else if (strcmp(iq_replay_rate_cli, "realtime") == 0) {                                                      \
            opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_REALTIME;                                                   \
        } else {                                                                                                       \
            LOG_ERROR("Invalid --iq-replay-rate value" CLI_Q " (expected fast or realtime)\n",                         \
                      CLI_QA(iq_replay_rate_cli));                                                                     \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
        }                                                                                                              \
    }                                                                                                                  \
                                                                                                                       \
    if (opts->iq_capture_requested && opts->iq_replay_requested) {                                                     \
        LOG_ERROR("Cannot combine --iq-capture with --iq-replay in the same invocation\n");                            \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
                                                                                                                       \
    if (iq_info_cli && cli_refuse_if_settings_for_iq_info(&real_if_cli) != 0) {                                        \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    if (cli_refuse_if_settings_before_short_opts(opts, &real_if_cli, argc, argv) != 0) {                               \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    if (iq_info_cli) {                                                                                                 \
        dsd_iq_replay_config info_cfg;                                                                                 \
        DSD_MEMSET(&info_cfg, 0, sizeof(info_cfg));                                                                    \
        char err_buf[256] = {0};                                                                                       \
        dsd_iq_replay_open_opts info_open_opts;                                                                        \
        dsd_iq_replay_open_opts_from(opts, &info_open_opts);                                                           \
        int rc = dsd_iq_replay_read_metadata_with(iq_info_cli, &info_open_opts, &info_cfg, err_buf, sizeof(err_buf));  \
        if (rc != DSD_IQ_OK) {                                                                                         \
            LOG_ERROR("--iq-info: %s\n", err_buf[0] ? err_buf : "failed to parse metadata");                           \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ONE_SHOT;                                                                                 \
        }                                                                                                              \
        dsd_stat_t st;                                                                                                 \
        if (dsd_stat_path(info_cfg.data_path, &st) != 0 || st.st_size < 0) {                                           \
            LOG_ERROR("--iq-info: failed to stat data file '%s'\n", info_cfg.data_path);                               \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ONE_SHOT;                                                                                 \
        }                                                                                                              \
        rc = dsd_iq_info_print(&info_cfg, iq_info_cli, (uint64_t)st.st_size, stdout, stderr);                          \
        dsd_iq_replay_config_clear(&info_cfg);                                                                         \
        cli_set_exit_rc(out_exit_rc, (rc == DSD_IQ_OK) ? 0 : 1);                                                       \
        return DSD_PARSE_ONE_SHOT;                                                                                     \
    }

#define DSD_PARSE_ARGS_IQ_REPLAY_RADIO_BLOCK()                                                                         \
    dsd_iq_replay_config replay_cfg;                                                                                   \
    DSD_MEMSET(&replay_cfg, 0, sizeof(replay_cfg));                                                                    \
    char err_buf[256] = {0};                                                                                           \
    dsd_iq_replay_open_opts replay_open_opts;                                                                          \
    dsd_iq_replay_open_opts_from(opts, &replay_open_opts);                                                             \
    int rc =                                                                                                           \
        dsd_iq_replay_open_with(opts->iq_replay_path, &replay_open_opts, &replay_cfg, NULL, err_buf, sizeof(err_buf)); \
    if (rc != DSD_IQ_OK) {                                                                                             \
        LOG_ERROR("--iq-replay: %s\n", err_buf[0] ? err_buf : "failed to parse metadata");                             \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
                                                                                                                       \
    dsd_stat_t st;                                                                                                     \
    if (dsd_stat_path(replay_cfg.data_path, &st) != 0 || st.st_size < 0) {                                             \
        LOG_ERROR("--iq-replay: failed to stat data file '%s'\n", replay_cfg.data_path);                               \
        dsd_iq_replay_config_clear(&replay_cfg);                                                                       \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    uint64_t effective_bytes = 0;                                                                                      \
    int size_mismatch = 0;                                                                                             \
    rc = dsd_iq_replay_measure(&replay_cfg, (uint64_t)st.st_size, &effective_bytes, &size_mismatch);                   \
    if (rc != DSD_IQ_OK) {                                                                                             \
        LOG_ERROR("--iq-replay: failed to compute effective replay bytes\n");                                          \
        dsd_iq_replay_config_clear(&replay_cfg);                                                                       \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    rc = dsd_iq_replay_validate_effective_bytes_for_replay(effective_bytes, opts->iq_replay_loop);                     \
    if (rc != DSD_IQ_OK) {                                                                                             \
        LOG_ERROR("--iq-replay: no aligned I/Q samples available for replay\n");                                       \
        dsd_iq_replay_config_clear(&replay_cfg);                                                                       \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    if (replay_cfg.open_notice[0] != '\0') {                                                                           \
        LOG_WARN("IQ replay: %s\n", replay_cfg.open_notice);                                                           \
    }                                                                                                                  \
    if (replay_cfg.container == DSD_IQ_REPLAY_CONTAINER_WAV) {                                                         \
        cli_log_iq_replay_wav_summary(&replay_cfg, effective_bytes, size_mismatch);                                    \
    } else if (size_mismatch) {                                                                                        \
        LOG_WARN("IQ replay metadata/data size mismatch: metadata=%" PRIu64 " actual=%" PRIu64 "\n",                   \
                 replay_cfg.data_bytes, (uint64_t)st.st_size);                                                         \
    }                                                                                                                  \
                                                                                                                       \
    if (replay_cfg.center_frequency_hz > UINT32_MAX) {                                                                 \
        LOG_ERROR("--iq-replay: center_frequency_hz %" PRIu64 " exceeds RTL path range\n",                             \
                  replay_cfg.center_frequency_hz);                                                                     \
        dsd_iq_replay_config_clear(&replay_cfg);                                                                       \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    opts->rtlsdr_center_freq = (uint32_t)replay_cfg.center_frequency_hz;                                               \
    opts->rtlsdr_ppm_error = replay_cfg.ppm;                                                                           \
    opts->rtl_gain_value = dsd_iq_replay_configured_gain_db(&replay_cfg, opts->rtl_gain_value);                        \
    opts->audio_in_type = AUDIO_IN_RTL;                                                                                \
    if (cli_set_iqreplay_audio_dev(opts, opts->iq_replay_path) != 0) {                                                 \
        LOG_ERROR("--iq-replay path is too long\n");                                                                   \
        dsd_iq_replay_config_clear(&replay_cfg);                                                                       \
        cli_set_exit_rc(out_exit_rc, 1);                                                                               \
        return DSD_PARSE_ERROR;                                                                                        \
    }                                                                                                                  \
    dsd_iq_replay_config_clear(&replay_cfg);

#define DSD_PARSE_ARGS_TRAILING_BLOCK()                                                                                  \
    /* --calc-lcn: its settings become the session's overrides the calculator reads, and it runs on the file resolved \
       here. The CSV itself is no override: a later direct parse in this session must not run it again. */  \
    if (calc_csv_cli) {                                                                                                  \
        /* Opened once, here, and read from this open: no second open can find another file (issue #1037). */            \
        char calc_opened[DSD_CLI_LOCAL_PATH_MAX];                                                                        \
        FILE* calc_fp = cli_open_existing_local_file_option("--calc-lcn", calc_csv_cli, calc_opened,                     \
                                                            sizeof calc_opened, out_exit_rc);                            \
        if (calc_fp == NULL) {                                                                                           \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        const struct {                                                                                                   \
            const char* option;                                                                                          \
            const char* env;                                                                                             \
            const char* text;                                                                                            \
        } calc_settings[] = {                                                                                            \
            {"--calc-step", "DSD_NEO_DMR_T3_STEP_HZ", calc_step_cli},                                                    \
            {"--calc-cc-freq", "DSD_NEO_DMR_T3_CC_FREQ", calc_ccf_cli},                                                  \
            {"--calc-cc-lcn", "DSD_NEO_DMR_T3_CC_LCN", calc_ccl_cli},                                                    \
            {"--calc-start-lcn", "DSD_NEO_DMR_T3_START_LCN", calc_start_cli},                                            \
        };                                                                                                               \
        for (size_t k = 0; k < sizeof calc_settings / sizeof calc_settings[0]; k++) {                                    \
            double calc_checked = 0.0;                                                                                   \
            if (calc_settings[k].text == NULL) {                                                                         \
                continue;                                                                                                \
            }                                                                                                            \
            /* The text as given: a frequency keeps its MHz reading. */                                                  \
            if (!cli_number_value(calc_settings[k].option, 0, calc_settings[k].text, &calc_checked, out_exit_rc)         \
                || cli_env_override(calc_settings[k].env, calc_settings[k].text) != 0) {                                 \
                (void)fclose(calc_fp);                                                                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                         \
                return DSD_PARSE_ERROR;                                                                                  \
            }                                                                                                            \
        }                                                                                                                \
        /* The calculator reads the settings just set: a config that could not be published would run it with the  \
           settings it had. */     \
        if (cli_publish_config(out_exit_rc) != 0) {                                                                      \
            (void)fclose(calc_fp);                                                                                       \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        *out_config_published = 1; /* published, checked, just above: the map is the last word */                        \
        int rc = cli_calc_on_stream(calc_fp, calc_opened);                                                               \
        cli_set_exit_rc(out_exit_rc, rc);                                                                                \
        return DSD_PARSE_ONE_SHOT;                                                                                       \
    }                                                                                                                    \
                                                                                                                         \
    /* Environment fallback: its own settings only (a --calc-* setting needs --calc-lcn, the value pass), decided on   \
       a config published after the pre-scan's overrides: a stale one could run another CSV, or print a map a          \
       later publication then fails (issue #1037). */ \
    if (cli_publish_config(out_exit_rc) != 0) {                                                                          \
        return DSD_PARSE_ERROR;                                                                                          \
    }                                                                                                                    \
    cfg = dsd_neo_get_config();                                                                                          \
    if (cfg && cfg->dmr_t3_calc_csv_too_long) {                                                                          \
        LOG_ERROR("DSD_NEO_DMR_T3_CALC_CSV is longer than %d bytes\n", (int)sizeof cfg->dmr_t3_calc_csv - 1);            \
        cli_set_exit_rc(out_exit_rc, 1);                                                                                 \
        return DSD_PARSE_ERROR;                                                                                          \
    }                                                                                                                    \
    if (cfg && cfg->dmr_t3_calc_csv_is_set && cfg->dmr_t3_calc_csv[0] != '\0') {                                         \
        char calc_env_opened[DSD_CLI_LOCAL_PATH_MAX];                                                                    \
        FILE* calc_env_fp = cli_open_existing_local_file_option("DSD_NEO_DMR_T3_CALC_CSV", cfg->dmr_t3_calc_csv,         \
                                                                calc_env_opened, sizeof calc_env_opened, out_exit_rc);   \
        if (calc_env_fp == NULL) {                                                                                       \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        *out_config_published = 1; /* published, checked, just above: the map is the last word */                        \
        int rc = cli_calc_on_stream(calc_env_fp, calc_env_opened);                                                       \
        cli_set_exit_rc(out_exit_rc, rc);                                                                                \
        return DSD_PARSE_ONE_SHOT;                                                                                       \
    }                                                                                                                    \
                                                                                                                         \
    if (net_cli.rtl_udp_seen) {                                                                                          \
        int p = (int)net_cli.rtl_udp_port;                                                                               \
        opts->rtl_udp_port = p;                                                                                          \
        if (net_cli.rtl_udp_bindaddr) {                                                                                  \
            DSD_SNPRINTF(opts->rtl_udp_bindaddr, sizeof opts->rtl_udp_bindaddr, "%s", net_cli.rtl_udp_bindaddr);         \
            opts->rtl_udp_bindaddr[sizeof opts->rtl_udp_bindaddr - 1] = '\0';                                            \
        }                                                                                                                \
        if (p > 0) {                                                                                                     \
            LOG_INFO("NOTICE: RTL: external UDP retune control enabled on %s:%d\n", opts->rtl_udp_bindaddr, p);          \
        } else {                                                                                                         \
            LOG_INFO("NOTICE: RTL: external UDP retune control disabled\n");                                             \
        }                                                                                                                \
    } else if (net_cli.rtl_udp_bindaddr) {                                                                               \
        DSD_SNPRINTF(opts->rtl_udp_bindaddr, sizeof opts->rtl_udp_bindaddr, "%s", net_cli.rtl_udp_bindaddr);             \
        opts->rtl_udp_bindaddr[sizeof opts->rtl_udp_bindaddr - 1] = '\0';                                                \
    }                                                                                                                    \
                                                                                                                         \
    if (cli_resolve_api_options(opts, &net_cli) != 0) {                                                                  \
        cli_set_exit_rc(out_exit_rc, 1);                                                                                 \
        return DSD_PARSE_ERROR;                                                                                          \
    }                                                                                                                    \
                                                                                                                         \
    if (frontend_cli) { /* each occurrence was read and checked where it stands (cli_parse_frontend_option()) */         \
        if (dsd_strcasecmp(frontend_cli, "native") == 0) {                                                               \
            LOG_INFO("NOTICE: Frontend: native compatibility alias uses headless mode\n");                               \
        } else {                                                                                                         \
            LOG_INFO("NOTICE: Frontend: %s\n", cli_frontend_kind_name(opts->frontend_kind));                             \
        }                                                                                                                \
    }                                                                                                                    \
                                                                                                                         \
    /* Apply input volume and warn threshold */                                                                          \
    if (input_vol_cli) {                                                                                                 \
        long parsed_mv = 0;                                                                                              \
        if (!cli_parse_long_option("--input-volume", input_vol_cli, 10, &parsed_mv, out_exit_rc)) {                      \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        const int mv = cli_clamp_long_to_int(parsed_mv, 1, 16);                                                          \
        opts->input_volume_multiplier = mv;                                                                              \
        char b[16];                                                                                                      \
        DSD_SNPRINTF(b, sizeof b, "%d", mv);                                                                             \
        if (cli_env_override("DSD_NEO_INPUT_VOLUME", b) != 0) {                                                          \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        LOG_INFO("NOTICE: Input volume multiplier: %dx\n", mv);                                                          \
    } else if (cfg && cfg->input_volume_is_set) {                                                                        \
        opts->input_volume_multiplier = cfg->input_volume_multiplier;                                                    \
        LOG_INFO("NOTICE: Input volume multiplier (env): %dx\n", opts->input_volume_multiplier);                         \
    }                                                                                                                    \
    if (input_warn_db_cli) {                                                                                             \
        double thr = 0.0;                                                                                                \
        if (!cli_number_value("--input-level-warn-db", 0, input_warn_db_cli, &thr, out_exit_rc)                          \
            || cli_env_override_number("DSD_NEO_INPUT_WARN_DB", thr, out_exit_rc) != 0) {                                \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        opts->input_warn_db = thr;                                                                                       \
        char thr_shown[40];                                                                                              \
        cli_notice_number(thr_shown, sizeof thr_shown, thr);                                                             \
        LOG_INFO("NOTICE: Low input warning threshold: %s dBFS\n", thr_shown);                                           \
    } else if (cfg && cfg->input_warn_db_is_set) {                                                                       \
        opts->input_warn_db = cfg->input_warn_db;                                                                        \
        char thr_env_shown[40];                                                                                          \
        cli_notice_number(thr_env_shown, sizeof thr_env_shown, opts->input_warn_db);                                     \
        LOG_INFO("NOTICE: Low input warning threshold (env): %s dBFS\n", thr_env_shown);                                 \
    }                                                                                                                    \
                                                                                                                         \
    if (frame_log_cli) {                                                                                                 \
        if (!cli_path_fits("--frame-log", frame_log_cli, sizeof opts->frame_log_file, out_exit_rc)) {                    \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->frame_log_file, sizeof opts->frame_log_file, "%s", frame_log_cli);                            \
        opts->frame_log_file[sizeof opts->frame_log_file - 1] = '\0';                                                    \
        opts->frame_log_open_error_reported = 0;                                                                         \
        opts->frame_log_write_error_reported = 0;                                                                        \
        dsd_frame_log_close(opts);                                                                                       \
        LOG_INFO("NOTICE: Frame log file: %s\n", opts->frame_log_file);                                                  \
    }                                                                                                                    \
    if (recording_cli.wav_journal) {                                                                                     \
        if (!cli_path_fits("--wav-journal", recording_cli.wav_journal, sizeof opts->wav_journal_file, out_exit_rc)) {    \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->wav_journal_file, sizeof opts->wav_journal_file, "%s", recording_cli.wav_journal);            \
        LOG_INFO("NOTICE: Call recording journal: %s\n", opts->wav_journal_file);                                        \
    }                                                                                                                    \
    if (p25_sm_log_cli) {                                                                                                \
        if (!cli_path_fits("--p25-sm-log", p25_sm_log_cli, sizeof opts->p25_sm_log_file, out_exit_rc)) {                 \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->p25_sm_log_file, sizeof opts->p25_sm_log_file, "%s", p25_sm_log_cli);                         \
        opts->p25_sm_log_file[sizeof opts->p25_sm_log_file - 1] = '\0';                                                  \
        opts->p25_sm_log_open_error_reported = 0;                                                                        \
        opts->p25_sm_log_write_error_reported = 0;                                                                       \
        dsd_p25_sm_log_close(opts);                                                                                      \
        LOG_INFO("NOTICE: P25 SM log file: %s\n", opts->p25_sm_log_file);                                                \
    }                                                                                                                    \
                                                                                                                         \
    if (rdio_mode_cli) { /* each occurrence was read and checked where it stands (cli_parse_rdio_mode_option()) */       \
        LOG_INFO("NOTICE: Rdio export mode: %s\n", dsd_rdio_mode_to_string(opts->rdio_mode));                            \
    }                                                                                                                    \
    if (rdio_system_id_cli) { /* read and checked where each occurrence stands */                                        \
        LOG_INFO("NOTICE: Rdio system ID: %d\n", opts->rdio_system_id);                                                  \
    }                                                                                                                    \
    if (rdio_api_url_cli) {                                                                                              \
        DSD_SNPRINTF(opts->rdio_api_url, sizeof opts->rdio_api_url, "%s", rdio_api_url_cli);                             \
        opts->rdio_api_url[sizeof opts->rdio_api_url - 1] = '\0';                                                        \
        LOG_INFO("NOTICE: Rdio API URL configured\n"); /* a URL can carry credentials: never printed (issue #931) */     \
    }                                                                                                                    \
    if (rdio_api_key_cli) {                                                                                              \
        DSD_SNPRINTF(opts->rdio_api_key, sizeof opts->rdio_api_key, "%s", rdio_api_key_cli);                             \
        opts->rdio_api_key[sizeof opts->rdio_api_key - 1] = '\0';                                                        \
        LOG_INFO("NOTICE: Rdio API key configured\n");                                                                   \
    }                                                                                                                    \
    if (rdio_upload_timeout_cli) {                                                                                       \
        long parsed_timeout_ms = 0;                                                                                      \
        if (!cli_parse_long_option("--rdio-upload-timeout-ms", rdio_upload_timeout_cli, 10, &parsed_timeout_ms,          \
                                   out_exit_rc)) {                                                                       \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        const int timeout_ms = cli_clamp_long_to_int(parsed_timeout_ms, 100, 120000);                                    \
        opts->rdio_upload_timeout_ms = timeout_ms;                                                                       \
        LOG_INFO("NOTICE: Rdio upload timeout: %d ms\n", opts->rdio_upload_timeout_ms);                                  \
    }                                                                                                                    \
    if (rdio_upload_retries_cli) {                                                                                       \
        long parsed_retries = 0;                                                                                         \
        if (!cli_parse_long_option("--rdio-upload-retries", rdio_upload_retries_cli, 10, &parsed_retries,                \
                                   out_exit_rc)) {                                                                       \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        const int retries = cli_clamp_long_to_int(parsed_retries, 0, 10);                                                \
        opts->rdio_upload_retries = retries;                                                                             \
        LOG_INFO("NOTICE: Rdio upload retries: %d\n", opts->rdio_upload_retries);                                        \
    }                                                                                                                    \
    if (rdio_api_delete_after_upload_cli) {                                                                              \
        opts->rdio_api_delete_after_upload = 1;                                                                          \
        LOG_INFO("NOTICE: Rdio API delete-after-upload enabled\n");                                                      \
    }                                                                                                                    \
    if (recording_cli.record_unknown_only) {                                                                             \
        opts->record_unknown_only = 1;                                                                                   \
        LOG_INFO("NOTICE: Recording only talkgroups not in the talkgroup list\n");                                       \
    }                                                                                                                    \
                                                                                                                         \
    if (dmr_baofeng_pc5_cli) {                                                                                           \
        if (baofeng_ap_pc5_keystream_creation(state, dmr_baofeng_pc5_cli, opts->show_keys) != 0) {                       \
            LOG_ERROR("Invalid --dmr-baofeng-pc5 value\n");                                                              \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
    }                                                                                                                    \
    if (dmr_csi_ee72_cli) {                                                                                              \
        if (connect_systems_ee72_key_creation(state, dmr_csi_ee72_cli, opts->show_keys) != 0) {                          \
            LOG_ERROR("Invalid --dmr-csi-ee72 value\n");                                                                 \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
    }                                                                                                                    \
    if (dmr_vertex_ks_csv_cli) {                                                                                         \
        char vertex_ks_path[DSD_CLI_LOCAL_PATH_MAX];                                                                     \
        if (!cli_resolve_existing_local_file_option("--dmr-vertex-ks-csv", dmr_vertex_ks_csv_cli, vertex_ks_path,        \
                                                    sizeof vertex_ks_path, out_exit_rc)) {                               \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        if (csvVertexKsImport(state, vertex_ks_path) != 0) {                                                             \
            LOG_ERROR("Invalid --dmr-vertex-ks-csv value\n");                                                            \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
    }                                                                                                                    \
    if (dmr_tg_key_csv_cli) {                                                                                            \
        char tg_key_path[DSD_CLI_LOCAL_PATH_MAX];                                                                        \
        if (!cli_resolve_existing_local_file_option("--dmr-tg-key-csv", dmr_tg_key_csv_cli, tg_key_path,                 \
                                                    sizeof tg_key_path, out_exit_rc)) {                                  \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        if (csvDmrTgKeyImport(state, tg_key_path) != 0) {                                                                \
            LOG_ERROR("Invalid --dmr-tg-key-csv value\n");                                                               \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
    }                                                                                                                    \
    if (p25_bandplan_cli) {                                                                                              \
        p25_bandplan_cli_seen = 1;                                                                                       \
        /* Trunk-scan targets carry their own p25_bandplan_csv; a global plan would shadow them. Decided    \
           here, before the import, so a rejected command line leaves the IDEN tables untouched. */            \
        if (opts->trunk_scan_enabled) {                                                                                  \
            LOG_ERROR("--p25-bandplan cannot be combined with --trunk-scan; use per-target p25_bandplan_csv\n");         \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        char bandplan_path[DSD_CLI_LOCAL_PATH_MAX];                                                                      \
        if (!cli_resolve_existing_local_file_option("--p25-bandplan", p25_bandplan_cli, bandplan_path,                   \
                                                    sizeof bandplan_path, out_exit_rc)) {                                \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        if (strlen(bandplan_path) >= sizeof opts->p25_bandplan_in_file) {                                                \
            LOG_ERROR("--p25-bandplan path is too long\n");                                                              \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, "%s", bandplan_path);                \
        opts->p25_bandplan_in_file[sizeof opts->p25_bandplan_in_file - 1] = '\0';                                        \
        if (csvP25BandplanImport(opts, state) != 0) {                                                                    \
            opts->p25_bandplan_in_file[0] = '\0';                                                                        \
            LOG_ERROR("Invalid --p25-bandplan value\n");                                                                 \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        LOG_INFO("NOTICE: Imported P25 band plan from %s\n", opts->p25_bandplan_in_file);                                \
    }                                                                                                                    \
    if (p25_bandplan_export_cli) {                                                                                       \
        /* Output path, written once at clean shutdown by the engine: only the shape is checked here. */                 \
        if (p25_bandplan_export_cli[0] == '\0'                                                                           \
            || strlen(p25_bandplan_export_cli) >= sizeof opts->p25_bandplan_export_file) {                               \
            LOG_ERROR("Invalid --p25-bandplan-export value\n");                                                          \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->p25_bandplan_export_file, sizeof opts->p25_bandplan_export_file, "%s",                        \
                     p25_bandplan_export_cli);                                                                           \
        opts->p25_bandplan_export_file[sizeof opts->p25_bandplan_export_file - 1] = '\0';                                \
        LOG_INFO("NOTICE: P25 band plan export file: %s\n", opts->p25_bandplan_export_file);                             \
    }                                                                                                                    \
    if (src_csv_cli) {                                                                                                   \
        opts->src_in_file[0] = '\0';                                                                                     \
        char src_path[DSD_CLI_LOCAL_PATH_MAX];                                                                           \
        if (!cli_resolve_existing_local_file_option("--src-csv", src_csv_cli, src_path, sizeof src_path,                 \
                                                    out_exit_rc)) {                                                      \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        if (strlen(src_path) >= sizeof opts->src_in_file) {                                                              \
            LOG_ERROR("--src-csv path is too long\n");                                                                   \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        DSD_SNPRINTF(opts->src_in_file, sizeof opts->src_in_file, "%s", src_path);                                       \
        opts->src_in_file[sizeof opts->src_in_file - 1] = '\0';                                                          \
        if (csvSrcImport(opts, state) != 0) {                                                                            \
            opts->src_in_file[0] = '\0';                                                                                 \
            LOG_ERROR("Invalid --src-csv value\n");                                                                      \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        LOG_INFO("NOTICE: Imported source ID list from %s\n", opts->src_in_file);                                        \
    }                                                                                                                    \
    if (dmr_force_algid_cli) {                                                                                           \
        uint64_t alg = 0U;                                                                                               \
        if (!cli_parse_force_algid(dmr_force_algid_cli, &alg)) {                                                         \
            LOG_ERROR("Invalid --dmr-force-algid value\n");                                                              \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        state->M = (int)(alg & 0xFFU);                                                                                   \
        LOG_INFO("NOTICE: Force DMR ALG ID 0x%02X over Missing PI header/LE Encryption Identifiers (DMR)\n",             \
                 state->M);                                                                                              \
    }                                                                                                                    \
    if (m17_signature_public_key_cli) {                                                                                  \
        char hex[(DSD_ECDSA_P256_PUBLIC_KEY_BYTES * 2U) + 1U];                                                           \
        size_t nhex = 0U;                                                                                                \
        if (!cli_collect_hex_digits(m17_signature_public_key_cli, hex, sizeof hex, &nhex)                                \
            || dsd_parse_hex_bytes_exact(hex, nhex, state->m17_signature_public_key,                                     \
                                         sizeof(state->m17_signature_public_key))                                        \
                   != 0) {                                                                                               \
            LOG_ERROR("Invalid --m17-signature-public-key value\n");                                                     \
            cli_set_exit_rc(out_exit_rc, 1);                                                                             \
            return DSD_PARSE_ERROR;                                                                                      \
        }                                                                                                                \
        state->m17_signature_public_key_loaded = 1U;                                                                     \
        state->m17_signature_verification_status = 0U;                                                                   \
        LOG_INFO("NOTICE: M17 signature public key loaded for secp256r1 verification\n");                                \
    }

static void
cli_finish_force_options(dsd_opts* opts, dsd_state* state, unsigned int choices, int long_force, int have_long,
                         int clear_force, int strict_crc, int long_conflict) {
    if (clear_force) {
        state->M = 0;
    }
    if (strict_crc) {
        dsd_opts_set_relaxed_crc(opts, 0);
    }
    int conflict = choices == 3U || long_conflict;
    if (have_long) {
        conflict |= (choices & 1U) && long_force != 1;
        conflict |= (choices & 2U) && long_force != 0x21;
    }
    conflict |= clear_force && (choices || (have_long && long_force != 0));
    if (conflict) {
        LOG_WARN("WARNING: Conflicting force options; effective force mode is 0x%02X. "
                 "Use per-row options for mixed scans.\n",
                 state->M);
    }
}

/* getopt() runs once per parse, and a process parses more than once (unit tests, bootstrap flows). */
static void
cli_reset_getopt(void) {
    dsd_getopt_reset();
}

static int
cli_finish_airspy_input(dsd_opts* opts, int parse_rc, int* out_exit_rc) {
    if (parse_rc == DSD_PARSE_CONTINUE && dsd_normalize_airspy_input_spec(opts) != 0) {
        LOG_ERROR("Invalid Airspy input. Use airspy[:serial=<16 hex digits>][:frequency].\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    return parse_rc;
}

/* A scan option does nothing without -Y or --trunk-scan. The warning names the flag when argv set the value and the
 * [trunking] key when only the config file did, so the user is pointed at the place to change it. */
static void
dsd_warn_ineffective_scan_opt(int active, unsigned int cli_seen, const char* flag, const char* ini_key) {
    if (!active) {
        return;
    }
    LOG_WARN("WARNING: %s has no effect without -Y or --trunk-scan.\n", cli_seen ? flag : ini_key);
}

/* The skip-silent reading length (#834) only shapes the skip-silent check: under a scan with skip-silent off it does
 * nothing, and the warning names the flag or the [trunking] key as dsd_warn_ineffective_scan_opt() does. */
static void
dsd_warn_skip_silent_ms_without_skip_silent(const dsd_opts* opts, unsigned int seen) {
    if (opts->scan_skip_silent_ms <= 0 || opts->scan_skip_silent) {
        return;
    }
    LOG_WARN("WARNING: %s has no effect without --scan-skip-silent.\n",
             (seen & CLI_SCAN_SKIP_SILENT_MS_SEEN) ? "--scan-skip-silent-ms" : "[trunking] scan_skip_silent_ms");
}

static void
dsd_warn_ineffective_scan_opts(const dsd_opts* opts, unsigned int seen) {
    if (opts->scanner_mode || opts->trunk_scan_enabled) {
        dsd_warn_skip_silent_ms_without_skip_silent(opts, seen);
        return;
    }
    dsd_warn_ineffective_scan_opt(opts->scan_voice_only, seen & CLI_SCAN_VOICE_ONLY_SEEN, "--scan-voice-only",
                                  "[trunking] scan_voice_only");
    dsd_warn_ineffective_scan_opt(opts->scan_max_visit_ms > 0, seen & CLI_SCAN_MAX_VISIT_SEEN, "--scan-max-visit-ms",
                                  "[trunking] scan_max_visit_ms");
    dsd_warn_ineffective_scan_opt(opts->scan_skip_silent, seen & CLI_SCAN_SKIP_SILENT_SEEN, "--scan-skip-silent",
                                  "[trunking] scan_skip_silent");
    dsd_warn_ineffective_scan_opt(opts->scan_skip_silent_ms > 0, seen & CLI_SCAN_SKIP_SILENT_MS_SEEN,
                                  "--scan-skip-silent-ms", "[trunking] scan_skip_silent_ms");
}

/* What runs once every option has been read, whatever order they came in. @p analog_cli_seen has bit
   1 << dsd_analog_demod set for each analog width option given (and CLI_TONE_FILTER_SEEN for a tone switch,
   CLI_SCAN_*_SEEN for each scan option, and the tuning options' bits a fixed live stream refuses). */
static int
cli_finish_parse(dsd_opts* opts, const dsd_state* state, int parse_rc, int analog_cli_seen, int* out_exit_rc) {
    parse_rc = cli_refuse_tuning_on_fixed_stream(opts, analog_cli_seen, parse_rc, out_exit_rc);
    parse_rc = cli_refuse_if_settings_without_if(opts, analog_cli_seen, parse_rc, out_exit_rc);
    parse_rc = cli_finish_airspy_input(opts, parse_rc, out_exit_rc);
    if (parse_rc == DSD_PARSE_CONTINUE && (analog_cli_seen & (1 << DSD_ANALOG_DEMOD_FM))) {
        cli_warn_analog_width_without_radio(opts, DSD_ANALOG_DEMOD_FM, "--nfm-bandwidth-hz");
    }
    if (parse_rc == DSD_PARSE_CONTINUE && (analog_cli_seen & (1 << DSD_ANALOG_DEMOD_AM))) {
        cli_warn_analog_width_without_radio(opts, DSD_ANALOG_DEMOD_AM, "--am-bandwidth-hz");
    }
    if (parse_rc == DSD_PARSE_CONTINUE) {
        cli_warn_tone_filter_without_fm_monitor(opts, state);
        dsd_warn_ineffective_scan_opts(opts, (unsigned int)analog_cli_seen);
    }
    return parse_rc;
}

// CLI long options: the pre-scan collects them into the *_cli locals cli_parse_sound_args() starts with.
/* dsd_parse_args() over an argv whose structure dsd_cli_check_argv() found sound. */
static int
cli_parse_sound_args(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_argc, int* out_exit_rc,
                     int* out_config_published) {
    const dsdneoRuntimeConfig* cfg = NULL; /* published, checked, once the pre-scan set its overrides */
    const char* calc_csv_cli = NULL;
    const char* calc_step_cli = NULL;
    const char* calc_ccf_cli = NULL;
    const char* calc_ccl_cli = NULL;
    const char* calc_start_cli = NULL;
    const char* input_vol_cli = NULL;
    const char* input_warn_db_cli = NULL;
    const char* frontend_cli = NULL;
    const char* frame_log_cli = NULL;
    const char* p25_sm_log_cli = NULL;
    const char* rdio_mode_cli = NULL;
    const char* rdio_system_id_cli = NULL;
    const char* rdio_api_url_cli = NULL;
    const char* rdio_api_key_cli = NULL;
    const char* rdio_upload_timeout_cli = NULL;
    const char* rdio_upload_retries_cli = NULL;
    int rdio_api_delete_after_upload_cli = 0;
    cli_recording_args recording_cli = {NULL, 0};
    const char* dmr_baofeng_pc5_cli = NULL;
    const char* dmr_csi_ee72_cli = NULL;
    const char* dmr_vertex_ks_csv_cli = NULL;
    const char* dmr_tg_key_csv_cli = NULL;
    const char* p25_bandplan_cli = NULL;
    const char* src_csv_cli = NULL;
    const char* p25_bandplan_export_cli = NULL;
    const char* dmr_force_algid_cli = NULL;
    int long_force_conflict_cli = 0;
    int no_force_key_cli = 0;
    const char* key_profile_ref_cli = NULL;
    int no_decryption_keys_cli = 0;
    int dmr_tg_key_clear_cli = 0;
    int strict_crc_cli = 0;
    const char* m17_signature_public_key_cli = NULL;
    const char* iq_capture_cli = NULL;
    const char* iq_capture_format_cli = NULL;
    const char* iq_capture_max_mb_cli = NULL;
    const char* symbol_capture_format_cli = NULL;
    const char* iq_replay_cli = NULL;
    const char* iq_replay_rate_cli = NULL;
    const char* iq_info_cli = NULL;
    int iq_loop_cli = 0;
    int lrrp_extra_ports_cli_seen = 0;
    int dmr_udp_comp_ports_cli_seen = 0;
    cli_net_args net_cli = {0, 0UL, NULL, NULL, NULL, NULL, NULL};
    int trunk_scan_cli_seen = 0;
    int chan_csv_cli_seen = 0;
    int p25_bandplan_cli_seen = 0;
    unsigned int receive_cli_seen = 0;
    int analog_cli_seen = 0; /* bit 1 << dsd_analog_demod per width option, CLI_TONE_FILTER_SEEN, CLI_SCAN_*_SEEN */
    int config_one_shot_cli_seen = cli_has_config_one_shot_arg(argc, argv);
    DSD_PARSE_ARGS_PRESCAN_BLOCK();
    DSD_PARSE_ARGS_IQ_PRE_BLOCK();
    if (opts->iq_replay_requested) {
#ifndef USE_RADIO
        LOG_ERROR("--iq-replay requires a build with radio pipeline support\n");
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
#else
        DSD_PARSE_ARGS_IQ_REPLAY_RADIO_BLOCK();
#endif
    }
    DSD_PARSE_ARGS_TRAILING_BLOCK();
    int new_argc = dsd_cli_compact_args(argc, argv);
    cli_reset_getopt();
    unsigned int force_choices = 0U;
    const int long_force = state->M;
    int parse_rc = dsd_parse_short_opts(new_argc, argv, opts, state, out_exit_rc, &chan_csv_cli_seen, &force_choices);
    if (parse_rc == DSD_PARSE_CONTINUE) {
        if (no_decryption_keys_cli) {
            dsd_key_set empty = {0};
            dsd_key_set_install(state, &empty);
        }
        if (dmr_tg_key_clear_cli) {
            keyring_dmr_tg_map_reset(state);
        }
        if (key_profile_ref_cli) {
            DSD_SNPRINTF(state->key_profile_ref, sizeof(state->key_profile_ref), "%s", key_profile_ref_cli);
        }
        cli_finish_force_options(opts, state, force_choices, long_force, dmr_force_algid_cli != NULL, no_force_key_cli,
                                 strict_crc_cli, long_force_conflict_cli);
        parse_rc = cli_validate_trunk_scan_runtime_args(opts, trunk_scan_cli_seen, chan_csv_cli_seen,
                                                        p25_bandplan_cli_seen, config_one_shot_cli_seen, out_exit_rc);
    }
    if (parse_rc == DSD_PARSE_CONTINUE && opts->iq_replay_requested && opts->iq_replay_path[0] != '\0') {
        opts->audio_in_type = AUDIO_IN_RTL;
        if (cli_set_iqreplay_audio_dev(opts, opts->iq_replay_path) != 0) {
            LOG_ERROR("--iq-replay path is too long\n");
            cli_set_exit_rc(out_exit_rc, 1);
            return DSD_PARSE_ERROR;
        }
    }
    parse_rc = cli_finish_parse(opts, state, parse_rc, analog_cli_seen, out_exit_rc);
    if (out_argc) {
        *out_argc = new_argc;
    }
    return parse_rc;
}

int
dsd_parse_args(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_argc, int* out_exit_rc) {
    /* The "C" numeric locale every number here is read and written in, and round-to-nearest, before anything parses
       (issue #1037). */
    const int numeric_rc = dsd_c_numeric_init();
    if (numeric_rc != 0) {
        LOG_ERROR("%s\n", dsd_c_numeric_init_error(numeric_rc));
        cli_set_exit_rc(out_exit_rc, 1);
        return DSD_PARSE_ERROR;
    }
    /* The argv's structure first (issue #1037): nothing is applied, opened or run for a refused one. */
    if (dsd_cli_refuse_malformed_argv(argc, argv, out_exit_rc)) {
        return DSD_PARSE_ERROR;
    }
    /* The environment the parse starts from, published; a parse never runs on a config it could not publish. */
    if (cli_publish_config(out_exit_rc) != 0) {
        return DSD_PARSE_ERROR;
    }
    int config_published = 0;
    const int rc = cli_parse_sound_args(argc, argv, opts, state, out_argc, out_exit_rc, &config_published);
    /* A successful parse publishes the runtime config its options set (issue #1037 D9): a direct caller reads what it
       parsed (--auto-ppm-snr lives there alone), after a one-shot too. A config that cannot be published fails it.
       The calculator published its settings before it printed its map, and nothing that can fail follows a map. */
    if (rc != DSD_PARSE_ERROR && !config_published && cli_publish_config(out_exit_rc) != 0) {
        return DSD_PARSE_ERROR;
    }
    return rc;
}

/*
 * getopt's own diagnostics depend on the C library -- glibc says "invalid option", musl "unrecognized option", the
 * BSDs "illegal option" -- and the Windows getopt prints none, so the option string starts with ':' to silence them
 * and this reports the error the same way everywhere. That ':' also makes getopt return ':' rather than '?' for an
 * option whose argument is missing.
 */
static void
cli_report_short_opt_error(int c, int argc, char** argv) {
    if (c == ':') {
        LOG_ERROR("Option -%c requires an argument\n", optopt);
        return;
    }
    /* A token the long-option pass did not recognize reaches getopt as "--name", which it reads as option '-'.
     * getopt has not finished that element, so it is still argv[optind]. Only its name is said: the text after an '='
     * can be a credential ("--rdio-api-key=...", a form the parser does not take), which is never printed (issue
     * #931). */
    if (optopt == '-' && optind > 0 && optind < argc && argv[optind] != NULL && strncmp(argv[optind], "--", 2) == 0) {
        const char* token = argv[optind];
        const size_t name_len = strcspn(token, "=");
        if (token[name_len] == '=') {
            LOG_ERROR("Unrecognized option '%.*s' (given with a value, not shown)\n", (int)name_len, token);
        } else {
            LOG_ERROR("Unrecognized option '%s'\n", token);
        }
        return;
    }
    if (optopt > ' ' && optopt < 0x7f) {
        LOG_ERROR("Unrecognized option '-%c'\n", optopt);
        return;
    }
    LOG_ERROR("Unrecognized option\n");
}

// Short-option getopt loop migrated to runtime
// clang-format off
#define DSD_PARSE_SHORT_OPTS_SWITCH_BLOCK()                                                                            \
    switch (c) {                                                                                                       \
        case 'h':                                                                                                      \
            dsd_cli_usage();                                                                                           \
            cli_set_exit_rc(out_exit_rc, 0);                                                                           \
            return DSD_PARSE_ONE_SHOT;                                                                                 \
        case 'a':                                                                                                      \
            opts->call_alert = 1;                                                                                      \
            opts->call_alert_events = (uint8_t)DSD_CALL_ALERT_EVENT_ALL;                                               \
            break;                                                                                                     \
        case '~':                                                                                                      \
            state->debug_mode = 1;                                                                                     \
            LOG_INFO("NOTICE: Debug Mode Enabled; \n");                                                                \
            break;                                                                                                     \
        case 'O':                                                                                                      \
            dsd_audio_list_devices();                                                                                  \
            cli_set_exit_rc(out_exit_rc, 0);                                                                           \
            return DSD_PARSE_ONE_SHOT;                                                                                 \
        case 'M':                                                                                                      \
            if (!cli_m17_user_data_ok(optarg, sizeof state->m17dat, out_exit_rc)) {                                    \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_SNPRINTF(state->m17dat, sizeof state->m17dat, "%s", optarg);                                           \
            break;                                                                                                     \
        case 'I':                                                                                                      \
            if (!cli_parse_tg_hold(optarg, state, out_exit_rc)) {                                                      \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            LOG_INFO("NOTICE: TG Hold set to %u \n", state->tg_hold);                                                  \
            break;                                                                                                     \
        case '8':                                                                                                      \
            cli_source_monitor_seen = 1;                                                                               \
            opts->monitor_input_audio = 1;                                                                             \
            LOG_INFO("NOTICE: Raw Source Audio Monitoring Enabled\n");                                               \
            break;                                                                                                     \
        case 'j':                                                                                                      \
            /* Compatibility spelling for the current default/on policy. */                                            \
            opts->p25_lcw_retune = 1;                                                                                  \
            LOG_INFO("NOTICE: P25: LCW explicit retune (0x44) forced ON.\n");                                          \
            break;                                                                                                     \
        case '^':                                                                                                      \
            opts->p25_prefer_candidates = 1;                                                                           \
            LOG_INFO("NOTICE: P25: Prefer CC candidates during hunt: On.\n");                                          \
            break;                                                                                                     \
        case '0':                                                                                                      \
            (void)dsd_key_apply_force(state, 2);                                                                                           \
            *out_force_choices |= 2U;                                                                                 \
            LOG_INFO("NOTICE: Force RC4 Key over Missing PI header/LE Encryption Identifiers (DMR)\n");                \
            break;                                                                                                     \
        case '1':                                                                                                      \
            if (dsd_key_apply_direct(state, DSD_KEY_TYPE_RC4, optarg, DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK) {   \
                LOG_ERROR("-1 expects 1..16 hex digits\n");                                                            \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            break;                                                                                                     \
        case '_': {                                                                                                    \
            unsigned long seed = 0UL;                                                                                  \
            if (!cli_parse_ulong_option("-_", optarg, 10, &seed, out_exit_rc)) {                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (seed > 0x1FFUL) {                                                                                      \
                seed = 0x1FFUL;                                                                                        \
            } else if (seed == 0UL) {                                                                                  \
                seed = 228UL;                                                                                          \
            }                                                                                                          \
            state->nxdn_pn95_seed = (uint16_t)seed;                                                                    \
            LOG_INFO("NOTICE: NXDN PN95 Seed Value set to: %03u\n", (unsigned)state->nxdn_pn95_seed);                  \
            break;                                                                                                     \
        }                                                                                                              \
        case '2':                                                                                                      \
            if (!cli_install_tyt_bp(optarg, opts->show_keys, state, out_exit_rc)) {                                    \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case '!':                                                                                                      \
        case '@':                                                                                                      \
        case '5':                                                                                                      \
        case '9':                                                                                                      \
        case 'A':                                                                                                      \
        case 'S':                                                                                                      \
            if (!cli_load_vendor_key((char)c, optarg, opts->show_keys, state, out_exit_rc)) {                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case '3':                                                                                                      \
            opts->dmr_le = 0;                                                                                          \
            LOG_INFO("NOTICE: DMRA Late Entry Encryption Identifiers Disabled\n");                                     \
            break;                                                                                                     \
        case 'y':                                                                                                      \
            opts->floating_point = 1;                                                                                  \
            LOG_INFO("NOTICE: Digital voice to stdout and UDP as 32-bit float samples\n");                             \
            break;                                                                                                     \
        case 'Y':                                                                                                      \
            if (opts->trunk_scan_enabled) {                                                                            \
                LOG_ERROR("-Y cannot be combined with --trunk-scan\n");                                                \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            opts->scanner_mode = 1;                                                                                    \
            opts->trunk_enable = 0;                                                                                    \
            opts->trunk_cli_seen = 1;                                                                                  \
            break;                                                                                                     \
        case 'k':                                                                                                      \
            if (!cli_path_fits("-k", optarg, sizeof opts->key_in_file, out_exit_rc)) {                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->key_in_file, optarg, 1023);                                                              \
            opts->key_in_file[1023] = '\0';                                                                            \
            if (csvKeyImportDec(opts, state) != 0) {                                                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            state->keyloader = 1;                                                                                      \
            break;                                                                                                     \
        case 'K':                                                                                                      \
            if (!cli_path_fits("-K", optarg, sizeof opts->key_in_file, out_exit_rc)) {                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->key_in_file, optarg, 1023);                                                              \
            opts->key_in_file[1023] = '\0';                                                                            \
            if (csvKeyImportHex(opts, state) != 0) {                                                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            state->keyloader = 1;                                                                                      \
            break;                                                                                                     \
        case 'Q':                                                                                                      \
            if (!cli_path_fits("-Q", optarg, sizeof dsp_filename, out_exit_rc)) {                                      \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_SNPRINTF(wav_file_directory, sizeof wav_file_directory, "%s", "./DSP");                                \
            wav_file_directory[1023] = '\0';                                                                           \
            if (dsd_stat_path(wav_file_directory, &st) == -1) {                                                        \
                LOG_INFO("NOTICE: -Q %s DSP file directory does not exist\n", wav_file_directory);                     \
                LOG_INFO("NOTICE: Creating directory %s to save DSP Structured or M17 Binary Stream files\n",          \
                         wav_file_directory);                                                                          \
                dsd_mkdir(wav_file_directory, 0700);                                                                   \
            }                                                                                                          \
            DSD_STRNCPY(dsp_filename, optarg, 1023);                                                                   \
            DSD_SNPRINTF(opts->dsp_out_file, sizeof opts->dsp_out_file, "%s/%s", wav_file_directory, dsp_filename);    \
            LOG_INFO("NOTICE: Saving DSP Structured or M17 Float Stream Output to %s\n", opts->dsp_out_file);          \
            opts->use_dsp_output = 1;                                                                                  \
            break;                                                                                                     \
        case 'z': {                                                                                                    \
            /* TDMA voice slot preference */                                                                           \
            /* 0 = prefer slot 1, 1 = prefer slot 2, 2 = auto */                                                       \
            long parsed_pref = 0;                                                                                      \
            if (!cli_parse_long_option("-z", optarg, 10, &parsed_pref, out_exit_rc)) {                                 \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const int pref = cli_clamp_long_to_int(parsed_pref, 0, 2);                                                 \
            opts->slot_preference = pref;                                                                              \
            LOG_INFO("NOTICE: Slot preference set: %s\n", (pref == 0 ? "Slot 1" : (pref == 1 ? "Slot 2" : "Auto")));   \
            break;                                                                                                     \
        }                                                                                                              \
        case 'H':                                                                                                      \
            if (dsd_key_apply_direct(state, DSD_KEY_TYPE_HEX, optarg, DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK) {   \
                LOG_ERROR("-H expects 10, 32, or 64 hex digits\n");                                                    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            break;                                                                                                     \
        case 'V': {                                                                                                    \
            /* Enable TDMA voice synthesis for selected slot(s) */                                                     \
            /* 1 = Slot 1, 2 = Slot 2, 3 = Both */                                                                     \
            long parsed_v = 0;                                                                                         \
            if (!cli_parse_long_option("-V", optarg, 10, &parsed_v, out_exit_rc)) {                                    \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const int v = cli_clamp_long_to_int(parsed_v, 0, 3);                                                       \
            opts->slot1_on = (v & 1) ? 1 : 0;                                                                          \
            opts->slot2_on = (v & 2) ? 1 : 0;                                                                          \
            if (v == 0) {                                                                                              \
                LOG_INFO("NOTICE: Voice synthesis disabled for both slots\n");                                         \
            } else if (v == 3) {                                                                                       \
                LOG_INFO("NOTICE: Voice synthesis enabled for Slot 1 and 2\n");                                        \
            } else {                                                                                                   \
                LOG_INFO("NOTICE: Voice synthesis enabled for %s\n", v == 1 ? "Slot 1" : "Slot 2");                    \
            }                                                                                                          \
            break;                                                                                                     \
        }                                                                                                              \
        case 'W':                                                                                                      \
            /* Use imported group list as allow/white list (trunking) */                                               \
            opts->trunk_use_allow_list = 1;                                                                            \
            LOG_INFO("NOTICE: Trunking: Group list allow/white list enabled.\n");                                      \
            break;                                                                                                     \
        case 'e':                                                                                                      \
            /* Enable tune to data calls (DMR TIII, Cap+, NXDN Type-C) */                                              \
            opts->trunk_tune_data_calls = 1;                                                                           \
            LOG_INFO("NOTICE: Trunking: Tune to data calls enabled.\n");                                               \
            break;                                                                                                     \
        case 'E':                                                                                                      \
            /* Disable tune to group calls (DMR TIII, P25, NXDN Type-C/D) */                                           \
            opts->trunk_tune_group_calls = 0;                                                                          \
            LOG_INFO("NOTICE: Trunking: Group call follow disabled.\n");                                               \
            break;                                                                                                     \
        case 'p':                                                                                                      \
            /* Disable tune to private calls (DMR TIII, P25, NXDN Type-C/D) */                                         \
            opts->trunk_tune_private_calls = 0;                                                                        \
            LOG_INFO("NOTICE: Trunking: Private call follow disabled.\n");                                             \
            break;                                                                                                     \
        case 'Z':                                                                                                      \
            /* Log MBE/PDU payloads to stderr */                                                                       \
            opts->payload = 1;                                                                                         \
            LOG_INFO("NOTICE: MBE/PDU payload logging to stderr enabled.\n");                                          \
            break;                                                                                                     \
        case 'N':                                                                                                      \
            /* Compatibility alias for --frontend terminal. */                                                         \
            opts->frontend_kind = DSD_FRONTEND_TERMINAL;                                                               \
            LOG_INFO("NOTICE: Frontend: terminal\n");                                                                  \
            break;                                                                                                     \
        case 'P':                                                                                                      \
            /* Per-call WAV mode only: the engine opens the slot files at start, in the folder the whole command       \
               line names (issue #708). Opened here, they went into the folder set when -P was read. */                \
            if (cli_wav_mode == CLI_WAV_MODE_STATIC) {                                                       \
                LOG_ERROR("-P cannot be used with -w (static WAV output)\n");                                          \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (opts->static_wav_file == 1) {                                                                          \
                /* Override config-derived static WAV settings (file not opened yet). */                               \
                opts->static_wav_file = 0;                                                                             \
                opts->wav_out_file[0] = '\0';                                                                          \
            }                                                                                                          \
            LOG_INFO("NOTICE: Per Call Wav File Enabled.\n");                                                          \
            opts->dmr_stereo_wav = 1;                                                                                  \
            cli_wav_mode = CLI_WAV_MODE_PER_CALL;                                                            \
            break;                                                                                                     \
        case '7':                                                                                                      \
            /* Set custom directory for per-call WAV saving; one that does not fit is refused, never cut short. */     \
            if (strlen(optarg) >= sizeof opts->wav_out_dir) {                                                          \
                LOG_ERROR("-7: the folder path is longer than %d bytes\n", (int)(sizeof opts->wav_out_dir - 1U));      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->wav_out_dir, optarg, 511);                                                               \
            opts->wav_out_dir[511] = '\0';                                                                             \
            LOG_INFO("NOTICE: Per-call WAV directory set to: %s\n", opts->wav_out_dir);                                \
            break;                                                                                                     \
        case 'F':                                                                                                      \
            dsd_opts_set_relaxed_crc(opts, 1);                                                                         \
            LOG_INFO_PREFIX("NOTICE: %s", KYEL);                                                                              \
            LOG_INFO("NOTICE: Relax P25 Phase 2 MAC_SIGNAL CRC Checksum Pass/Fail\n");                                 \
            LOG_INFO("NOTICE: Relax DMR RAS/CRC CSBK/DATA Pass/Fail\n");                                               \
            LOG_INFO("NOTICE: Relax M17 LSF/PKT CRC Pass/Fail\n");                                                     \
            LOG_INFO_PREFIX("NOTICE: %s", KNRM);                                                                              \
            break;                                                                                                     \
        case 'i':                                                                                                      \
            if (!cli_device_spec_fits("-i", optarg, out_exit_rc)                                                       \
                || !cli_value_fits("-i", "value", optarg, sizeof opts->audio_in_dev, out_exit_rc)) {                   \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (strcmp(opts->audio_in_dev, optarg) != 0) {                                                             \
                dsd_opts_clear_staged_file_sample_rate(opts);                                                          \
            }                                                                                                          \
            DSD_STRNCPY(opts->audio_in_dev, optarg, 2047);                                                             \
            opts->audio_in_dev[2047] = '\0';                                                                           \
            dsd_input_spec_normalize_scheme(opts->audio_in_dev);                                                       \
            opts->input_cli_seen = 1;                                                                                  \
            if (cli_read_iq_stream_spec(opts, out_exit_rc) != 0) {                                                     \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (cli_read_if_audio_spec(opts, out_exit_rc) != 0) {                                                      \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case 'T':                                                                                                      \
            /* Enable trunking features. */                                                                            \
            opts->scanner_mode = 0;                                                                                    \
            opts->trunk_enable = 1;                                                                                    \
            opts->trunk_cli_seen = 1;                                                                                  \
            break;                                                                                                     \
        case 'U':                                                                                                      \
            /* Enable rigctl/TCP and set port */                                                                       \
            opts->use_rigctl = 1;                                                                                      \
            if (!cli_parse_rigctl_port(optarg, opts, out_exit_rc)) {                                                   \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case 'B':                                                                                                      \
        {                                                                                                              \
            /* Set rigctl setmod bandwidth (Hz): any int, a negative one meaning 0 (#756) */                           \
            double bw = 0.0;                                                                                           \
            if (!cli_number_value("-B", 0, optarg, &bw, out_exit_rc)) {                                                \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            opts->setmod_bw = bw < 0.0 ? 0 : (int)bw;                                                                  \
            break;                                                                                                     \
        }                                                                                                              \
        case 'o':                                                                                                      \
            if (!cli_device_spec_fits("-o", optarg, out_exit_rc)                                                       \
                || !cli_value_fits("-o", "value", optarg, sizeof opts->audio_out_dev, out_exit_rc)) {                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->audio_out_dev, optarg, 1023);                                                            \
            opts->audio_out_dev[1023] = '\0';                                                                          \
            dsd_output_spec_normalize_scheme(opts->audio_out_dev); /* checked first: dsd_cli_check_values() */         \
            break;                                                                                                     \
        case 'd':                                                                                                      \
            /* A folder that does not fit is refused, never silently cut to another folder (issue #661). */            \
            if (strlen(optarg) >= sizeof opts->mbe_out_dir) {                                                          \
                LOG_ERROR("-d: the folder path is longer than %d bytes\n", (int)(sizeof opts->mbe_out_dir - 1U));      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->mbe_out_dir, optarg, 1023);                                                              \
            opts->mbe_out_dir[1023] = '\0';                                                                            \
            if (dsd_stat_path(opts->mbe_out_dir, &st) == -1) {                                                         \
                LOG_INFO("NOTICE: %s directory does not exist\n", opts->mbe_out_dir);                                  \
                LOG_INFO("NOTICE: Creating directory %s to save mbe+ processed files\n", opts->mbe_out_dir);           \
                dsd_mkdir(opts->mbe_out_dir, 0700);                                                                    \
            }                                                                                                          \
            break;                                                                                                     \
        case '6':                                                                                                      \
            /* Output raw 48k/1 audio WAV file */                                                                      \
            if (!cli_path_fits("-6", optarg, sizeof opts->wav_out_file_raw, out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->wav_out_file_raw, optarg, sizeof opts->wav_out_file_raw - 1);                            \
            opts->wav_out_file_raw[sizeof opts->wav_out_file_raw - 1] = '\0';                                          \
            openWavOutFileRaw(opts, state);                                                                            \
            LOG_INFO("NOTICE: Raw audio WAV output: %s\n", opts->wav_out_file_raw);                                    \
            break;                                                                                                     \
        case 'c':                                                                                                      \
            /* Symbol capture (dibit) output file */                                                                   \
            if (!cli_path_fits("-c", optarg, sizeof opts->symbol_out_file, out_exit_rc)) {                             \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->symbol_out_file, optarg, sizeof opts->symbol_out_file - 1);                              \
            opts->symbol_out_file[sizeof opts->symbol_out_file - 1] = '\0';                                            \
            opts->symbol_out_file_is_auto = 0;                                                                         \
            openSymbolOutFile(opts, state);                                                                            \
            LOG_INFO("NOTICE: Saving symbol capture to %s\n", opts->symbol_out_file);                                  \
            break;                                                                                                     \
        case 'g':                                                                                                      \
            if (!cli_apply_digital_gain(optarg, opts, out_exit_rc)) {                                                  \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case 'n':                                                                                                      \
            if (optarg[0] == 'm' && optarg[1] == '\0') {                                                               \
                cli_dmr_mono_override_seen = 1;                                                                        \
                opts->dmr_mono = 1;                                                                                    \
                LOG_INFO("NOTICE: DMR single-slot mono decoder enabled.\n");                                           \
                break;                                                                                                 \
            }                                                                                                          \
            if (!cli_apply_analog_gain(optarg, opts, out_exit_rc)) {                                                   \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        case 'w':                                                                                                      \
            if (cli_wav_mode == CLI_WAV_MODE_PER_CALL) {                                                     \
                LOG_ERROR("-w cannot be used with -P (per-call WAV saving)\n");                                        \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_path_fits("-w", optarg, sizeof opts->wav_out_file, out_exit_rc)) {                                \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            /* Overrides config-derived per-call WAV settings (files not opened yet). */                               \
            DSD_STRNCPY(opts->wav_out_file, optarg, 1023);                                                             \
            opts->wav_out_file[1023] = '\0';                                                                           \
            opts->dmr_stereo_wav = 0;                                                                                  \
            opts->static_wav_file = 1;                                                                                 \
            cli_wav_mode = CLI_WAV_MODE_STATIC;                                                              \
            openWavOutFileLR(opts, state);                                                                             \
            LOG_INFO("NOTICE: Static WAV output: %s\n", opts->wav_out_file);                                           \
            break;                                                                                                     \
        case 'C': {                                                                                                    \
            /* Import channel map CSV (channum,freq) */                                                                \
            /* One map per session: a second one would merge into the first, its channel numbers and EDACS LCN         \
               slots shadowing the first map's, while only the last path is saved. */                                  \
            if (cli_chan_csv_seen) {                                                                                   \
                LOG_ERROR("-C can be given only once: a session uses one channel map (to scan several files, "         \
                          "give each its own --trunk-scan list)\n");                                                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            cli_chan_csv_seen = 1;                                                                                     \
            if (out_chan_csv_cli_seen) {                                                                               \
                *out_chan_csv_cli_seen = 1;                                                                            \
            }                                                                                                          \
            if (opts->trunk_scan_enabled) {                                                                            \
                LOG_ERROR("-C cannot be combined with --trunk-scan; use per-target chan_csv\n");                       \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (!cli_path_fits("-C", optarg, sizeof opts->chan_in_file, out_exit_rc)) {                                \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->chan_in_file, optarg, 1023);                                                             \
            opts->chan_in_file[1023] = '\0';                                                                           \
            if (csvChanImport(opts, state) != 0) {                                                                     \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            LOG_INFO("NOTICE: Imported channel map from %s\n", opts->chan_in_file);                                    \
            break;                                                                                                     \
        }                                                                                                              \
        case 'G': {                                                                                                    \
            /* Import group list CSV (TG,Mode,Name) */                                                                 \
            if (!cli_path_fits("-G", optarg, sizeof opts->group_in_file, out_exit_rc)) {                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->group_in_file, optarg, 1023);                                                            \
            opts->group_in_file[1023] = '\0';                                                                          \
            if (csvGroupImport(opts, state) != 0) {                                                                    \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            LOG_INFO("NOTICE: Imported group list from %s\n", opts->group_in_file);                                    \
            break;                                                                                                     \
        }                                                                                                              \
        case 'R':                                                                                                      \
            if (dsd_key_apply_direct(state, DSD_KEY_TYPE_SCRAMBLER, optarg, DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK) { \
                LOG_ERROR("-R expects decimal 0..32767\n");                                                            \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            break;                                                                                                     \
        case 'v': {                                                                                                    \
            /* Filtering bitmap: 1 voice band-pass, 2 LPF 960 Hz, 4 HPF 960 Hz, 8 digital HPF; decimal or 0x hex,      \
               0..0xF */                                                                                               \
            uint32_t bm = 0;                                                                                           \
            if (dsd_parse_uint_dec_or_hex_strict(optarg, 0xF, &bm) != 0) {                                             \
                LOG_ERROR("Invalid -v value" CLI_Q " (expected decimal or 0x hex, 0..0xF)\n", CLI_QA(optarg));                   \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            opts->use_pbf = (bm & 0x1) ? 1 : 0;                                                                        \
            opts->use_lpf = (bm & 0x2) ? 1 : 0;                                                                        \
            opts->use_hpf = (bm & 0x4) ? 1 : 0;                                                                        \
            opts->use_hpf_d = (bm & 0x8) ? 1 : 0;                                                                      \
            LOG_INFO("NOTICE: Filters: voice band-pass=%d LPF 960 Hz=%d HPF 960 Hz=%d digital HPF=%d\n",               \
                     opts->use_pbf, opts->use_lpf, opts->use_hpf, opts->use_hpf_d);                                    \
            break;                                                                                                     \
        }                                                                                                              \
        case 'f': {                                                                                                    \
            /* Leaving analog-monitor mode is dsd_apply_decode_mode_preset()'s job for every                           \
               selector that reaches it, so an unrecognized -f selector no longer half-changes                         \
               the mode. The selectors below are handled by the hand-rolled chain further down                         \
               and never reach the preset helper, so they have to say it themselves: left set                          \
               from an earlier -fA, analog_only pins the RTL front end to                                              \
               DSD_DEMOD_OUTPUT_AUDIO_MONITOR and suppresses the digital output stream, so                             \
               `-fA -fp` selects ProVoice and then never decodes it. */                                                \
            const char f_selector = optarg[0];                                                                         \
            if (f_selector == 'p' || f_selector == 'h' || f_selector == 'H' || f_selector == 'e'                       \
                || f_selector == 'E' || f_selector == 'Z' || f_selector == 'B' || f_selector == 'P'                    \
                || f_selector == 'U') {                                                                                \
                opts->analog_only = 0;                                                                                 \
                opts->monitor_input_audio = 0;                                                                         \
                /* ... and the AM detector -fM chose: the M17 encoder shares the analog front end. */                  \
                opts->analog_demod = DSD_ANALOG_DEMOD_FM;                                                              \
                /* ... and TETRA, as every preset but TETRA leaves it: left on, `-fT -fp` runs TETRA beside ProVoice,  \
                   a decoder set no preset describes, and the RTL demodulator is timed for neither. */                 \
                dsd_decode_mode_leave_tetra(opts, state);                                                              \
            }                                                                                                          \
            const char decode_preset = optarg[0] == 'r' ? 's' : optarg[0];                                             \
            dsdneoUserDecodeMode core_mode = DSDCFG_MODE_UNSET;                                                        \
            if (dsd_decode_mode_from_cli_preset(decode_preset, &core_mode) == 0                                        \
                && dsd_apply_decode_mode_preset(core_mode, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0) {         \
                cli_decode_timing_mode = core_mode;                                                                    \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
                switch (optarg[0]) {                                                                                   \
                    case 'a': LOG_INFO("NOTICE: Decoding AUTO: all digital modes with multi-rate SPS hunting\n");      \
                        break;                                                                                         \
                    case 'A': LOG_INFO("NOTICE: Only Monitoring Passive Analog Signal\n"); break;                      \
                    case 'M': LOG_INFO("NOTICE: AM receiver (I/Q radio inputs)\n"); break;                             \
                    case 'd': LOG_INFO("NOTICE: Decoding only DSTAR frames.\n"); break;                                \
                    case 'x': LOG_INFO("NOTICE: Decoding only X2-TDMA frames.\n"); break;                              \
                    case '1': LOG_INFO("NOTICE: Decoding only P25 Phase 1 frames.\n"); break;                          \
                    case '2': LOG_INFO("NOTICE: Decoding only P25 Phase 2 frames.\n"); break;                          \
                    case 's': LOG_INFO("NOTICE: Decoding only DMR frames.\n"); break;                                  \
                    case 'r':                                                                                          \
                        opts->dmr_stereo = 0;                                                                          \
                        state->dmr_stereo = 0;                                                                         \
                        opts->dmr_mono = 1;                                                                            \
                        opts->pulse_digi_rate_out = 8000;                                                              \
                        opts->pulse_digi_out_channels = 2;                                                             \
                        DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "DMR-Mono");                  \
                        LOG_INFO("NOTICE: Decoding DMR with the single-slot mono decoder.\n");                         \
                        break;                                                                                         \
                    case 'i': LOG_INFO("NOTICE: Decoding only NXDN48 frames.\n"); break;                               \
                    case 'n': LOG_INFO("NOTICE: Decoding only NXDN96 frames.\n"); break;                               \
                    case 'y': LOG_INFO("NOTICE: Decoding only YSF frames.\n"); break;                                  \
                    case 'm': LOG_INFO("NOTICE: Decoding only dPMR frames.\n"); break;                                 \
                    case 'z':                                                                                          \
                        LOG_INFO("NOTICE: Decoding only M17 frames (polarity auto-detected from preamble).\n");        \
                        break;                                                                                         \
                    case 'T':                                                                                          \
                        /* As -fe takes 24 kHz: TETRA runs only at a multiple of 18 kHz. A bandwidth field in      \
                           the -i spec, applied when the input opens, still names another. */                          \
                        dsd_opts_set_rtl_dsp_bw(opts, DSD_TETRA_DSP_BW_KHZ, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                        LOG_INFO("NOTICE: Decoding only TETRA frames at a %d kHz DSP bandwidth.\n",                    \
                                 DSD_TETRA_DSP_BW_KHZ);                                                                \
                        break;                                                                                         \
                    default: break;                                                                                    \
                }                                                                                                      \
            } else if (optarg[0] == 'p') {                                                                             \
                opts->frame_dstar = 0;                                                                                 \
                opts->frame_x2tdma = 0;                                                                                \
                opts->frame_p25p1 = 0;                                                                                 \
                opts->frame_p25p2 = 0;                                                                                 \
                opts->frame_nxdn48 = 0;                                                                                \
                opts->frame_nxdn96 = 0;                                                                                \
                opts->frame_dmr = 0;                                                                                   \
                opts->frame_dpmr = 0;                                                                                  \
                opts->frame_provoice = 1;                                                                              \
                opts->frame_ysf = 0;                                                                                   \
                opts->frame_m17 = 0;                                                                                   \
                /* ProVoice alone has no EDACS addressing mode, so it drops an earlier -fh/-fH/-fe/-fE's. */           \
                state->ea_mode = -1;                                                                                   \
                state->esk_mask = 0;                                                                                   \
                state->samplesPerSymbol = 5;                                                                           \
                state->symbolCenter = 2;                                                                               \
                cli_preset_modulation(opts, state, 2);                                                                 \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                opts->dmr_mono = 0;                                                                                    \
                state->dmr_stereo = 0;                                                                                 \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "EDACS/PV");                           \
                LOG_INFO("NOTICE: Setting symbol rate to 9600 / second\n");                                            \
                LOG_INFO("NOTICE: Decoding only ProVoice frames.\n");                                                  \
                LOG_INFO("NOTICE: EDACS Analog Voice Channels are Experimental.\n");                                   \
                dsd_opts_set_rtl_dsp_bw(opts, 24, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                cli_decode_timing_mode = DSDCFG_MODE_EDACS_PV;                                                         \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
            } else if (optarg[0] == 'h') {                                                                             \
                if (optarg[1] != 0) {                                                                                  \
                    /* Each digit is only read once the one before it proved the                                       \
                       string reaches that far. `-fh1` is a two-character selector,                                    \
                       so optarg[3] is a byte past the end of the argv element, and                                    \
                       whatever it happened to be was parsed into edacs_s_bits. */                                     \
                    const char afs_a = optarg[1];                                                                      \
                    const char afs_f = (afs_a != 0) ? optarg[2] : 0;                                                   \
                    const char afs_s = (afs_f != 0) ? optarg[3] : 0;                                                   \
                    const char abits[2] = {afs_a, 0};                                                                     \
                    const char fbits[2] = {afs_f, 0};                                                                     \
                    const char sbits[2] = {afs_s, 0};                                                                     \
                    state->edacs_a_bits = (int)cli_parse_long_or_default(&abits[0], 10, 0);                            \
                    state->edacs_f_bits = (int)cli_parse_long_or_default(&fbits[0], 10, 0);                            \
                    state->edacs_s_bits = (int)cli_parse_long_or_default(&sbits[0], 10, 0);                            \
                }                                                                                                      \
                opts->frame_dstar = 0;                                                                                 \
                opts->frame_x2tdma = 0;                                                                                \
                opts->frame_p25p1 = 0;                                                                                 \
                opts->frame_p25p2 = 0;                                                                                 \
                opts->frame_nxdn48 = 0;                                                                                \
                opts->frame_nxdn96 = 0;                                                                                \
                opts->frame_dmr = 0;                                                                                   \
                opts->frame_dpmr = 0;                                                                                  \
                opts->frame_provoice = 1;                                                                              \
                state->ea_mode = 0;                                                                                    \
                state->esk_mask = 0;                                                                                   \
                opts->frame_ysf = 0;                                                                                   \
                opts->frame_m17 = 0;                                                                                   \
                state->samplesPerSymbol = 5;                                                                           \
                state->symbolCenter = 2;                                                                               \
                cli_preset_modulation(opts, state, 2);                                                                 \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                opts->dmr_mono = 0;                                                                                    \
                state->dmr_stereo = 0;                                                                                 \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "EDACS/PV");                           \
                LOG_INFO("NOTICE: Setting symbol rate to 9600 / second\n");                                            \
                LOG_INFO("NOTICE: Decoding EDACS STD/NET and ProVoice frames.\n");                                     \
                LOG_INFO("NOTICE: EDACS Analog Voice Channels are Experimental.\n");                                   \
                if (optarg[1] != 0) {                                                                                  \
                    if ((state->edacs_a_bits + state->edacs_f_bits + state->edacs_s_bits) != 11) {                     \
                        LOG_INFO("NOTICE: Invalid AFS Configuration: Reverting to Default.\n");                        \
                        state->edacs_a_bits = 4;                                                                       \
                        state->edacs_f_bits = 4;                                                                       \
                        state->edacs_s_bits = 3;                                                                       \
                    }                                                                                                  \
                    LOG_INFO("NOTICE: AFS Setup in %d:%d:%d configuration.\n", state->edacs_a_bits,                    \
                             state->edacs_f_bits, state->edacs_s_bits);                                                \
                }                                                                                                      \
                dsd_opts_set_rtl_dsp_bw(opts, 24, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                cli_decode_timing_mode = DSDCFG_MODE_EDACS_PV;                                                         \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
            } else if (optarg[0] == 'H') {                                                                             \
                if (optarg[1] != 0) {                                                                                  \
                    /* Each digit is only read once the one before it proved the                                       \
                       string reaches that far. `-fH1` is a two-character selector,                                    \
                       so optarg[3] is a byte past the end of the argv element, and                                    \
                       whatever it happened to be was parsed into edacs_s_bits. */                                     \
                    const char afs_a = optarg[1];                                                                      \
                    const char afs_f = (afs_a != 0) ? optarg[2] : 0;                                                   \
                    const char afs_s = (afs_f != 0) ? optarg[3] : 0;                                                   \
                    const char abits[2] = {afs_a, 0};                                                                     \
                    const char fbits[2] = {afs_f, 0};                                                                     \
                    const char sbits[2] = {afs_s, 0};                                                                     \
                    state->edacs_a_bits = (int)cli_parse_long_or_default(&abits[0], 10, 0);                            \
                    state->edacs_f_bits = (int)cli_parse_long_or_default(&fbits[0], 10, 0);                            \
                    state->edacs_s_bits = (int)cli_parse_long_or_default(&sbits[0], 10, 0);                            \
                }                                                                                                      \
                opts->frame_dstar = 0;                                                                                 \
                opts->frame_x2tdma = 0;                                                                                \
                opts->frame_p25p1 = 0;                                                                                 \
                opts->frame_p25p2 = 0;                                                                                 \
                opts->frame_nxdn48 = 0;                                                                                \
                opts->frame_nxdn96 = 0;                                                                                \
                opts->frame_dmr = 0;                                                                                   \
                opts->frame_dpmr = 0;                                                                                  \
                opts->frame_provoice = 1;                                                                              \
                state->ea_mode = 0;                                                                                    \
                state->esk_mask = 0xA0;                                                                                \
                opts->frame_ysf = 0;                                                                                   \
                opts->frame_m17 = 0;                                                                                   \
                state->samplesPerSymbol = 5;                                                                           \
                state->symbolCenter = 2;                                                                               \
                cli_preset_modulation(opts, state, 2);                                                                 \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                opts->dmr_mono = 0;                                                                                    \
                state->dmr_stereo = 0;                                                                                 \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "EDACS/PV");                           \
                LOG_INFO("NOTICE: Setting symbol rate to 9600 / second\n");                                            \
                LOG_INFO("NOTICE: Decoding EDACS STD/NET w/ ESK and ProVoice frames.\n");                              \
                LOG_INFO("NOTICE: EDACS Analog Voice Channels are Experimental.\n");                                   \
                if (optarg[1] != 0) {                                                                                  \
                    if ((state->edacs_a_bits + state->edacs_f_bits + state->edacs_s_bits) != 11) {                     \
                        LOG_INFO("NOTICE: Invalid AFS Configuration: Reverting to Default.\n");                        \
                        state->edacs_a_bits = 4;                                                                       \
                        state->edacs_f_bits = 4;                                                                       \
                        state->edacs_s_bits = 3;                                                                       \
                    }                                                                                                  \
                    LOG_INFO("NOTICE: AFS Setup in %d:%d:%d configuration.\n", state->edacs_a_bits,                    \
                             state->edacs_f_bits, state->edacs_s_bits);                                                \
                }                                                                                                      \
                dsd_opts_set_rtl_dsp_bw(opts, 24, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                cli_decode_timing_mode = DSDCFG_MODE_EDACS_PV;                                                         \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
            } else if (optarg[0] == 'e') {                                                                             \
                opts->frame_dstar = 0;                                                                                 \
                opts->frame_x2tdma = 0;                                                                                \
                opts->frame_p25p1 = 0;                                                                                 \
                opts->frame_p25p2 = 0;                                                                                 \
                opts->frame_nxdn48 = 0;                                                                                \
                opts->frame_nxdn96 = 0;                                                                                \
                opts->frame_dmr = 0;                                                                                   \
                opts->frame_dpmr = 0;                                                                                  \
                opts->frame_provoice = 1;                                                                              \
                state->ea_mode = 1;                                                                                    \
                state->esk_mask = 0;                                                                                   \
                opts->frame_ysf = 0;                                                                                   \
                opts->frame_m17 = 0;                                                                                   \
                state->samplesPerSymbol = 5;                                                                           \
                state->symbolCenter = 2;                                                                               \
                cli_preset_modulation(opts, state, 2);                                                                 \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                opts->dmr_mono = 0;                                                                                    \
                state->dmr_stereo = 0;                                                                                 \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "EDACS/PV");                           \
                LOG_INFO("NOTICE: Setting symbol rate to 9600 / second\n");                                            \
                LOG_INFO("NOTICE: Decoding EDACS EA/ProVoice frames.\n");                                              \
                LOG_INFO("NOTICE: EDACS Analog Voice Channels are Experimental.\n");                                   \
                dsd_opts_set_rtl_dsp_bw(opts, 24, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                cli_decode_timing_mode = DSDCFG_MODE_EDACS_PV;                                                         \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
            } else if (optarg[0] == 'E') {                                                                             \
                opts->frame_dstar = 0;                                                                                 \
                opts->frame_x2tdma = 0;                                                                                \
                opts->frame_p25p1 = 0;                                                                                 \
                opts->frame_p25p2 = 0;                                                                                 \
                opts->frame_nxdn48 = 0;                                                                                \
                opts->frame_nxdn96 = 0;                                                                                \
                opts->frame_dmr = 0;                                                                                   \
                opts->frame_dpmr = 0;                                                                                  \
                opts->frame_provoice = 1;                                                                              \
                state->ea_mode = 1;                                                                                    \
                state->esk_mask = 0xA0;                                                                                \
                opts->frame_ysf = 0;                                                                                   \
                opts->frame_m17 = 0;                                                                                   \
                state->samplesPerSymbol = 5;                                                                           \
                state->symbolCenter = 2;                                                                               \
                cli_preset_modulation(opts, state, 2);                                                                 \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                opts->dmr_mono = 0;                                                                                    \
                state->dmr_stereo = 0;                                                                                 \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "EDACS/PV");                           \
                LOG_INFO("NOTICE: Setting symbol rate to 9600 / second\n");                                            \
                LOG_INFO("NOTICE: Decoding EDACS EA/ProVoice w/ ESK frames.\n");                                       \
                LOG_INFO("NOTICE: EDACS Analog Voice Channels are Experimental.\n");                                   \
                dsd_opts_set_rtl_dsp_bw(opts, 24, DSD_RTL_DSP_BW_SOURCE_PRESET); \
                cli_decode_timing_mode = DSDCFG_MODE_EDACS_PV;                                                         \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_PRESET;                                                   \
            } else if (optarg[0] == 'Z') {                                                                             \
                opts->m17encoder = 1;                                                                                  \
                /* The digital stream plays the decoded 8 kHz voice monitor; -8's baseband goes to the raw stream. */  \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                opts->use_lpf = 0;                                                                                     \
                opts->use_hpf = 0;                                                                                     \
                opts->use_pbf = 0;                                                                                     \
                opts->dmr_stereo = 0;                                                                                  \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "M17 Encoder");                        \
                cli_decode_timing_seen = 0;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_NONE;                                                     \
            } else if (optarg[0] == 'B') {                                                                             \
                opts->m17encoderbrt = 1;                                                                               \
                opts->pulse_digi_rate_out = 48000;                                                                     \
                opts->pulse_digi_out_channels = 1;                                                                     \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "M17 BERT");                           \
                cli_decode_timing_seen = 0;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_NONE;                                                     \
            } else if (optarg[0] == 'P') {                                                                             \
                opts->m17encoderpkt = 1;                                                                               \
                opts->pulse_digi_rate_out = 48000;                                                                     \
                opts->pulse_digi_out_channels = 1;                                                                     \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "M17 Packet");                         \
                cli_decode_timing_seen = 0;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_NONE;                                                     \
            } else if (optarg[0] == 'U') {                                                                             \
                opts->m17decoderip = 1;                                                                                \
                opts->pulse_digi_rate_out = 8000;                                                                      \
                opts->pulse_digi_out_channels = 1;                                                                     \
                DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "M17 IP Frame");                       \
                LOG_INFO("NOTICE: Decoding M17 UDP/IP Frames.\n");                                                     \
                cli_decode_timing_seen = 0;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_NONE;                                                     \
            } else {                                                                                                   \
                /* Refused, not ignored (issue #794): `-f3` used to leave the session in Auto silently. */             \
                if (dsd_cli_value_is_printable(optarg)) {                                                              \
                    LOG_ERROR("-f%s is not a decode mode; see dsd-neo -h for the -f letters\n", optarg);              \
                } else {                                                                                               \
                    LOG_ERROR("-f: that is not a decode mode; see dsd-neo -h for the -f letters\n");                   \
                }                                                                                                      \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        }                                                                                                              \
        case 'm':                                                                                                      \
            if (!cli_letter_choice_ok("-m", optarg, "acgq234", "a, c, g, q, 2, 3 or 4", out_exit_rc)) {                \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            opts->mod_p25p2_c4fm = 0;                                                                                  \
            opts->mod_p25p2_profile_lock = 0;                                                                          \
            if (optarg[0] == 'a') {                                                                                    \
                opts->mod_c4fm = 1;                                                                                    \
                opts->mod_qpsk = 1;                                                                                    \
                opts->mod_gfsk = 1;                                                                                    \
                state->rf_mod = 0;                                                                                     \
                opts->mod_cli_lock = 0;                                                                                \
                LOG_INFO("NOTICE: Don't use the -ma switch.\n");                                                       \
            } else if (optarg[0] == 'c') {                                                                             \
                opts->mod_c4fm = 1;                                                                                    \
                opts->mod_qpsk = 0;                                                                                    \
                opts->mod_gfsk = 0;                                                                                    \
                state->rf_mod = 0;                                                                                     \
                opts->mod_cli_lock = 1;                                                                                \
                LOG_INFO("NOTICE: Enabling only C4FM modulation optimizations.\n");                                    \
            } else if (optarg[0] == 'g') {                                                                             \
                opts->mod_c4fm = 0;                                                                                    \
                opts->mod_qpsk = 0;                                                                                    \
                opts->mod_gfsk = 1;                                                                                    \
                state->rf_mod = 2;                                                                                     \
                opts->mod_cli_lock = 1;                                                                                \
                LOG_INFO("NOTICE: Enabling only GFSK modulation optimizations.\n");                                    \
            } else if (optarg[0] == 'q') {                                                                             \
                opts->mod_c4fm = 0;                                                                                    \
                opts->mod_qpsk = 1;                                                                                    \
                opts->mod_gfsk = 0;                                                                                    \
                state->rf_mod = 1;                                                                                     \
                opts->mod_cli_lock = 1;                                                                                \
                LOG_INFO("NOTICE: Enabling only QPSK modulation optimizations.\n");                                    \
            } else if (optarg[0] == '2') {                                                                             \
                opts->mod_c4fm = 0;                                                                                    \
                opts->mod_qpsk = 1;                                                                                    \
                opts->mod_gfsk = 0;                                                                                    \
                state->rf_mod = 1;                                                                                     \
                state->samplesPerSymbol = 8;                                                                           \
                state->symbolCenter = 3;                                                                               \
                state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;                                               \
                opts->mod_p25p2_profile_lock = 1;                                                                      \
                opts->mod_cli_lock = 1;                                                                                \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_MANUAL;                                                   \
                cli_manual_timing_sps = 8;                                                                             \
                cli_manual_timing_center = 3;                                                                          \
                LOG_INFO("NOTICE: Enabling 6000 sps P25p2 QPSK.\n");                                                   \
            } else if (optarg[0] == '3') {                                                                             \
                opts->mod_c4fm = 1;                                                                                    \
                opts->mod_qpsk = 0;                                                                                    \
                opts->mod_gfsk = 0;                                                                                    \
                state->rf_mod = 0;                                                                                     \
                state->samplesPerSymbol = 10;                                                                          \
                state->symbolCenter = 4;                                                                               \
                state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;                                               \
                opts->mod_p25p2_c4fm = 1;                                                                              \
                opts->mod_cli_lock = 1;                                                                                \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_MANUAL;                                                   \
                cli_manual_timing_sps = 10;                                                                            \
                cli_manual_timing_center = 4;                                                                          \
                LOG_INFO("NOTICE: C4FM demodulator with P25p2 sync, 10 samples per symbol at 48 kHz.\n"); \
            } else if (optarg[0] == '4') {                                                                             \
                opts->mod_c4fm = 1;                                                                                    \
                opts->mod_qpsk = 1;                                                                                    \
                opts->mod_gfsk = 1;                                                                                    \
                state->rf_mod = 0;                                                                                     \
                state->samplesPerSymbol = 8;                                                                           \
                state->symbolCenter = 3;                                                                               \
                state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;                                               \
                opts->mod_cli_lock = 0;                                                                                \
                cli_decode_timing_seen = 1;                                                                            \
                cli_decode_timing_source = CLI_TIMING_SOURCE_MANUAL;                                                   \
                cli_manual_timing_sps = 8;                                                                             \
                cli_manual_timing_center = 3;                                                                          \
                LOG_INFO("NOTICE: Enabling 6000 sps P25p2 all optimizations.\n");                                      \
            }                                                                                                          \
            break;                                                                                                     \
        case 's': {                                                                                                    \
            /* Sample rate for WAV/RAW input files */                                                                  \
            double parsed_sr = 0.0;                                                                                    \
            if (!cli_number_value("-s", 0, optarg, &parsed_sr, out_exit_rc)) {                                         \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            const int sr = (int)parsed_sr;                                                                             \
            opts->input_rate_cli_seen = 1; /* bootstrap keeps this rate over a config's file rate (issue #931) */      \
            int old_effective_rate = dsd_opts_effective_input_rate(opts);                                              \
            dsd_opts_clear_staged_file_sample_rate(opts);                                                              \
            dsd_opts_apply_input_sample_rate(opts, sr);                                                                \
            dsd_state_rescale_symbol_timing(state, old_effective_rate, dsd_opts_effective_input_rate(opts));           \
            LOG_INFO("NOTICE: WAV input sample rate: %d Hz (interp=%d)\n", opts->wav_sample_rate,                      \
                     opts->wav_interpolator);                                                                          \
            break;                                                                                                     \
        }                                                                                                              \
        case 'J':                                                                                                      \
            /* Event log output */                                                                                     \
            if (!cli_path_fits("-J", optarg, sizeof opts->event_out_file, out_exit_rc)) {                              \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->event_out_file, optarg, 1023);                                                           \
            opts->event_out_file[1023] = '\0';                                                                         \
            LOG_INFO("NOTICE: Event log file: %s\n", opts->event_out_file);                                            \
            break;                                                                                                     \
        case 'L':                                                                                                      \
            /* LRRP output */                                                                                          \
            if (!cli_path_fits("-L", optarg, sizeof opts->lrrp_out_file, out_exit_rc)) {                               \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            DSD_STRNCPY(opts->lrrp_out_file, optarg, 1023);                                                            \
            opts->lrrp_out_file[1023] = '\0';                                                                          \
            opts->lrrp_file_output = 1;                                                                                \
            LOG_INFO("NOTICE: LRRP output file: %s\n", opts->lrrp_out_file);                                           \
            break;                                                                                                     \
        case 'x':                                                                                                      \
            if (!cli_letter_choice_ok("-x", optarg, "xrdz", "x, r, d or z", out_exit_rc)) {                            \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (optarg[0] == 'x') {                                                                                    \
                opts->inverted_x2tdma = 0;                                                                             \
                LOG_INFO("NOTICE: Expecting non-inverted X2-TDMA signals.\n");                                         \
            } else if (optarg[0] == 'r') {                                                                             \
                opts->inverted_dmr = 1;                                                                                \
                LOG_INFO("NOTICE: Expecting inverted DMR signals.\n");                                                 \
            } else if (optarg[0] == 'd') {                                                                             \
                opts->inverted_dpmr = 1;                                                                               \
                LOG_INFO("NOTICE: Expecting inverted ICOM dPMR signals.\n");                                           \
            } else if (optarg[0] == 'z') {                                                                             \
                opts->inverted_m17 = 1;                                                                                \
                LOG_INFO("NOTICE: Expecting inverted M17 signals.\n");                                                 \
            }                                                                                                          \
            break;                                                                                                     \
        case 'r':                                                                                                      \
            opts->playfiles = 1;                                                                                       \
            opts->errorbars = 0;                                                                                       \
            opts->datascope = 0;                                                                                       \
            opts->pulse_digi_rate_out = 48000;                                                                         \
            opts->pulse_digi_out_channels = 1;                                                                         \
            opts->dmr_stereo = 0;                                                                                      \
            state->dmr_stereo = 0;                                                                                     \
            DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "MBE Playback");                           \
            break;                                                                                                     \
        case 'l': opts->use_cosine_filter = 0; break;                                                                  \
        case 't':                                                                                                      \
        {                                                                                                              \
            /* Trunking/scan hangtime seconds (0 = immediate release); one that rounds to 0 as a float is 0 */         \
            double hangtime = 0.0;                                                                                     \
            if (!cli_number_value("-t", 0, optarg, &hangtime, out_exit_rc)) {                                          \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            opts->trunk_hangtime = (float)hangtime;                                                                    \
            break;                                                                                                     \
        }                                                                                                              \
        case 'q':                                                                                                      \
            /* Reverse mute: mute clear and unmute encrypted */                                                        \
            opts->reverse_mute = 1;                                                                                    \
            LOG_INFO("NOTICE: Reverse mute enabled (mute clear, unmute encrypted).\n");                                \
            break;                                                                                                     \
        case 'X': {                                                                                                    \
            /* Manually set P25p2 WACN/SYSID/NAC via hex string, e.g., BEE00ABC123 */                                  \
            const char* s = optarg;                                                                                    \
            size_t len = strlen(s);                                                                                    \
            /* Eleven hex digits and nothing else: a sign or a space is no WACN/SYSID/NAC digit, and an argument such  \
               as an attached key is never split into fields that are printed (issue #1037). */                       \
            if (len == 11 && strspn(s, "0123456789abcdefABCDEF") == 11U) {                                             \
                char wb[6] = {0}, sb[4] = {0}, nb[4] = {0};                                                            \
                DSD_MEMCPY(wb, s, 5);                                                                                  \
                DSD_MEMCPY(sb, s + 5, 3);                                                                              \
                DSD_MEMCPY(nb, s + 8, 3);                                                                              \
                unsigned long w = 0;                                                                                   \
                unsigned long sy = 0;                                                                                  \
                unsigned long na = 0;                                                                                  \
                if (!cli_parse_ulong_option("-X WACN", wb, 16, &w, out_exit_rc)                                        \
                    || !cli_parse_ulong_option("-X SYSID", sb, 16, &sy, out_exit_rc)                                   \
                    || !cli_parse_ulong_option("-X NAC", nb, 16, &na, out_exit_rc)) {                                  \
                    return DSD_PARSE_ERROR;                                                                            \
                }                                                                                                      \
                cli_p2_identity_seen = 1;                                                                             \
                state->p2_wacn = w & 0xFFFFF;                                                                          \
                state->p2_sysid = sy & 0xFFF;                                                                          \
                state->p2_cc = na & 0xFFF;                                                                             \
                /* Hand-set as the menu sets it (svc_set_p2_params()): no network status overwrites it, and it proves  \
                   nothing until a burst decodes with it. */                                                           \
                dsd_state_forget_p2_proof(state);                                                                      \
                state->p2_hardset = (state->p2_wacn != 0 && state->p2_sysid != 0 && state->p2_cc != 0) ? 1 : 0;       \
                LOG_INFO("NOTICE: P25p2 manual WACN/SYSID/NAC set: %05llX/%03llX/%03llX\n", state->p2_wacn,            \
                         state->p2_sysid, state->p2_cc);                                                               \
            } else {                                                                                                   \
                LOG_ERROR("-X expects exactly 11 hex chars (WACN[5]+SYSID[3]+NAC[3]), e.g., BEE00ABC123\n");           \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            break;                                                                                                     \
        }                                                                                                              \
        case 'b':                                                                                                      \
            if (dsd_key_apply_direct(state, DSD_KEY_TYPE_BASIC, optarg, DSD_KEY_APPLY_OVERLAY) != DSD_KEY_DIRECT_OK) { \
                LOG_ERROR("-b expects decimal 0..255\n");                                                              \
                cli_set_exit_rc(out_exit_rc, 1);                                                                       \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            dsd_key_apply_mute_policy(opts, state);                                                                    \
            break;                                                                                                     \
        case 'D': {                                                                                                    \
            /* DMR Tier III DMRLA: the top n SITE bits are the location area (TS 102 361-4 6.3.2.2.3); 0, no split */  \
            long n = 0;                                                                                                \
            if (!cli_parse_long_option("-D", optarg, 10, &n, out_exit_rc)) {                                           \
                return DSD_PARSE_ERROR;                                                                                \
            }                                                                                                          \
            if (n < 0) {                                                                                               \
                n = 0;                                                                                                 \
            }                                                                                                          \
            if (n > 10) {                                                                                              \
                n = 10;                                                                                                \
            }                                                                                                          \
            opts->dmr_dmrla_is_set = 1;                                                                                \
            opts->dmr_dmrla_n = (uint8_t)n;                                                                            \
            LOG_INFO("NOTICE: DMR Tier III location area (DMRLA) set to the top %ld site bits (0: no split)\n", n);    \
            break;                                                                                                     \
        }                                                                                                              \
        case '4':                                                                                                      \
            /* Force Privacy Key over Encryption Identifiers */                                                        \
            (void)dsd_key_apply_force(state, 1);                                                                                              \
            *out_force_choices |= 1U;                                                                                 \
            LOG_INFO("NOTICE: Force Privacy Key priority enabled\n");                                                  \
            break;                                                                                                     \
        default:                                                                                                       \
            cli_report_short_opt_error(c, argc, argv);                                                                 \
            dsd_cli_usage();                                                                                           \
            cli_set_exit_rc(out_exit_rc, 1);                                                                           \
            return DSD_PARSE_ERROR;                                                                                    \
    }
// clang-format on

/* Options that parsed fine but cannot act, given everything else on the command line.
 * Checked once getopt has finished so the warnings do not depend on flag order. */
static void
dsd_warn_ineffective_short_opts(const dsd_opts* opts, const dsd_state* state) {
    // --dmr-tg-key-csv is imported in the long-option pass, before -k/-K arm the keyring here, so the
    // ordering has to be resolved once both have run. The map only picks which key id to use, so
    // without a keyring it is a silent no-op.
    if (state->dmr_tg_key_map_count > 0 && state->keyloader != 1 && !dsd_state_trunk_lcn_keys_present(state)) {
        LOG_WARN("WARNING: --dmr-tg-key-csv has no effect without an imported key CSV (-K/-k).\n");
    }
    // Row keys ride the -Y scanner: a plain -C trunking map stores them but never applies them. Checked here
    // rather than at the `-C` flag so a later `-Y` on the same command line counts.
    if (opts->chan_in_file[0] != '\0') {
        dsd_scan_row_keys_warn_if_unused(state, opts->scanner_mode);
    }
}

static void
cli_seed_manual_p25_identity(dsd_state* state, int seen) {
    // No OTA tables exist during parsing. Seed only the final -X identity after all options succeed.
    if (seen && (state->p2_wacn != 0ULL || state->p2_sysid != 0ULL)) {
        (void)dsd_state_p25_bandplan_seed(state);
    }
}

static int
dsd_parse_short_opts(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_exit_rc,
                     int* out_chan_csv_cli_seen, unsigned int* out_force_choices) {

    int c;
    dsd_stat_t st = {0};
    char wav_file_directory[1024] = {0};
    char dsp_filename[1024] = {0};

    enum {
        CLI_TIMING_SOURCE_NONE = 0,
        CLI_TIMING_SOURCE_PRESET = 1,
        CLI_TIMING_SOURCE_MANUAL = 2,
    };

    int cli_decode_timing_seen = 0;
    int cli_decode_timing_source = CLI_TIMING_SOURCE_NONE;
    dsdneoUserDecodeMode cli_decode_timing_mode = DSDCFG_MODE_AUTO;
    int cli_manual_timing_sps = 0;
    int cli_manual_timing_center = 0;
    int cli_dmr_mono_override_seen = 0;
    int cli_source_monitor_seen = 0;
    int cli_p2_identity_seen = 0;
    int cli_chan_csv_seen = 0;
    enum cli_wav_mode cli_wav_mode = CLI_WAV_MODE_NONE;
    while ((c = getopt(argc, argv, dsd_cli_short_options())) != -1) {
        DSD_PARSE_SHORT_OPTS_SWITCH_BLOCK();
    }
    if (cli_dmr_mono_override_seen) {
        opts->dmr_mono = 1;
    }
    /* Leaving an analog preset clears its implicit monitor. An explicit -8 is the user's separate choice and must
       survive later selectors too, notably -fZ where it selects 48 kHz baseband instead of decoded voice. */
    if (cli_source_monitor_seen) {
        opts->monitor_input_audio = 1;
    }
    if (cli_decode_timing_seen && dsd_opts_source_uses_effective_input_rate(opts)) {
        int timing_rate_hz = dsd_opts_effective_input_rate(opts);
        if (cli_decode_timing_source == CLI_TIMING_SOURCE_PRESET && timing_rate_hz != 48000) {
            (void)dsd_apply_decode_mode_symbol_timing(cli_decode_timing_mode, timing_rate_hz, state);
        } else if (cli_decode_timing_source == CLI_TIMING_SOURCE_MANUAL && cli_manual_timing_sps > 0) {
            state->samplesPerSymbol = cli_manual_timing_sps;
            state->symbolCenter = cli_manual_timing_center;
            state->jitter = -1;
            if (timing_rate_hz != 48000) {
                dsd_state_rescale_symbol_timing(state, 48000, timing_rate_hz);
            }
        }
    }
    if (cli_check_preset_input(opts, state, cli_decode_timing_seen ? cli_decode_timing_mode : DSDCFG_MODE_UNSET,
                               out_exit_rc)
        != 0) {
        return DSD_PARSE_ERROR;
    }
    cli_seed_manual_p25_identity(state, cli_p2_identity_seen);
    dsd_warn_ineffective_short_opts(opts, state);
    // Set after getopt completes so -r file ordering is independent of later options.
    if (opts->playfiles == 1) {
        state->optind = optind;
    }
    return DSD_PARSE_CONTINUE;
}
