// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * INI loading and profile overlay support for user configuration.
 */

#include <algorithm>
#include <climits>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <errno.h>
#include <iterator>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include "config_user_internal.h"
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/runtime/call_alert.h"
#if DSD_PLATFORM_WIN_NATIVE
#include <ctype.h> /* tolower(): Windows path identity keeps the C runtime's folding */
#endif

static int
seek_config_stream_to_start(FILE* stream) {
    if (!stream) {
        return -1;
    }
    return fseek(stream, 0L, SEEK_SET);
}

/**
 * @brief Copy a path value with shell-like expansion (~, $VAR, ${VAR}).
 *
 * A path whose expansion does not fit @p dst (or that cannot be expanded) is refused, never cut short to a file the
 * config did not name: @p dst keeps what it had, and the key is warned about. user_config_path_capacity() gives
 * --validate-config the same limit.
 *
 * @return 0 when copied (an empty value clears @p dst); -1 when refused.
 */
static int
copy_path_expanded(const char* key_lc, char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return -1;
    }
    if (!src || !*src) {
        dst[0] = '\0';
        return 0;
    }

    char expanded[USER_CONFIG_PATH_EXPAND_SIZE];
    if (dsd_config_expand_path(src, expanded, sizeof(expanded)) != 0 || strlen(expanded) >= dst_size) {
        LOG_WARN("Config: invalid %s; the path cannot be expanded or is too long, keeping previous/default value\n",
                 key_lc);
        return -1;
    }
    DSD_SNPRINTF(dst, dst_size, "%s", expanded);
    return 0;
}

/* How many bytes the loader keeps of each PATH key's value (copy_path_expanded()), NUL included, for
   --validate-config to refuse what the loader refuses; 0 for a key that is not one. */
size_t
user_config_path_capacity(const char* section, const char* key) {
    struct path_key {
        const char* section;
        const char* key;
        size_t capacity;
    };

    static const path_key k_paths[] = {
        {"input", "file_path", sizeof(dsdneoUserConfig::file_path)},
        {"trunking", "chan_csv", sizeof(dsdneoUserConfig::trunk_chan_csv)},
        {"trunking", "group_csv", sizeof(dsdneoUserConfig::trunk_group_csv)},
        {"trunking", "src_csv", sizeof(dsdneoUserConfig::trunk_src_csv)},
        {"trunking", "p25_bandplan_csv", sizeof(dsdneoUserConfig::trunk_p25_bandplan_csv)},
        {"trunk_scan", "targets_csv", sizeof(dsd_trunk_scan_list_spec::path)},
        {"logging", "event_log", sizeof(dsdneoUserConfig::event_log)},
        {"logging", "event_log_file", sizeof(dsdneoUserConfig::event_log)},
        {"logging", "frame_log", sizeof(dsdneoUserConfig::frame_log)},
        {"logging", "p25_sm_log", sizeof(dsdneoUserConfig::p25_sm_log)},
        {"recording", "per_call_wav_dir", sizeof(dsdneoUserConfig::per_call_wav_dir)},
        {"recording", "static_wav", sizeof(dsdneoUserConfig::static_wav_path)},
        {"recording", "raw_wav", sizeof(dsdneoUserConfig::raw_wav_path)},
    };
    if (section == nullptr || key == nullptr) {
        return 0U;
    }
    /* targets_csv_2 .. targets_csv_8 share list 1's buffer size. */
    const size_t key_len = strncmp(key, "targets_csv_", 12) == 0 ? 11U : strlen(key);
    const path_key* found =
        std::find_if(std::begin(k_paths), std::end(k_paths), [section, key, key_len](const path_key& path) {
            return strcmp(section, path.section) == 0 && strlen(path.key) == key_len
                   && strncmp(key, path.key, key_len) == 0;
        });
    if (found == std::end(k_paths)) {
        return 0U;
    }
    /* The expansion buffer is 1024 bytes: no path is kept longer than that. */
    return found->capacity < 1024U ? found->capacity : 1024U;
}

namespace {

enum user_cfg_parse_mode_t : unsigned char { USER_CFG_PARSE_MODE_BASE = 0, USER_CFG_PARSE_MODE_PROFILE = 1 };

} // namespace

static void
copy_text_value(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    DSD_SNPRINTF(dst, dst_size, "%s", src ? src : "");
    dst[dst_size - 1] = '\0';
}

/* @p src whole into @p dst, or nothing, logged, when it is longer than @p dst holds: the numbers in it are read whole,
   and a value cut to fit would read as another (a Soapy gain "IFGR:.5000...oops" cut to ".5"; issue #1037). The key
   keeps its previous or default value. */
static void
copy_whole_text_value(const char* field, char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (src && strlen(src) >= dst_size) {
        LOG_WARN("Config: %s is longer than %zu bytes; keeping previous/default value\n", field, dst_size - 1U);
        return;
    }
    copy_text_value(dst, dst_size, src);
}

static int
apply_integer_setting(const char* value, int base_default, user_cfg_parse_mode_t mode, int* setting) {
    int parsed = 0;
    if (user_config_parse_int_value(value, &parsed) == 0) {
        *setting = parsed;
        return 1;
    }
    if (mode == USER_CFG_PARSE_MODE_BASE) {
        *setting = base_default;
        return 1;
    }
    return 0;
}

int
user_config_parse_section_header(const char* line, char* out, size_t out_size, int fold) {
    if (line == nullptr || line[0] != '[') {
        return 0;
    }
    const char* end = strchr(line, ']');
    if (end == nullptr) {
        return -1;
    }
    const char* first = line + 1;
    while (first < end && dsd_ascii_isspace((unsigned char)*first)) {
        first++;
    }
    const char* last = end;
    while (last > first && dsd_ascii_isspace((unsigned char)last[-1])) {
        last--;
    }
    const size_t len = (size_t)(last - first);
    size_t limit = USER_CONFIG_SECTION_BYTES;
    if (out != nullptr && out_size < limit) {
        limit = out_size;
    }
    if (len >= limit) {
        if (out != nullptr && out_size > 0U) {
            out[0] = '\0'; /* the section before it ends here */
        }
        return -2;
    }
    if (out != nullptr) {
        DSD_MEMCPY(out, first, len);
        out[len] = '\0';
        if (fold) {
            user_config_lowercase_ascii(out);
        }
    }
    return 1;
}

/* @p line's section into @p out_section, lowercased; a name too long (-2) leaves @p out_section empty. */
static int
parse_section_header_line(const char* line, char* out_section, size_t out_section_size) {
    if (!line || !out_section || out_section_size == 0) {
        return 0;
    }
    return user_config_parse_section_header(line, out_section, out_section_size, 1);
}

static thread_local int t_section_warnings = 1;

/* The open errors a root config's failed open is said by, in fixed words (issue #1043). The opener refuses a directory
   or another file that is not regular with EINVAL, so that one names the rule, not a guess at the cause; it follows no
   symbolic link at the end of a path (O_NOFOLLOW), so one link alone is ELOOP too (EMLINK on FreeBSD and DragonFly). */
static const struct {
    int err;
    const char* text;
} k_open_error_reasons[] = {
    {ENOENT, "it does not exist"},
    {ENOTDIR, "a part of its path is not a folder"},
#if defined(_WIN32)
    /* the opener's catch-all there */
    {EACCES, "access denied, or a name Windows cannot open"},
    {EPERM, "access denied, or a name Windows cannot open"},
#else
    {EACCES, "permission denied"},          {EPERM, "permission denied"},
#endif
    {EINVAL, "it is not a regular file"},
#ifdef ELOOP
    {ELOOP, "it is a symbolic link, which is not followed, or its path loops; give the file's own path"},
#endif
#if defined(__FreeBSD__) || defined(__DragonFly__)
    {EMLINK, "it is a symbolic link, which is not followed, or its path loops; give the file's own path"},
#endif
    {ENAMETOOLONG, "its path is too long"},
    {EMFILE, "too many open files"},
    {ENFILE, "too many open files"},
    {EIO, "an I/O error"},
};

/* What a root open's saved @p err says (k_open_error_reasons), or NULL for another error. */
static const char*
open_error_reason(int err) {
    const auto* const end = std::end(k_open_error_reasons);
    const auto* const found =
        std::find_if(std::begin(k_open_error_reasons), end, [err](const auto& reason) { return reason.err == err; });
    return found != end ? found->text : NULL;
}

/* The root config @p path did not open (@p err saved at the failed open): said once, with the path asked for, unless
   this thread's loads keep quiet (the validator's composition loads, which reopen a file it reported itself). */
static int
note_root_open_failed(const char* path, int err) {
    if (t_section_warnings) {
        const char* reason = open_error_reason(err);
        if (reason != NULL) {
            LOG_WARN("Config: %s could not be opened (%s); the config is not loaded\n", path, reason);
        } else {
            LOG_WARN("Config: %s could not be opened (error %d); the config is not loaded\n", path, err);
        }
    }
    return DSD_USER_CONFIG_OPEN_FAILED;
}

/* The include @p path did not open (@p err saved at the failed open). 1 when it may another time
   (dsdneoUserConfig::includes_unopened), which is said with its name; 0 for one that is skipped as before. */
static int
include_may_open_later(const char* path, int err) {
    if (!dsd_path_may_open_later(path)) {
        return 0;
    }
    if (t_section_warnings) {
        const char* reason = open_error_reason(err);
        LOG_WARN("Config: the include %s cannot be opened now (%s) and is skipped\n", path,
                 reason != NULL ? reason : strerror(err));
    }
    return 1;
}

/* The root config @p path has a `version` other than 1 (a number or not, never quoted): said once, as
   note_root_open_failed() says. */
static int
note_root_version_refused(const char* path) {
    if (t_section_warnings) {
        LOG_WARN("Config: %s has a version other than 1, which this build does not read; the config is not loaded\n",
                 path);
    }
    return DSD_USER_CONFIG_VERSION_UNSUPPORTED;
}

int
user_config_set_section_warnings(int on) {
    const int was = t_section_warnings;
    t_section_warnings = on ? 1 : 0;
    return was;
}

static void
warn_section_too_long(void) {
    if (!t_section_warnings) {
        return;
    }
    LOG_WARN("Config: ignored a section whose name is longer than %d bytes, with its lines\n",
             (int)USER_CONFIG_SECTION_BYTES - 1);
}

static int
parse_key_value_fields(char* line, char** out_key, char** out_val) {
    if (!line || !out_key || !out_val) {
        return 0;
    }
    char* eq = strchr(line, '=');
    if (!eq) {
        return 0;
    }
    *eq = '\0';
    char* key = line;
    char* val = eq + 1;
    user_config_trim_ascii_whitespace(key);
    user_config_trim_ascii_whitespace(val);
    user_config_strip_wrapping_quotes(val);
    *out_key = key;
    *out_val = val;
    return 1;
}

static void
normalize_key_to_lower(const char* key, char* key_lc, size_t key_lc_size) {
    if (!key_lc || key_lc_size == 0) {
        return;
    }
    DSD_SNPRINTF(key_lc, key_lc_size, "%.*s", (int)(key_lc_size - 1), key ? key : "");
    key_lc[key_lc_size - 1] = '\0';
    user_config_lowercase_ascii(key_lc);
}

static int
parse_input_source_value(const char* val, dsdneoUserInputSource* out_source) {
    if (!val || !*val || !out_source) {
        return -1;
    }
    if (dsd_strcasecmp(val, "pulse") == 0) {
        *out_source = DSDCFG_INPUT_PULSE;
        return 0;
    }
    if (dsd_strcasecmp(val, "rtl") == 0) {
        *out_source = DSDCFG_INPUT_RTL;
        return 0;
    }
    if (dsd_strcasecmp(val, "rtltcp") == 0) {
        *out_source = DSDCFG_INPUT_RTLTCP;
        return 0;
    }
    if (dsd_strcasecmp(val, "airspy") == 0) {
        *out_source = DSDCFG_INPUT_AIRSPY;
        return 0;
    }
    if (dsd_strcasecmp(val, "soapy") == 0) {
        *out_source = DSDCFG_INPUT_SOAPY;
        return 0;
    }
    if (dsd_strcasecmp(val, "file") == 0) {
        *out_source = DSDCFG_INPUT_FILE;
        return 0;
    }
    if (dsd_strcasecmp(val, "tcp") == 0) {
        *out_source = DSDCFG_INPUT_TCP;
        return 0;
    }
    if (dsd_strcasecmp(val, "udp") == 0) {
        *out_source = DSDCFG_INPUT_UDP;
        return 0;
    }
    if (dsd_strcasecmp(val, "iqtcp") == 0) {
        *out_source = DSDCFG_INPUT_IQTCP;
        return 0;
    }
    if (dsd_strcasecmp(val, "iqudp") == 0) {
        *out_source = DSDCFG_INPUT_IQUDP;
        return 0;
    }
    if (dsd_strcasecmp(val, "ifaudio") == 0) {
        *out_source = DSDCFG_INPUT_IFAUDIO;
        return 0;
    }
    return -1;
}

static int
parse_output_backend_value(const char* val, dsdneoUserOutputBackend* out_backend) {
    if (!val || !*val || !out_backend) {
        return -1;
    }
    if (dsd_strcasecmp(val, "pulse") == 0) {
        *out_backend = DSDCFG_OUTPUT_PULSE;
        return 0;
    }
    if (dsd_strcasecmp(val, "null") == 0) {
        *out_backend = DSDCFG_OUTPUT_NULL;
        return 0;
    }
    return -1;
}

static int
parse_frontend_kind_value(const char* val, dsd_frontend_kind* out_frontend) {
    if (!val || !*val || !out_frontend) {
        return -1;
    }
    if (dsd_strcasecmp(val, "none") == 0) {
        *out_frontend = DSD_FRONTEND_NONE;
        return 0;
    }
    if (dsd_strcasecmp(val, "terminal") == 0) {
        *out_frontend = DSD_FRONTEND_TERMINAL;
        return 0;
    }
    if (dsd_strcasecmp(val, "native") == 0) {
        /* The retired native provider never rendered. Preserve persisted
         * configs by translating its spelling to the equivalent headless mode. */
        *out_frontend = DSD_FRONTEND_NONE;
        return 0;
    }
    return -1;
}

static void
set_config_frontend_kind(dsdneoUserConfig* cfg, dsd_frontend_kind frontend) {
    cfg->frontend_kind = frontend;
    cfg->frontend_kind_is_set = 1;
}

static int
parse_demod_path_value(const char* val, dsdneoUserDemodPath* out_path) {
    if (!val || !*val || !out_path) {
        return -1;
    }
    if (dsd_strcasecmp(val, "auto") == 0) {
        *out_path = DSDCFG_DEMOD_AUTO;
        return 0;
    }
    if (dsd_strcasecmp(val, "c4fm") == 0) {
        *out_path = DSDCFG_DEMOD_C4FM;
        return 0;
    }
    if (dsd_strcasecmp(val, "gfsk") == 0) {
        *out_path = DSDCFG_DEMOD_GFSK;
        return 0;
    }
    if (dsd_strcasecmp(val, "qpsk") == 0) {
        *out_path = DSDCFG_DEMOD_QPSK;
        return 0;
    }
    return -1;
}

/* The text keys the loader holds whole, by the bytes their field holds (NUL included); 0 for any other key. A device
   name (pulse_source, pulse_sink, an alias, the IF audio input's if_device; issue #947), and every other text key the
   loader copies as it is (issue #1027): a value cut to fit would name another device, endpoint or account. The keys
   with a rule of their own for a value too long are not here: rtl_freq, rtl_serial, the I/Q stream and IF fields, the
   rdio-scanner URL and key and the paths each keep what was there, and digital_resample reads any name it does not
   know, cut or not, as "auto". */
size_t
user_config_whole_text_capacity(const char* section, const char* key_lc) {
    struct whole_text_key {
        const char* section;
        const char* key;
        size_t capacity;
    };

    static const whole_text_key k_keys[] = {
        {"input", "pulse_source", sizeof(dsdneoUserConfig::pulse_input)},
        {"input", "pulse_input", sizeof(dsdneoUserConfig::pulse_input)},
        {"input", "if_device", sizeof(dsdneoUserConfig::if_device)},
        {"output", "pulse_sink", sizeof(dsdneoUserConfig::pulse_output)},
        {"output", "pulse_output", sizeof(dsdneoUserConfig::pulse_output)},
        {"input", "rtltcp_host", sizeof(dsdneoUserConfig::rtltcp_host)},
        {"input", "soapy_args", sizeof(dsdneoUserConfig::soapy_args)},
        {"input", "soapy_profile", sizeof(dsdneoUserConfig::soapy_profile)},
        {"input", "soapy_stream_format", sizeof(dsdneoUserConfig::soapy_stream_format)},
        {"input", "soapy_antenna", sizeof(dsdneoUserConfig::soapy_antenna)},
        {"input", "soapy_clock", sizeof(dsdneoUserConfig::soapy_clock)},
        {"input", "soapy_settings", sizeof(dsdneoUserConfig::soapy_settings)},
        {"input", "soapy_gains", sizeof(dsdneoUserConfig::soapy_gains)},
        {"input", "tcp_host", sizeof(dsdneoUserConfig::tcp_host)},
        {"input", "udp_addr", sizeof(dsdneoUserConfig::udp_addr)},
        {"mode", "dmr_lrrp_ports", sizeof(dsdneoUserConfig::dmr_lrrp_ports)},
        {"mode", "dmr_udp_comp_ports", sizeof(dsdneoUserConfig::dmr_udp_comp_ports)},
        {"radioreference", "username", sizeof(dsdneoUserConfig::rr_username)},
        {"radioreference", "app_key", sizeof(dsdneoUserConfig::rr_app_key)},
    };
    if (section == nullptr || key_lc == nullptr) {
        return 0U;
    }
    const whole_text_key* found =
        std::find_if(std::begin(k_keys), std::end(k_keys), [section, key_lc](const whole_text_key& k) {
            return strcmp(section, k.section) == 0 && strcmp(key_lc, k.key) == 0;
        });
    return found != std::end(k_keys) ? found->capacity : 0U;
}

/* A text key held whole (user_config_whole_text_capacity()) whose value is longer than its field refuses the whole
   config (DSD_USER_CONFIG_DEVICE_NAME_REFUSED): a value cut to fit would name another device, endpoint or account, and
   none would open the default one in place of the one named. 1, the key logged (never the value, which can be a
   credential), when @p key_lc in @p section is such a key and @p val too long. */
static int
text_value_refuses_config(const char* section, const char* key_lc, const char* val) {
    const size_t capacity = user_config_whole_text_capacity(section, key_lc);
    if (capacity == 0U || strlen(val) < capacity) {
        return 0;
    }
    const char* field = key_lc; /* the key's name, never its value */
    LOG_WARN("Config: %s is longer than %zu bytes; the config is refused whole\n", field, capacity - 1U);
    return 1;
}

/* @p dotted (`input.pulse_source`), a profile overlay key, split at its first '.' into lowercase @p section and
   @p key (64 bytes each). 0 when it has no '.' or a part is longer than any section or key. */
static int
split_profile_key(const char* dotted, char* section, char* key) {
    const char* dot = strchr(dotted, '.');
    if (!dot || (size_t)(dot - dotted) >= 64U || strlen(dot + 1) >= 64U) {
        return 0;
    }
    DSD_MEMCPY(section, dotted, (size_t)(dot - dotted));
    section[dot - dotted] = '\0';
    DSD_SNPRINTF(key, 64U, "%s", dot + 1);
    user_config_lowercase_ascii(section);
    user_config_lowercase_ascii(key);
    return 1;
}

/* A line the reader refused whole (longer than it reads, or holding a NUL byte; @p line holds the part read), in
   @p section, or, with @p dotted, a profile overlay line whose key names its section (`input.pulse_source`). Only its
   first token is read: after the leading whitespace of the part read, up to whitespace or '=', as the loader's own
   trim tells whitespace (dsd_ascii_isspace()), wherever the '=' is, inside the part read or past it. What follows is the value,
   never read (it can be a credential). A token that names a key held whole (a Pulse device, or another text key of
   user_config_whole_text_capacity()) refuses the whole config, as a value too long does (text_value_refuses_config());
   any other line is ignored. @p line_size is the reader's buffer. 1 when it
   refuses the config. */
static int
dropped_line_refuses_config(const char* section, const char* line, size_t line_size, int dotted) {
    const char* token = line;
    while (*token != '\0' && dsd_ascii_isspace((unsigned char)*token)) {
        token++;
    }
    size_t token_len = 0U;
    while (token[token_len] != '\0' && token[token_len] != '=' && !dsd_ascii_isspace((unsigned char)token[token_len])) {
        token_len++;
    }
    char key_lc[64];
    char overlay_section[64];
    if (token_len == 0U || token_len >= sizeof key_lc) {
        return 0;
    }
    DSD_MEMCPY(key_lc, token, token_len);
    key_lc[token_len] = '\0';
    user_config_lowercase_ascii(key_lc);
    if (dotted) {
        char overlay_token[64];
        char overlay_key[64];
        DSD_SNPRINTF(overlay_token, sizeof overlay_token, "%s", key_lc);
        if (!split_profile_key(overlay_token, overlay_section, overlay_key)) {
            return 0;
        }
        DSD_SNPRINTF(key_lc, sizeof key_lc, "%s", overlay_key);
        section = overlay_section;
    }
    if (user_config_whole_text_capacity(section, key_lc) == 0U) {
        return 0;
    }
    const char* field = key_lc; /* the key's name, never its value */
    LOG_WARN("Config: a %s line is longer than %zu bytes or holds a NUL byte; the config is refused whole\n", field,
             line_size - 1U);
    return 1;
}

static void
apply_input_source_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "source") == 0) {
        dsdneoUserInputSource source = DSDCFG_INPUT_UNSET;
        if (parse_input_source_value(val, &source) == 0) {
            cfg->input_source = source;
        }
    } else if (strcmp(key_lc, "pulse_source") == 0 || strcmp(key_lc, "pulse_input") == 0) {
        /* Whole: a longer name refused the config before it got here (text_value_refuses_config()). */
        if (strlen(val) < sizeof cfg->pulse_input) {
            copy_text_value(cfg->pulse_input, sizeof cfg->pulse_input, val);
        }
    }
}

/* rtl_sql_mode: level (rtl_sql's threshold), auto (rtl_sql_margin_db over the learned floor) or noise
   (rtl_sql_margin_db of quieting on FM). Anything else keeps what was there; the validator reports it. */
static void
apply_rtl_sql_mode(const char* val, dsdneoUserConfig* cfg) {
    if (dsd_strcasecmp(val, "auto") == 0) {
        cfg->rtl_sql_mode = DSD_SQUELCH_MODE_AUTO;
    } else if (dsd_strcasecmp(val, "noise") == 0) {
        cfg->rtl_sql_mode = DSD_SQUELCH_MODE_NOISE;
    } else if (dsd_strcasecmp(val, "level") == 0) {
        cfg->rtl_sql_mode = DSD_SQUELCH_MODE_LEVEL;
    }
}

/* A key a session's snapshot marked unholdable (issue #1027 B22, B27) holds a value again once a replacement is taken:
   its mark goes. A replacement refused (too long, a path that does not expand) leaves the field, and its mark. */
static void
unmark_unholdable(dsdneoUserConfig* cfg, unsigned bit) {
    cfg->input_unholdable &= ~bit;
}

/* rtl_freq is kept as text. A value cut to fit would parse as another frequency ("146.52...M" without its M), so one
   too long for the field is refused and the key keeps what was there. */
static void
apply_rtl_freq(const char* key_lc, const char* val, dsdneoUserConfig* cfg) {
    if (strlen(val) >= sizeof cfg->rtl_freq) {
        LOG_WARN("Config: invalid %s = '%s'; too long, keeping previous/default value\n", key_lc, val);
        return;
    }
    copy_text_value(cfg->rtl_freq, sizeof cfg->rtl_freq, val);
    unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_RTL_FREQ);
}

static_assert(sizeof(((dsdneoUserConfig*)0)->rtl_serial) == DSD_RTL_SERIAL_MAX + 1,
              "rtl_serial holds the longest serial an input can name");

/* rtl_serial: the dongle's USB serial, exactly ("" selects by rtl_device). A serial the rule refuses
   (dsd_rtl_serial_is_valid()) is never cut or trimmed into another one: the key is marked refused, and the input it
   builds does not start (format_rtl_input_spec()), as an invalid airspy_serial refuses the Airspy. */
static void
apply_rtl_serial(const char* val, dsdneoUserConfig* cfg) {
    cfg->rtl_serial_is_set = 1;
    cfg->rtl_serial[0] = '\0';
    cfg->rtl_serial_invalid = 0;
    if (val[0] == '\0') {
        return;
    }
    if (!dsd_rtl_serial_is_valid(val) || strlen(val) >= sizeof cfg->rtl_serial) {
        LOG_WARN("Config: invalid rtl_serial = '%s'; give the serial exactly as dsd-neo --rtl-list shows it (up to %d "
                 "printable characters, no ':' or '\"', no space at either end). The RTL-SDR input will not start "
                 "until it is fixed.\n",
                 val, DSD_RTL_SERIAL_MAX);
        cfg->rtl_serial_invalid = 1;
        return;
    }
    DSD_SNPRINTF(cfg->rtl_serial, sizeof cfg->rtl_serial, "%s", val);
}

/* The keys that name the RTL-SDR: 1 when @p key_lc is one of them. */
static int
apply_input_rtl_selector_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    if (strcmp(key_lc, "rtl_device") == 0) {
        if (apply_integer_setting(val, 0, mode, &cfg->rtl_device)) {
            cfg->rtl_device_is_set = 1;
        }
        return 1;
    }
    if (strcmp(key_lc, "rtl_serial") == 0) {
        apply_rtl_serial(val, cfg);
        return 1;
    }
    return 0;
}

static int
apply_input_rtl_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    if (apply_input_rtl_selector_keys(cfg, key_lc, val, mode)) {
        return 1;
    }
    if (strcmp(key_lc, "rtl_freq") == 0) {
        apply_rtl_freq(key_lc, val, cfg);
    } else if (strcmp(key_lc, "rtl_gain") == 0) {
        if (apply_integer_setting(val, 22, mode, &cfg->rtl_gain)) {
            cfg->rtl_gain_is_set = 1;
        }
    } else if (strcmp(key_lc, "rtl_ppm") == 0) {
        if (apply_integer_setting(val, 0, mode, &cfg->rtl_ppm)) {
            cfg->rtl_ppm_is_set = 1;
        }
    } else if (strcmp(key_lc, "rtl_bw_khz") == 0) {
        (void)apply_integer_setting(val, 12, mode, &cfg->rtl_bw_khz);
    } else if (strcmp(key_lc, "rtl_sql") == 0) {
        (void)apply_integer_setting(val, 0, mode, &cfg->rtl_sql);
        cfg->rtl_sql_is_set = 1;
    } else if (strcmp(key_lc, "rtl_sql_mode") == 0) {
        apply_rtl_sql_mode(val, cfg);
        cfg->rtl_sql_is_set = 1;
    } else if (strcmp(key_lc, "rtl_sql_margin_db") == 0) {
        (void)apply_integer_setting(val, DSD_SQUELCH_MARGIN_DEFAULT_DB, mode, &cfg->rtl_sql_margin_db);
        cfg->rtl_sql_is_set = 1;
    } else if (strcmp(key_lc, "rtl_volume") == 0) {
        (void)apply_integer_setting(val, 1, mode, &cfg->rtl_volume);
    } else if (strcmp(key_lc, "auto_ppm") == 0 || strcmp(key_lc, "rtl_auto_ppm") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->rtl_auto_ppm = b;
            cfg->rtl_auto_ppm_is_set = 1;
        }
    } else {
        return 0;
    }
    return 1;
}

static int
apply_input_rtltcp_soapy_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    if (strcmp(key_lc, "rtltcp_host") == 0) {
        copy_text_value(cfg->rtltcp_host, sizeof cfg->rtltcp_host, val);
        unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_RTLTCP_HOST);
    } else if (strcmp(key_lc, "rtltcp_port") == 0) {
        (void)apply_integer_setting(val, 1234, mode, &cfg->rtltcp_port);
    } else if (strcmp(key_lc, "soapy_args") == 0) {
        copy_text_value(cfg->soapy_args, sizeof cfg->soapy_args, val);
        unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_SOAPY_ARGS);
    } else if (strcmp(key_lc, "soapy_profile") == 0) {
        copy_text_value(cfg->soapy_profile, sizeof cfg->soapy_profile, val);
    } else if (strcmp(key_lc, "soapy_stream_format") == 0) {
        copy_text_value(cfg->soapy_stream_format, sizeof cfg->soapy_stream_format, val);
    } else if (strcmp(key_lc, "soapy_antenna") == 0) {
        copy_text_value(cfg->soapy_antenna, sizeof cfg->soapy_antenna, val);
    } else if (strcmp(key_lc, "soapy_clock") == 0) {
        copy_text_value(cfg->soapy_clock, sizeof cfg->soapy_clock, val);
    } else if (strcmp(key_lc, "soapy_settings") == 0) {
        copy_whole_text_value(key_lc, cfg->soapy_settings, sizeof cfg->soapy_settings, val);
    } else if (strcmp(key_lc, "soapy_gains") == 0) {
        copy_whole_text_value(key_lc, cfg->soapy_gains, sizeof cfg->soapy_gains, val);
    } else if (strcmp(key_lc, "soapy_bandwidth_hz") == 0) {
        if (apply_integer_setting(val, -1, mode, &cfg->soapy_bandwidth_hz)) {
            cfg->soapy_bandwidth_hz_is_set = 1;
        }
    } else if (strcmp(key_lc, "digital_resample") == 0) {
        /* Empty is auto, as the policy reads it, and is held by that name (issue #1027 B28): a patch that resets the
           policy names a value, which a replay's retained [input] then takes (dsd_user_config_merge_retained_input()
           cannot tell an empty field from a key the patch left out). */
        copy_text_value(cfg->digital_resample, sizeof cfg->digital_resample, val[0] != '\0' ? val : "auto");
    } else {
        return 0;
    }
    return 1;
}

static int
apply_input_file_network_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    if (strcmp(key_lc, "file_path") == 0) {
        if (copy_path_expanded(key_lc, cfg->file_path, sizeof cfg->file_path, val) == 0) {
            unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_FILE_PATH);
        }
    } else if (strcmp(key_lc, "file_sample_rate") == 0) {
        (void)apply_integer_setting(val, 48000, mode, &cfg->file_sample_rate);
    } else if (strcmp(key_lc, "tcp_host") == 0) {
        copy_text_value(cfg->tcp_host, sizeof cfg->tcp_host, val);
        unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_TCP_HOST);
    } else if (strcmp(key_lc, "tcp_port") == 0) {
        (void)apply_integer_setting(val, 7355, mode, &cfg->tcp_port);
    } else if (strcmp(key_lc, "udp_addr") == 0) {
        copy_text_value(cfg->udp_addr, sizeof cfg->udp_addr, val);
        unmark_unholdable(cfg, DSD_USER_CONFIG_UNHOLDABLE_UDP_ADDR);
    } else if (strcmp(key_lc, "udp_port") == 0) {
        (void)apply_integer_setting(val, 7355, mode, &cfg->udp_port);
    } else {
        return 0;
    }
    return 1;
}

/* A text field of a raw I/Q stream's spec (issue #743): a value cut to fit would read as another value, so one too long
   is refused and the key keeps what was there, as rtl_freq does. The spec parser judges the text itself. */
static void
apply_iq_stream_text(const char* key_lc, const char* val, char* out, size_t out_size) {
    if (strlen(val) >= out_size) {
        LOG_WARN("Config: invalid %s = '%s'; too long, keeping previous/default value\n", key_lc, val);
        return;
    }
    copy_text_value(out, out_size, val);
}

static int
apply_input_iq_stream_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    if (strcmp(key_lc, "iq_host") == 0) {
        apply_iq_stream_text(key_lc, val, cfg->iq_host, sizeof cfg->iq_host);
    } else if (strcmp(key_lc, "iq_port") == 0) {
        (void)apply_integer_setting(val, 0, mode, &cfg->iq_port);
    } else if (strcmp(key_lc, "iq_rate") == 0) {
        apply_iq_stream_text(key_lc, val, cfg->iq_rate, sizeof cfg->iq_rate);
    } else if (strcmp(key_lc, "iq_format") == 0) {
        apply_iq_stream_text(key_lc, val, cfg->iq_format, sizeof cfg->iq_format);
    } else if (strcmp(key_lc, "iq_freq") == 0) {
        apply_iq_stream_text(key_lc, val, cfg->iq_freq, sizeof cfg->iq_freq);
    } else {
        return 0;
    }
    return 1;
}

/* The [input] section being read (issue #947): the source it names and the first IF key it names, settled when the
   section ends (input_scope_end()). A file's [input] ends at the next section header or the end of the file; a
   profile's input.* keys end with the profile pass. The loader in progress on this thread holds its scope in
   t_input_scope (t_input_scope_active); none outside a load. */
namespace {
struct input_scope {
    bool open = false;
    int source = -1;              /* a dsdneoUserInputSource the section named, -1 for none */
    const char* if_key = nullptr; /* one of input_scope_note()'s static key names */
};

thread_local bool t_input_scope_active = false;
thread_local input_scope t_input_scope;

/* Gives a loader a fresh t_input_scope for its lifetime, putting back the one before (a load inside a load). */
class input_scope_guard {
  public:
    input_scope_guard() : previous_active_(t_input_scope_active), previous_(t_input_scope) {
        t_input_scope_active = true;
        t_input_scope = input_scope{};
    }

    ~input_scope_guard() {
        t_input_scope_active = previous_active_;
        t_input_scope = previous_;
    }

    input_scope_guard(const input_scope_guard&) = delete;
    input_scope_guard& operator=(const input_scope_guard&) = delete;

  private:
    bool previous_active_;
    input_scope previous_;
};
} // namespace

/* An [input] key the section names: its source, and the first IF key, named whether its value is taken or not. A config
   built key by key with no file (dsd_user_config_apply_key(): no scope) keeps the IF key in if_key_named, judged
   against the source once every key is in (dsd_user_config_if_keys_refused_key()). */
static void
input_scope_note(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    static const char* const k_if_keys[] = {"if_device", "if_freq", "if_hz", "if_spectrum", "if_channel"};
    const char* if_key = nullptr;
    for (const char* key : k_if_keys) {
        if (strcmp(key_lc, key) == 0) {
            if_key = key;
        }
    }
    if (!t_input_scope_active) {
        if (if_key != nullptr && cfg->if_key_named[0] == '\0') {
            DSD_SNPRINTF(cfg->if_key_named, sizeof cfg->if_key_named, "%s", if_key);
        }
        return;
    }
    input_scope* scope = &t_input_scope;
    scope->open = true;
    dsdneoUserInputSource source = DSDCFG_INPUT_UNSET;
    if (strcmp(key_lc, "source") == 0 && parse_input_source_value(val, &source) == 0) {
        scope->source = (int)source;
        return;
    }
    if (scope->if_key == nullptr) {
        scope->if_key = if_key;
    }
}

/* The [input] section read ends (issue #947): an IF key it named without naming source = "ifaudio" itself refuses the
   config (if_key_refused, the first such key kept); a section that names another source drops the IF keys an earlier
   one left, as it replaces that input. */
static void
input_scope_end(dsdneoUserConfig* cfg) {
    input_scope* scope = &t_input_scope;
    if (!scope->open) {
        return;
    }
    if (scope->if_key != nullptr && scope->source != (int)DSDCFG_INPUT_IFAUDIO) {
        if (cfg->if_key_refused[0] == '\0') {
            DSD_SNPRINTF(cfg->if_key_refused, sizeof cfg->if_key_refused, "%s", scope->if_key);
        }
        LOG_WARN("Config: [input] %s needs source = \"ifaudio\" in the same section; the config is refused\n",
                 scope->if_key);
    } else if (scope->source >= 0 && scope->source != (int)DSDCFG_INPUT_IFAUDIO) {
        dsd_user_config_drop_if_keys(cfg);
    }
    *scope = input_scope{};
}

/* if_spectrum / if_channel: one of @p names (lower case, any case read), its index in @p out; -1 for any other value. */
static int
if_settings_word(const char* val, const char* const* names, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (dsd_strcasecmp(val, names[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* A receiver's IF audio input and the IF settings (issue #947). A value the loader refuses keeps what was there and
   leaves the key unnamed, as other keys do; the validator names it. */
static int
apply_input_if_audio_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    static const char* const k_spectrum[] = {"upright", "inverted"};
    static const char* const k_channel[] = {"mix", "left", "right"};
    if (strcmp(key_lc, "if_device") == 0) {
        /* Whole: a longer name refused the config before it got here (text_value_refuses_config()). */
        if (strlen(val) < sizeof cfg->if_device) {
            copy_text_value(cfg->if_device, sizeof cfg->if_device, val);
            cfg->if_device_is_set = 1;
        }
        return 1;
    }
    if (strcmp(key_lc, "if_freq") == 0) {
        if (strlen(val) < sizeof cfg->if_freq) {
            copy_text_value(cfg->if_freq, sizeof cfg->if_freq, val);
        } else {
            /* No frequency is that long: the field keeps a text that is none, so the validator, the start and a live
               apply refuse the input it names, never taking it for one with no FREQ or an earlier one. */
            LOG_WARN("Config: invalid if_freq; longer than %zu bytes\n", sizeof cfg->if_freq - 1U);
            DSD_SNPRINTF(cfg->if_freq, sizeof cfg->if_freq, "(longer than %zu bytes)", sizeof cfg->if_freq - 1U);
        }
        cfg->if_freq_is_set = 1;
        return 1;
    }
    if (strcmp(key_lc, "if_hz") == 0) {
        const uint32_t hz = dsd_parse_freq_hz(val);
        if (hz != 0U) {
            cfg->if_settings.if_hz = hz;
            cfg->if_hz_is_set = 1;
            return 1;
        }
    } else if (strcmp(key_lc, "if_spectrum") == 0) {
        const int word = if_settings_word(val, k_spectrum, 2U);
        if (word >= 0) {
            cfg->if_settings.inverted = (uint8_t)word;
            cfg->if_spectrum_is_set = 1;
            return 1;
        }
    } else if (strcmp(key_lc, "if_channel") == 0) {
        const int word = if_settings_word(val, k_channel, 3U);
        if (word >= 0) {
            cfg->if_settings.lane = (uint8_t)word;
            cfg->if_channel_is_set = 1;
            return 1;
        }
    } else {
        return 0;
    }
    /* The rejected text is not quoted: it may hold anything pasted there (a key, a password). */
    const char* expected = strcmp(key_lc, "if_hz") == 0         ? "a frequency above 0 (Hz, or with k, M or G)"
                           : strcmp(key_lc, "if_spectrum") == 0 ? "upright or inverted"
                                                                : "mix, left or right";
    LOG_WARN("Config: invalid %s; expected %s; keeping previous/default value\n", key_lc, expected);
    return 1;
}

static void
apply_input_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val, user_cfg_parse_mode_t mode) {
    input_scope_note(cfg, key_lc, val);
    /* Source-independent advisory threshold; LOW advisories exist for every input family. */
    if (strcmp(key_lc, "input_warn_db") == 0) {
        double parsed = 0.0;
        if (user_config_parse_double_value(val, &parsed) == 0) {
            cfg->input_warn_db = parsed;
            cfg->input_warn_db_is_set = 1;
        }
        return;
    }
    if (strncmp(key_lc, "airspy_", 7) == 0) {
        if (strcmp(key_lc, "airspy_serial") == 0) {
            cfg->airspy_serial_is_set = 1;
        }
        if (dsd_airspy_config_set(&cfg->airspy, key_lc, val) != 0) {
            LOG_WARN("Config: invalid %s = '%s'; %s\n", key_lc, val,
                     strcmp(key_lc, "airspy_serial") == 0 ? "Airspy selection requires an explicit serial override"
                                                          : "keeping previous/default value");
            if (strcmp(key_lc, "airspy_serial") == 0) {
                cfg->airspy_invalid = 1;
            }
        } else if (strcmp(key_lc, "airspy_serial") == 0) {
            cfg->airspy_invalid = 0;
        }
        return;
    }
    apply_input_source_keys(cfg, key_lc, val);
    if (apply_input_rtl_keys(cfg, key_lc, val, mode)) {
        return;
    }
    if (apply_input_rtltcp_soapy_keys(cfg, key_lc, val, mode)) {
        return;
    }
    if (apply_input_file_network_keys(cfg, key_lc, val, mode)) {
        return;
    }
    if (apply_input_iq_stream_keys(cfg, key_lc, val, mode)) {
        return;
    }
    (void)apply_input_if_audio_keys(cfg, key_lc, val);
}

static void
apply_output_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "backend") == 0) {
        dsdneoUserOutputBackend backend = DSDCFG_OUTPUT_UNSET;
        if (parse_output_backend_value(val, &backend) == 0) {
            cfg->output_backend = backend;
        }
    } else if (strcmp(key_lc, "pulse_sink") == 0 || strcmp(key_lc, "pulse_output") == 0) {
        /* Whole, as pulse_source is. */
        if (strlen(val) < sizeof cfg->pulse_output) {
            copy_text_value(cfg->pulse_output, sizeof cfg->pulse_output, val);
        }
    } else if (strcmp(key_lc, "frontend") == 0) {
        dsd_frontend_kind frontend = DSD_FRONTEND_NONE;
        if (parse_frontend_kind_value(val, &frontend) == 0) {
            set_config_frontend_kind(cfg, frontend);
        }
    } else if (strcmp(key_lc, "terminal_mouse_wheel") == 0) {
        int enabled = 0;
        if (user_config_parse_bool_value(val, &enabled) == 0) {
            cfg->terminal_mouse_wheel = enabled;
            cfg->terminal_mouse_wheel_is_set = 1;
        }
    } else if (strcmp(key_lc, "ncurses_ui") == 0) {
        int enabled = 0;
        if (user_config_parse_bool_value(val, &enabled) == 0) {
            set_config_frontend_kind(cfg, enabled ? DSD_FRONTEND_TERMINAL : DSD_FRONTEND_NONE);
        }
    }
}

/*
 * Assign a parsed boolean, leaving the field alone when the value does not
 * parse. Factored out because eight [trunking] keys repeated it verbatim and
 * the resulting if-chain hit the CCN 15 ceiling tools/lizard.sh --strict
 * enforces the moment the scanner and candidate-preference keys were added.
 * One decision per key now, not two.
 */
static void
assign_bool_key(int* field, const char* val) {
    int b = 0;
    if (user_config_parse_bool_value(val, &b) == 0) {
        *field = b;
    }
}

/* [mode] edacs_addressing. A value it does not name leaves the key unset (the validator warns), so an edacs_ea beside
   it still answers. */
static void
assign_edacs_addressing_key(dsdneoUserConfig* cfg, const char* val) {
    static const struct {
        const char* name;
        dsdneoUserEdacsAddressing value;
    } k_names[] = {
        {"none", DSDCFG_EDACS_ADDRESSING_NONE},
        {"standard", DSDCFG_EDACS_ADDRESSING_STANDARD},
        {"extended", DSDCFG_EDACS_ADDRESSING_EXTENDED},
    };

    for (size_t i = 0; val && i < sizeof k_names / sizeof k_names[0]; i++) {
        if (dsd_strcasecmp(val, k_names[i].name) == 0) {
            cfg->has_edacs_variant = 1;
            cfg->edacs_addressing = k_names[i].value;
            return;
        }
    }
}

static void
apply_mode_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "decode") == 0) {
        dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
        if (user_config_parse_decode_mode_value(val, &mode) == 0) {
            cfg->decode_mode = mode;
        }
    } else if (strcmp(key_lc, "dmr_mono") == 0) {
        cfg->has_dmr_mono = 1;
        assign_bool_key(&cfg->dmr_mono, val);
    } else if (strcmp(key_lc, "dmr_lrrp_ports") == 0) {
        copy_text_value(cfg->dmr_lrrp_ports, sizeof cfg->dmr_lrrp_ports, val);
    } else if (strcmp(key_lc, "dmr_udp_comp_ports") == 0) {
        copy_text_value(cfg->dmr_udp_comp_ports, sizeof cfg->dmr_udp_comp_ports, val);
    } else if (strcmp(key_lc, "edacs_ea") == 0) {
        cfg->has_edacs_variant = 1;
        assign_bool_key(&cfg->edacs_ea, val);
    } else if (strcmp(key_lc, "edacs_addressing") == 0) {
        assign_edacs_addressing_key(cfg, val);
    } else if (strcmp(key_lc, "edacs_esk") == 0) {
        cfg->has_edacs_variant = 1;
        assign_bool_key(&cfg->edacs_esk, val);
    } else if (strcmp(key_lc, "demod") == 0) {
        dsdneoUserDemodPath path = DSDCFG_DEMOD_UNSET;
        cfg->has_demod = 1;
        if (parse_demod_path_value(val, &path) == 0) {
            cfg->demod_path = path;
        }
    }
}

/* The [trunking] PATH keys, split out of apply_trunking_section_key() to keep
   that if-chain under the CCN 15 ceiling (see assign_bool_key above).
   Returns 1 when key_lc was one of them. */
static int
apply_trunking_section_path_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "chan_csv") == 0) {
        (void)copy_path_expanded(key_lc, cfg->trunk_chan_csv, sizeof cfg->trunk_chan_csv, val);
    } else if (strcmp(key_lc, "group_csv") == 0) {
        (void)copy_path_expanded(key_lc, cfg->trunk_group_csv, sizeof cfg->trunk_group_csv, val);
    } else if (strcmp(key_lc, "src_csv") == 0) {
        (void)copy_path_expanded(key_lc, cfg->trunk_src_csv, sizeof cfg->trunk_src_csv, val);
    } else if (strcmp(key_lc, "p25_bandplan_csv") == 0) {
        (void)copy_path_expanded(key_lc, cfg->trunk_p25_bandplan_csv, sizeof cfg->trunk_p25_bandplan_csv, val);
    } else {
        return 0;
    }
    return 1;
}

/* The skip-silent reading length (#834) is refused, never clamped: a value other than 0 or 10..500, or not a whole
   number, is reported and the one already loaded (0, for a base file) stays. --validate-config reports it as an
   error. */
static void
apply_trunking_scan_skip_silent_ms(dsdneoUserConfig* cfg, const char* val) {
    int ms = 0;
    if (dsd_parse_int_strict(val, 10, 0, DSD_SCAN_SKIP_SILENT_MS_MAX, &ms) != 0
        || !dsd_scan_skip_silent_ms_is_valid(ms)) {
        LOG_WARN("Config: invalid scan_skip_silent_ms = '%s' (expected 0 or %d to %d); keeping %d\n", val ? val : "",
                 DSD_SCAN_SKIP_SILENT_MS_MIN, DSD_SCAN_SKIP_SILENT_MS_MAX, cfg->trunk_scan_skip_silent_ms);
        return;
    }
    cfg->trunk_scan_skip_silent_ms = ms;
}

static int
apply_trunking_section_scan_timing_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "scan_voice_only") == 0) {
        assign_bool_key(&cfg->trunk_scan_voice_only, val);
    } else if (strcmp(key_lc, "scan_skip_silent") == 0) {
        assign_bool_key(&cfg->trunk_scan_skip_silent, val);
    } else if (strcmp(key_lc, "scan_skip_silent_ms") == 0) {
        apply_trunking_scan_skip_silent_ms(cfg, val);
    } else if (strcmp(key_lc, "scan_voice_qualify_ms") == 0) {
        int parsed = 0;
        if (user_config_parse_int_value(val, &parsed) == 0) {
            cfg->trunk_scan_voice_qualify_ms = parsed;
        }
    } else if (strcmp(key_lc, "scan_voice_hold_ms") == 0) {
        int parsed = 0;
        if (user_config_parse_int_value(val, &parsed) == 0) {
            cfg->trunk_scan_voice_hold_ms = parsed;
        }
    } else if (strcmp(key_lc, "scan_max_visit_ms") == 0) {
        int parsed = 0;
        if (user_config_parse_int_value(val, &parsed) == 0) {
            cfg->trunk_scan_max_visit_ms = parsed;
        }
    } else {
        return 0;
    }
    return 1;
}

static void
apply_trunking_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (apply_trunking_section_scan_timing_key(cfg, key_lc, val)) {
        return;
    }
    if (apply_trunking_section_path_key(cfg, key_lc, val)) {
        return;
    }
    if (strcmp(key_lc, "enabled") == 0) {
        assign_bool_key(&cfg->trunk_enabled, val);
    } else if (strcmp(key_lc, "allow_list") == 0) {
        assign_bool_key(&cfg->trunk_use_allow_list, val);
    } else if (strcmp(key_lc, "tune_group_calls") == 0) {
        assign_bool_key(&cfg->trunk_tune_group_calls, val);
    } else if (strcmp(key_lc, "tune_private_calls") == 0) {
        assign_bool_key(&cfg->trunk_tune_private_calls, val);
    } else if (strcmp(key_lc, "tune_data_calls") == 0) {
        assign_bool_key(&cfg->trunk_tune_data_calls, val);
    } else if (strcmp(key_lc, "persist_tg_lockouts") == 0) {
        assign_bool_key(&cfg->trunk_persist_tg_lockouts, val);
    } else if (strcmp(key_lc, "tune_enc_calls") == 0) {
        assign_bool_key(&cfg->trunk_tune_enc_calls, val);
    } else if (strcmp(key_lc, "scanner") == 0) {
        assign_bool_key(&cfg->trunk_scanner, val);
    } else if (strcmp(key_lc, "p25_prefer_candidates") == 0) {
        assign_bool_key(&cfg->trunk_p25_prefer_candidates, val);
    }
}

static void
apply_radioreference_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "username") == 0) {
        copy_text_value(cfg->rr_username, sizeof cfg->rr_username, val);
    } else if (strcmp(key_lc, "app_key") == 0) {
        copy_text_value(cfg->rr_app_key, sizeof cfg->rr_app_key, val);
    }
}

/* The list number a [trunk_scan] path key names: targets_csv is list 1, targets_csv_N list N (2..8); 0 for any other
   key ("targets_csv_1" and "targets_csv_02" name none, so a list has one spelling). */
static int
trunk_scan_list_key_number(const char* key_lc) {
    if (strcmp(key_lc, "targets_csv") == 0) {
        return 1;
    }
    if (strncmp(key_lc, "targets_csv_", 12) != 0 || key_lc[12] < '2' || key_lc[12] > '0' + DSD_TRUNK_SCAN_MAX_LISTS
        || key_lc[13] != '\0') {
        return 0;
    }
    return key_lc[12] - '0';
}

/* An empty targets_csv_N clears list N and every later one an earlier file or profile left, path and off state
   (issue #697): a list this file or profile names itself stays, so "targets_csv_2 = \"\"" beside "targets_csv_3 = ..."
   is a gap the start rules refuse, and so does an off state when it names lists_off too. Run after every list key, so
   the order keys come in does not matter. */
static void
trunk_scan_lists_settle(dsdneoUserConfig* cfg) {
    for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        if ((cfg->trunk_scan_lists_layer_named & (1U << i)) == 0U || cfg->trunk_scan_lists[i].path[0] != '\0') {
            continue;
        }
        for (int j = i; j < DSD_TRUNK_SCAN_MAX_LISTS; j++) {
            if (j > i && (cfg->trunk_scan_lists_layer_named & (1U << j)) == 0U) {
                cfg->trunk_scan_lists[j].path[0] = '\0';
            }
            if (!cfg->trunk_scan_lists_off_layer_set) {
                cfg->trunk_scan_lists[j].start_off = 0U;
            }
        }
        break;
    }
    cfg->trunk_scan_list_count = dsd_trunk_scan_lists_span(cfg->trunk_scan_lists);
}

/* A file or profile starts reading: what it names of the lists is its own from here (trunk_scan_lists_settle()). */
static void
trunk_scan_lists_begin_layer(dsdneoUserConfig* cfg) {
    cfg->trunk_scan_lists_layer_named = 0U;
    cfg->trunk_scan_lists_off_layer_set = 0;
}

static void
apply_trunk_scan_list_key(dsdneoUserConfig* cfg, const char* key_lc, int list, const char* val) {
    dsd_trunk_scan_list_spec* spec = &cfg->trunk_scan_lists[list - 1];
    if (copy_path_expanded(key_lc, spec->path, sizeof spec->path, val) != 0) {
        return;
    }
    cfg->trunk_scan_lists_named |= 1U << (list - 1);
    cfg->trunk_scan_lists_layer_named |= 1U << (list - 1);
    trunk_scan_lists_settle(cfg);
}

/* lists_off names every list that starts off; one it leaves out starts on, and an empty value switches every list on.
   A value that is not a list of list numbers keeps what was there. */
static void
apply_trunk_scan_lists_off(dsdneoUserConfig* cfg, const char* val) {
    uint32_t mask = 0U;
    if (dsd_trunk_scan_lists_off_parse(val, &mask) != 0) {
        LOG_WARN("Config: invalid lists_off = '%s' (expected list numbers 1 to %d, comma-separated, each once); "
                 "keeping previous/default value\n",
                 val, DSD_TRUNK_SCAN_MAX_LISTS);
        return;
    }
    for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; i++) {
        cfg->trunk_scan_lists[i].start_off = (mask & (1U << i)) != 0U ? 1U : 0U;
    }
    cfg->trunk_scan_lists_off_is_set = 1;
    cfg->trunk_scan_lists_off_layer_set = 1;
    trunk_scan_lists_settle(cfg);
}

static void
apply_trunk_scan_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    const int list = trunk_scan_list_key_number(key_lc);
    if (list > 0) {
        apply_trunk_scan_list_key(cfg, key_lc, list, val);
    } else if (strcmp(key_lc, "lists_off") == 0) {
        apply_trunk_scan_lists_off(cfg, val);
    } else if (strcmp(key_lc, "enabled") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->trunk_scan_enabled = b;
        }
    } else if (strcmp(key_lc, "idle_dwell_ms") == 0) {
        int parsed = 0;
        if (user_config_parse_int_value(val, &parsed) == 0) {
            cfg->trunk_scan_idle_dwell_ms = parsed;
        }
    } else if (strcmp(key_lc, "activity_hold_ms") == 0) {
        int parsed = 0;
        if (user_config_parse_int_value(val, &parsed) == 0) {
            cfg->trunk_scan_activity_hold_ms = parsed;
        }
    }
}

static void
apply_logging_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "event_log") == 0 || strcmp(key_lc, "event_log_file") == 0) {
        (void)copy_path_expanded(key_lc, cfg->event_log, sizeof cfg->event_log, val);
    } else if (strcmp(key_lc, "frame_log") == 0) {
        (void)copy_path_expanded(key_lc, cfg->frame_log, sizeof cfg->frame_log, val);
    } else if (strcmp(key_lc, "p25_sm_log") == 0) {
        (void)copy_path_expanded(key_lc, cfg->p25_sm_log, sizeof cfg->p25_sm_log, val);
    }
}

static void
set_alert_event(dsdneoUserConfig* cfg, int event, int enabled) {
    if (enabled) {
        cfg->call_alert_events |= event;
    } else {
        cfg->call_alert_events &= ~event;
    }
}

static void
apply_alerts_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "enabled") == 0 || strcmp(key_lc, "call_alert") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->call_alert_enabled = b;
        }
    } else if (strcmp(key_lc, "voice_start") == 0 || strcmp(key_lc, "start") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            set_alert_event(cfg, DSD_CALL_ALERT_EVENT_VOICE_START, b);
        }
    } else if (strcmp(key_lc, "voice_end") == 0 || strcmp(key_lc, "end") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            set_alert_event(cfg, DSD_CALL_ALERT_EVENT_VOICE_END, b);
        }
    } else if (strcmp(key_lc, "data") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            set_alert_event(cfg, DSD_CALL_ALERT_EVENT_DATA, b);
        }
    }
}

static void
apply_recording_rdio_range_value(const char* val, int default_value, int min_value, int max_value, int* out_value) {
    if (!out_value) {
        return;
    }
    int v = 0;
    if (user_config_parse_int_value(val, &v) != 0) {
        v = default_value;
    }
    if (v < min_value) {
        v = min_value;
    }
    if (v > max_value) {
        v = max_value;
    }
    *out_value = v;
}

/* Issue #756: the NFM max gap is refused, never clamped: a value outside 0..10000, or not a whole number, is reported
   and the one already loaded (the default, for a base file) stays. --validate-config reports it as an error. */
static void
apply_recording_analog_max_gap(dsdneoUserConfig* cfg, const char* val) {
    int ms = 0;
    if (user_config_parse_int_value(val, &ms) != 0 || ms < 0 || ms > DSD_ANALOG_RECORD_MAX_GAP_MAX_MS) {
        LOG_WARN("Config: invalid analog_max_gap_ms (expected 0 to %d); keeping %d\n", DSD_ANALOG_RECORD_MAX_GAP_MAX_MS,
                 cfg->analog_max_gap_ms);
        return;
    }
    cfg->analog_max_gap_ms = ms;
}

/* Issue #668: the NFM pre-roll and rdio-scanner settings (the system IDs too, issue #931) are refused, never clamped:
   a value outside @p min_value..@p max_value, or not a whole number, is reported under @p name, never quoted (a
   mistaken value can be a credential; issue #931), and the one already loaded stays. --validate-config reports it as
   an error. */
namespace {
void
apply_recording_refused_range(const char* name, const char* val, int min_value, int max_value, int* out_value) {
    int v = 0;
    if (user_config_parse_int_value(val, &v) != 0 || v < min_value || v > max_value) {
        LOG_WARN("Config: invalid %s (expected %d to %d); keeping %d\n", name, min_value, max_value, *out_value);
        return;
    }
    *out_value = v;
}
} // namespace

/* Issue #931: rdio_mode is off, dirwatch, api or both, in any case. Anything else, an empty value included (the
   parser reads "" as off), is refused with a warning and the mode already loaded stays, as --validate-config reports it
   as an error. */
static void
apply_recording_rdio_mode(dsdneoUserConfig* cfg, const char* val) {
    int mode = DSD_RDIO_MODE_OFF;
    if (!val || val[0] == '\0' || dsd_rdio_mode_from_string(val, &mode) != 0) {
        LOG_WARN("Config: invalid rdio_mode (expected off|dirwatch|api|both); keeping %s\n",
                 dsd_rdio_mode_to_string(cfg->rdio_mode));
        return;
    }
    cfg->rdio_mode = mode;
}

/* Issue #931: the rdio-scanner API URL and key are refused when they do not fit, never cut short to another endpoint or
   credential; the warning names the key, never the value, which can carry a credential. --validate-config reports it
   as an error. */
static void
apply_recording_rdio_credential(const char* field, char* dst, size_t dst_size, const char* val) {
    if (strlen(val) >= dst_size) {
        LOG_WARN("Config: invalid %s; too long (at most %zu bytes), keeping previous/default value\n", field,
                 dst_size - 1U);
        return;
    }
    copy_text_value(dst, dst_size, val);
}

static int
apply_recording_basic_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "per_call_wav") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->per_call_wav = b;
        }
    } else if (strcmp(key_lc, "per_call_wav_dir") == 0) {
        (void)copy_path_expanded(key_lc, cfg->per_call_wav_dir, sizeof cfg->per_call_wav_dir, val);
    } else if (strcmp(key_lc, "static_wav") == 0) {
        (void)copy_path_expanded(key_lc, cfg->static_wav_path, sizeof cfg->static_wav_path, val);
    } else if (strcmp(key_lc, "raw_wav") == 0) {
        (void)copy_path_expanded(key_lc, cfg->raw_wav_path, sizeof cfg->raw_wav_path, val);
    } else if (strcmp(key_lc, "unknown_talkgroups_only") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->unknown_talkgroups_only = b;
        }
    } else if (strcmp(key_lc, "analog_max_gap_ms") == 0) {
        apply_recording_analog_max_gap(cfg, val);
    } else if (strcmp(key_lc, "analog_preroll_ms") == 0) {
        apply_recording_refused_range("analog_preroll_ms", val, 0, DSD_ANALOG_RECORD_PREROLL_MAX_MS,
                                      &cfg->analog_preroll_ms);
    } else {
        return 0;
    }
    return 1;
}

static int
apply_recording_rdio_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "rdio_mode") == 0) {
        apply_recording_rdio_mode(cfg, val);
    } else if (strcmp(key_lc, "rdio_system_id") == 0) {
        apply_recording_refused_range("rdio_system_id", val, 0, 2147483647, &cfg->rdio_system_id);
    } else if (strcmp(key_lc, "rdio_api_url") == 0) {
        apply_recording_rdio_credential(key_lc, cfg->rdio_api_url, sizeof cfg->rdio_api_url, val);
    } else if (strcmp(key_lc, "rdio_api_key") == 0) {
        apply_recording_rdio_credential(key_lc, cfg->rdio_api_key, sizeof cfg->rdio_api_key, val);
    } else if (strcmp(key_lc, "rdio_upload_timeout_ms") == 0) {
        apply_recording_rdio_range_value(val, cfg->rdio_upload_timeout_ms, 100, 120000, &cfg->rdio_upload_timeout_ms);
    } else if (strcmp(key_lc, "rdio_upload_retries") == 0) {
        apply_recording_rdio_range_value(val, cfg->rdio_upload_retries, 0, 10, &cfg->rdio_upload_retries);
    } else if (strcmp(key_lc, "rdio_api_delete_after_upload") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->rdio_api_delete_after_upload = b;
        }
    } else if (strcmp(key_lc, "rdio_analog_system_id") == 0) {
        apply_recording_refused_range("rdio_analog_system_id", val, 0, 2147483647, &cfg->rdio_analog_system_id);
    } else if (strcmp(key_lc, "rdio_analog_talkgroup") == 0) {
        apply_recording_refused_range("rdio_analog_talkgroup", val, 0, 2147483647, &cfg->rdio_analog_talkgroup);
    } else if (strcmp(key_lc, "rdio_unknown_talkgroup") == 0) {
        apply_recording_refused_range("rdio_unknown_talkgroup", val, 0, 2147483647, &cfg->rdio_unknown_talkgroup);
    } else {
        return 0;
    }
    return 1;
}

/* The rdio-scanner routing switches (issue #931): which system a call is filed under. */
static int
apply_recording_rdio_routing_keys(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "rdio_system_by_frequency") != 0) {
        return 0;
    }
    int b = 0;
    if (user_config_parse_bool_value(val, &b) == 0) {
        cfg->rdio_system_by_frequency = b;
    }
    return 1;
}

static void
apply_recording_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (apply_recording_basic_keys(cfg, key_lc, val) || apply_recording_rdio_routing_keys(cfg, key_lc, val)) {
        return;
    }
    (void)apply_recording_rdio_keys(cfg, key_lc, val);
}

static void
apply_dsp_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "iq_balance") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->iq_balance = b;
            cfg->iq_balance_is_set = 1;
        }
    } else if (strcmp(key_lc, "iq_dc_block") == 0) {
        int b = 0;
        if (user_config_parse_bool_value(val, &b) == 0) {
            cfg->iq_dc_block = b;
            cfg->iq_dc_block_is_set = 1;
        }
    }
}

/* The tone policy's keys (issue #527). A refused tone_filter keeps the mode already loaded; a refused tone_list is left
   empty and marked, so the policy it would have fed is applied as off rather than guessed. The message names the entry
   by number, never the text. --validate-config reports each as an error. */
static void
apply_analog_tone_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "tone_filter") == 0) {
        int mode = DSD_TONE_FILTER_OFF;
        if (dsd_tone_filter_mode_parse(val, &mode) != 0) {
            LOG_WARN("Config: invalid tone_filter (expected off, allow or block); keeping the previous/default\n");
            return;
        }
        cfg->analog_tone_filter = mode;
        return;
    }
    DSD_MEMSET(&cfg->analog_tone_set, 0, sizeof(cfg->analog_tone_set));
    cfg->analog_tone_list_refused = 0;
    if (val[0] == '\0') {
        return;
    }
    char err[DSD_TONE_LIST_ERROR_SIZE];
    if (dsd_tone_set_parse(val, &cfg->analog_tone_set, err, sizeof err) != 0) {
        LOG_WARN("Config: invalid tone_list: %s; the tone filter stays off\n", err);
        cfg->analog_tone_list_refused = 1;
    }
}

/* An analog width is refused, never clamped: a value the strict parser rejects is reported and the width already
   loaded (the default, for a base file) stays. --validate-config reports the same text as an error. */
static void
apply_analog_section_key(dsdneoUserConfig* cfg, const char* key_lc, const char* val) {
    if (strcmp(key_lc, "tone_filter") == 0 || strcmp(key_lc, "tone_list") == 0) {
        apply_analog_tone_key(cfg, key_lc, val);
        return;
    }
    const int kind = (strcmp(key_lc, "nfm_bandwidth_hz") == 0)  ? DSD_ANALOG_DEMOD_FM
                     : (strcmp(key_lc, "am_bandwidth_hz") == 0) ? DSD_ANALOG_DEMOD_AM
                                                                : -1;
    if (kind < 0) {
        return;
    }
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    int width_hz = 0;
    if (dsd_analog_width_parse(kind, val, &width_hz, err, sizeof err) != 0) {
        LOG_WARN("Config: invalid %s = '%s'; %s; keeping the previous/default width\n", key_lc, val, err);
        return;
    }
    if (kind == DSD_ANALOG_DEMOD_AM) {
        cfg->analog_am_bandwidth_hz = width_hz;
    } else {
        cfg->analog_nfm_bandwidth_hz = width_hz;
    }
}

static void
apply_section_key(dsdneoUserConfig* cfg, const char* section, const char* key_lc, const char* val,
                  user_cfg_parse_mode_t mode) {
    if (strcmp(section, "input") == 0) {
        cfg->has_input = 1;
        apply_input_section_key(cfg, key_lc, val, mode);
    } else if (strcmp(section, "output") == 0) {
        cfg->has_output = 1;
        apply_output_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "mode") == 0) {
        cfg->has_mode = 1;
        apply_mode_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "trunking") == 0) {
        cfg->has_trunking = 1;
        apply_trunking_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "radioreference") == 0) {
        cfg->has_radioreference = 1;
        apply_radioreference_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "trunk_scan") == 0) {
        cfg->has_trunk_scan = 1;
        apply_trunk_scan_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "logging") == 0) {
        cfg->has_logging = 1;
        apply_logging_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "alerts") == 0) {
        cfg->has_alerts = 1;
        apply_alerts_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "recording") == 0) {
        cfg->has_recording = 1;
        apply_recording_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "dsp") == 0) {
        cfg->has_dsp = 1;
        apply_dsp_section_key(cfg, key_lc, val);
    } else if (strcmp(section, "receive") == 0) {
        cfg->has_receive = 1;
        char error[160];
        if (dsd_receive_config_set(&cfg->receive, key_lc, val, error, sizeof(error)) != 0) {
            cfg->receive_refused = 1;
            LOG_WARN("Config [receive]: %s; receive defaults were not applied\n", error);
        }
    } else if (strcmp(section, "analog") == 0) {
        cfg->has_analog = 1;
        apply_analog_section_key(cfg, key_lc, val);
    }
}

static void note_section_present(dsdneoUserConfig* cfg, const char* section);

extern "C" void
dsd_user_config_init(dsdneoUserConfig* cfg) {
    user_cfg_reset(cfg);
}

/* Lowercase and trim a section or key name as the loader does; 0 when it is too long to hold. */
static int
user_config_normalize_name(const char* name, char* out, size_t out_size) {
    if (strlen(name) >= out_size) {
        return 0; /* no section or key name is that long; a cut one could name another */
    }
    DSD_SNPRINTF(out, out_size, "%s", name);
    user_config_lowercase_ascii(out);
    user_config_trim_ascii_whitespace(out);
    return 1;
}

extern "C" int
dsd_user_config_apply_section(dsdneoUserConfig* cfg, const char* section) {
    char section_lc[64];
    if (cfg == nullptr || section == nullptr || !user_config_normalize_name(section, section_lc, sizeof section_lc)) {
        return 0;
    }
    note_section_present(cfg, section_lc);
    return 1;
}

extern "C" int
dsd_user_config_apply_key(dsdneoUserConfig* cfg, const char* section, const char* key, const char* value) {
    if (cfg == nullptr || section == nullptr || key == nullptr) {
        return 0;
    }
    if (value == nullptr) {
        value = "";
    }
    char section_lc[64];
    char key_lc[64];
    if (!user_config_normalize_name(section, section_lc, sizeof section_lc)
        || !user_config_normalize_name(key, key_lc, sizeof key_lc)) {
        return 0;
    }
    /* A device name too long is refused, as the loader refuses the file holding it: the config is not taken. */
    if (text_value_refuses_config(section_lc, key_lc, value)) {
        return 0;
    }
    apply_section_key(cfg, section_lc, key_lc, value, USER_CFG_PARSE_MODE_BASE);
    return 1;
}

// INI loader ------------------------------------------------------------------

/* Forward declarations for include processing */
static int process_includes(const char* path, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                            int include_stack_size);
static int process_includes_stream(FILE* fp, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                                   int include_stack_size);

/* A section that sets every key it owns is present even with no key under it: a saved [analog] at the default has
   none, and loading it puts the default back. */
static void
note_section_present(dsdneoUserConfig* cfg, const char* section) {
    if (strcmp(section, "receive") == 0) {
        cfg->has_receive = 1;
    }
    if (strcmp(section, "analog") == 0) {
        cfg->has_analog = 1;
    }
}

/* @p line trimmed in place: nonzero when nothing is left of it but a comment. */
static int
config_line_trim_is_blank(char* line) {
    user_config_trim_ascii_whitespace(line);
    return line[0] == '\0' || line[0] == '#' || line[0] == ';';
}

int
user_config_line_section_kind(char* line) {
    if (line == nullptr || config_line_trim_is_blank(line)) {
        return -1;
    }
    char section[USER_CONFIG_SECTION_BYTES];
    const int parsed = parse_section_header_line(line, section, sizeof section);
    if (parsed == -2) {
        return 1; /* a section no reader takes: kept as it is, as a profile is */
    }
    if (parsed <= 0) {
        return -1;
    }
    return strncmp(section, "profile.", 8) == 0 ? 1 : 0;
}

/* Whether the top-level key @p key_lc is a `version` other than 1, which the loader does not read. */
static int
top_level_version_refused(const char* key_lc, const char* val) {
    if (strcmp(key_lc, "version") != 0) {
        return 0;
    }
    int version = 0;
    return user_config_parse_int_value(val, &version) != 0 || version != 1;
}

/* The base pass's reading of @p line as a section line: a header ends the section before it, one whose name is too long
   ignores the lines after it (*@p section_ignored). Nonzero when the line is consumed: a header, or a line under an
   ignored one. */
static int
base_section_line(dsdneoUserConfig* cfg, const char* line, char* current_section, size_t current_section_size,
                  int* section_ignored) {
    const int section_result = parse_section_header_line(line, current_section, current_section_size);
    if (section_result > 0) {
        *section_ignored = 0;
        input_scope_end(cfg);
        note_section_present(cfg, current_section);
        return 1;
    }
    if (section_result == -2) {
        *section_ignored = 1; /* its lines belong to no section, never to the one before it */
        input_scope_end(cfg);
        warn_section_too_long();
        return 1;
    }
    return *section_ignored;
}

/* Internal loader that does NOT reset the config struct.
 * Used for accumulating values from multiple files (includes). */
static int
user_config_load_no_reset_stream(FILE* fp, dsdneoUserConfig* cfg) {
    if (!cfg || !fp) {
        return -1;
    }
    trunk_scan_lists_begin_layer(cfg);
    const input_scope_guard scope_guard;

    user_config_line_buffer line_buffer;
    char* const line = line_buffer.text;
    char current_section[USER_CONFIG_SECTION_BYTES];
    current_section[0] = '\0';
    int section_ignored = 0; /* under a header whose name is too long */

    int invalid = 0;
    int got = 0;
    while ((got = user_config_read_line(fp, line, sizeof line_buffer.text, &invalid)) > 0) {
        if (invalid) {
            if (dropped_line_refuses_config(current_section, line, sizeof line_buffer.text, 0)) {
                return DSD_USER_CONFIG_DEVICE_NAME_REFUSED;
            }
            LOG_WARN("Config: ignored a line longer than %zu bytes or holding a NUL byte, whole\n",
                     sizeof line_buffer.text - 1U);
            continue;
        }
        if (config_line_trim_is_blank(line)) {
            continue;
        }

        if (base_section_line(cfg, line, current_section, sizeof current_section, &section_ignored)) {
            continue;
        }

        user_config_strip_inline_comment(line);
        user_config_trim_ascii_whitespace(line);
        if (line[0] == '\0') {
            continue;
        }

        char* key = NULL;
        char* val = NULL;
        if (!parse_key_value_fields(line, &key, &val)) {
            continue;
        }

        char key_lc[64];
        normalize_key_to_lower(key, key_lc, sizeof key_lc);

        if (current_section[0] == '\0') {
            // Top-level keys
            if (top_level_version_refused(key_lc, val)) {
                return DSD_USER_CONFIG_VERSION_UNSUPPORTED;
            }
            continue;
        }

        if (text_value_refuses_config(current_section, key_lc, val)) {
            return DSD_USER_CONFIG_DEVICE_NAME_REFUSED;
        }
        apply_section_key(cfg, current_section, key_lc, val, USER_CFG_PARSE_MODE_BASE);
    }
    input_scope_end(cfg);
    return got < 0 ? DSD_USER_CONFIG_READ_ERROR : 0;
}

/* @p rc of reading @p opened_path: a read error of that file itself (DSD_USER_CONFIG_READ_ERROR) is logged once, with
   its path, and passed on as USER_CFG_READ_ERROR_SAID, which every caller up to the public loader passes on unchanged
   (issue #931). */
static int
note_read_error(int rc, const char* opened_path) {
    if (rc != DSD_USER_CONFIG_READ_ERROR) {
        return rc;
    }
    LOG_WARN("Config: a read error in %s; the config is not loaded\n", opened_path);
    return USER_CFG_READ_ERROR_SAID;
}

/* Whether @p rc, a file's result inside the loader, fails the whole load whatever file it is in (an include too): a read
   error, already logged with its file, or a refused device name (DSD_USER_CONFIG_DEVICE_NAME_REFUSED). */
static int
user_cfg_load_failed_whole(int rc) {
    return rc == USER_CFG_READ_ERROR_SAID || rc == DSD_USER_CONFIG_DEVICE_NAME_REFUSED;
}

/* The public loaders' result: on any failure @p cfg is reset, holding nothing of the files (config.h); a read error
   anywhere is DSD_USER_CONFIG_READ_ERROR. */
static int
finish_public_load(int rc, dsdneoUserConfig* cfg) {
    if (rc == 0) {
        return 0;
    }
    user_cfg_reset(cfg);
    return rc == USER_CFG_READ_ERROR_SAID ? DSD_USER_CONFIG_READ_ERROR : rc;
}

/* @p path's base sections into @p cfg. The root config (@p root) that does not open, or has a version this build does
   not read, is said and given its own result (issue #1043); an include's is skipped by its caller, as before. */
static int
user_config_load_no_reset(const char* path, dsdneoUserConfig* cfg, int root) {
    if (!cfg || !path || !*path) {
        return -1;
    }

    char opened_path[2048];
    errno = 0;
    FILE* fp = dsd_path_fopen_resolved_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        const int err = errno;
        cfg->includes_unopened += root ? 0 : include_may_open_later(path, err);
        return root ? note_root_open_failed(path, err) : -1; /* a root gone since its first open too */
    }

    int rc = user_config_load_no_reset_stream(fp, cfg);
    fclose(fp);
    if (root && rc == DSD_USER_CONFIG_VERSION_UNSUPPORTED) {
        return note_root_version_refused(path);
    }
    return note_read_error(rc, opened_path);
}

int
dsd_user_config_load(const char* path, dsdneoUserConfig* cfg) {
    if (!cfg) {
        return -1;
    }

    user_cfg_reset(cfg);
    char root_path[2048];
    if (dsd_path_expand_user(path, root_path, sizeof root_path) != 0) {
        return -1;
    }

    /* Process includes first (they provide base values that can be overridden); a read error or a refused device name
       in any file fails the load, and nothing of it is used. */
    const char* stack[1] = {root_path};
    const int includes_rc = process_includes(root_path, cfg, 0, stack, 1);
    if (includes_rc != 0) {
        return finish_public_load(includes_rc, cfg); /* the root did not open or read: never opened again */
    }

    /* Now load the main config (which overrides included values) */
    return finish_public_load(user_config_load_no_reset(root_path, cfg, 1), cfg);
}

// Profile support -------------------------------------------------------------

/* Helper to apply a single dotted key (e.g., "input.source") to config */
static void
apply_profile_key(dsdneoUserConfig* cfg, const char* dotted_key, const char* val) {
    if (!cfg || !dotted_key || !val) {
        return;
    }

    /* Profile loader reads lines into a 1024-byte buffer; keep this scratch buffer at least that large to avoid
     * truncating dotted keys during parsing (and to silence -Wformat-truncation under _FORTIFY_SOURCE builds). */
    char buf[1024];
    DSD_SNPRINTF(buf, sizeof buf, "%s", dotted_key);
    buf[sizeof buf - 1] = '\0';

    char* dot = strchr(buf, '.');
    if (!dot) {
        return;
    }
    *dot = '\0';
    char* section = buf;
    char* key = dot + 1;

    /* Lowercase for comparison, in ASCII whatever the locale, as section headers are (issue #1042). */
    user_config_lowercase_ascii(section);
    user_config_lowercase_ascii(key);

    apply_section_key(cfg, section, key, val, USER_CFG_PARSE_MODE_PROFILE);
}

/* Internal: load config with include and profile support */
static int load_config_internal(const char* path, const char* profile_name, dsdneoUserConfig* cfg, int depth,
                                const char** include_stack, int include_stack_size);

/* Process include directives */
static int
skip_ascii_spaces(char* p, char** out_next) {
    if (!out_next) {
        return -1;
    }
    char* cur = p;
    while (cur && *cur && dsd_ascii_isspace((unsigned char)*cur)) {
        cur++;
    }
    *out_next = cur;
    return 0;
}

/* The include path of @p p, its wrapping quotes removed, whole: -1 when it does not fit @p out_inc_path (issue #1027),
   which is left empty, never a cut path naming another file. */
static int
copy_include_path_value(const char* p, char* out_inc_path, size_t out_inc_path_size) {
    if (!p || !out_inc_path || out_inc_path_size == 0) {
        return -1;
    }
    size_t n = strlen(p);
    const int quoted = n >= 2 && p[0] == '"' && p[n - 1] == '"';
    const size_t path_len = quoted ? n - 2U : n;
    if (path_len >= out_inc_path_size) {
        out_inc_path[0] = '\0';
        return -1;
    }
    DSD_MEMCPY(out_inc_path, quoted ? p + 1 : p, path_len);
    out_inc_path[path_len] = '\0';
    return 0;
}

int
user_config_parse_include_directive_line(char* line, char* out_include_path, size_t out_include_path_size) {
    if (!line || !out_include_path || out_include_path_size == 0) {
        return 0;
    }
    out_include_path[0] = '\0';
    user_config_trim_ascii_whitespace(line);
    if (line[0] == '[') {
        return -1;
    }
    if (line[0] == '\0' || line[0] == '#' || line[0] == ';') {
        return 0;
    }
    user_config_strip_inline_comment(line);
    user_config_trim_ascii_whitespace(line);
    if (line[0] == '\0') {
        return 0;
    }
    if (dsd_strncasecmp(line, "include", 7) != 0) {
        return 0;
    }
    char* p = NULL;
    (void)skip_ascii_spaces(line + 7, &p);
    if (*p != '=') {
        return 0;
    }
    (void)skip_ascii_spaces(p + 1, &p);
    if (copy_include_path_value(p, out_include_path, out_include_path_size) != 0) {
        return USER_CONFIG_INCLUDE_PATH_TOO_LONG;
    }
    return 1;
}

static bool
is_include_path_separator(char c) {
    return c == '/' || c == '\\';
}

static size_t
normalize_include_path_prefix(const std::string& input, std::string& prefix) {
    size_t pos = 0;
#if DSD_PLATFORM_WIN_NATIVE
    if (input.size() >= 2 && dsd_ascii_isalpha((unsigned char)input[0]) && input[1] == ':') {
        prefix.push_back((char)tolower((unsigned char)input[0]));
        prefix.push_back(':');
        pos = 2;
    }
#else
    (void)input;
    (void)prefix;
#endif
    return pos;
}

static size_t
skip_include_path_separators(const std::string& input, size_t pos) {
    while (pos < input.size() && is_include_path_separator(input[pos])) {
        pos++;
    }
    return pos;
}

static void
append_normalized_include_path_component(const std::string& component, bool absolute,
                                         std::vector<std::string>& components) {
#if DSD_PLATFORM_WIN_NATIVE
    std::string folded_component = component;
    std::transform(folded_component.begin(), folded_component.end(), folded_component.begin(),
                   [](char c) { return (char)tolower((unsigned char)c); });
    const std::string& normalized_component = folded_component;
#else
    const std::string& normalized_component = component;
#endif
    if (normalized_component.empty() || normalized_component == ".") {
        return;
    }
    if (normalized_component != "..") {
        components.push_back(normalized_component);
        return;
    }
    if (!components.empty() && components.back() != "..") {
        components.pop_back();
    } else if (!absolute) {
        components.push_back(normalized_component);
    }
}

static std::vector<std::string>
normalize_include_path_components(const std::string& input, size_t pos, bool absolute) {
    std::vector<std::string> components;
    while (pos < input.size()) {
        size_t end = pos;
        while (end < input.size() && !is_include_path_separator(input[end])) {
            end++;
        }
        append_normalized_include_path_component(input.substr(pos, end - pos), absolute, components);
        pos = skip_include_path_separators(input, end);
    }
    return components;
}

static std::string
join_normalized_include_path(const std::string& prefix, bool absolute, const std::vector<std::string>& components) {
    std::string normalized = prefix;
    if (absolute) {
        normalized.push_back('/');
    }
    for (const std::string& component : components) {
        bool append_separator = !normalized.empty() && normalized.back() != '/';
#if DSD_PLATFORM_WIN_NATIVE
        if (!absolute && !prefix.empty() && normalized == prefix) {
            append_separator = false;
        }
#endif
        if (append_separator) {
            normalized.push_back('/');
        }
        normalized += component;
    }
    if (normalized.empty()) {
        return absolute ? "/" : ".";
    }
    return normalized;
}

static std::string
normalize_include_path_identity(const char* path) {
    const std::string input = path ? path : "";
    std::string prefix;
    size_t pos = normalize_include_path_prefix(input, prefix);
    bool absolute = pos < input.size() && is_include_path_separator(input[pos]);
    pos = skip_include_path_separators(input, pos);
    const std::vector<std::string> components = normalize_include_path_components(input, pos, absolute);
    return join_normalized_include_path(prefix, absolute, components);
}

int
user_config_include_stack_contains_path(const char** include_stack, int include_stack_size, const char* path) {
    if (!include_stack || !path || path[0] == '\0') {
        return 0;
    }
    std::string normalized_path = normalize_include_path_identity(path);
    for (int i = 0; i < include_stack_size; i++) {
        if (include_stack[i] && normalize_include_path_identity(include_stack[i]) == normalized_path) {
            return 1;
        }
    }
    return 0;
}

static int
process_nested_includes(const char* inc_path, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                        int include_stack_size) {
    const char* nested_stack[8];
    int nested_stack_size = 0;
    for (int i = 0; i < include_stack_size && i < 7; i++) {
        nested_stack[nested_stack_size++] = include_stack[i];
    }
    nested_stack[nested_stack_size++] = inc_path;
    return process_includes(inc_path, cfg, depth + 1, nested_stack, nested_stack_size);
}

/* An include whose path is longer than its @p path_size buffer (USER_CONFIG_INCLUDE_PATH_TOO_LONG): an invalid include,
   skipped as a missing one is, never opened cut to another file (issue #1027). 1, said with the file and @p line_num,
   when @p parse_rc is one. */
static int
include_path_too_long_skipped(int parse_rc, const char** include_stack, int include_stack_size, int line_num,
                              size_t path_size) {
    if (parse_rc != USER_CONFIG_INCLUDE_PATH_TOO_LONG) {
        return 0;
    }
    LOG_WARN("Config: %s line %d: an include path longer than %zu bytes is skipped\n",
             include_stack_size > 0 ? include_stack[include_stack_size - 1] : "(config)", line_num, path_size - 1U);
    return 1;
}

int
user_config_resolve_include_path(const char* including_path, const char* inc_path, char* out, size_t out_size) {
    if (out == nullptr || out_size < USER_CONFIG_INCLUDE_PATH_SIZE || inc_path == nullptr) {
        errno = EINVAL;
        return -1;
    }
    /* dsd_path_expand_user() says ENAMETOOLONG for an expansion that is empty or fails as well as for one too long
       (issue #1027): tell them apart first, in the room it expands in, so only a path past the limit is said as one. */
    char expanded[2048];
    const int expand_rc = dsd_config_expand_path(inc_path, expanded, sizeof expanded);
    const int empty = expand_rc == 0 && expanded[0] == '\0';
    DSD_SECURE_ZERO(expanded, sizeof expanded);
    if (empty) {
        errno = ENOENT;
        return -1;
    }
    if (expand_rc != 0) {
        /* Too long for that room, or an expansion that fails whatever the room: told apart by the return of one in a
           room far past any path (review round 3), never by reading the failed output. */
        const size_t big_size = 65536U;
        char* big = static_cast<char*>(malloc(big_size));
        const int big_rc = big != nullptr ? dsd_config_expand_path(inc_path, big, big_size) : -1;
        if (big != nullptr) {
            DSD_SECURE_ZERO(big, big_size);
            free(big);
        }
        errno = big == nullptr ? ENOMEM : (big_rc == 0 ? ENAMETOOLONG : EINVAL);
        return -1;
    }
    return dsd_path_resolve_relative_to_file(including_path, inc_path, out, USER_CONFIG_INCLUDE_PATH_SIZE);
}

const char*
user_config_include_unresolved_reason(int err) {
    switch (err) {
        case ENAMETOOLONG: return "it resolves to a path longer than 1023 bytes";
        case ENOENT: return "it expands to an empty path";
        case EINVAL: return "it cannot be expanded";
        default: return strerror(err);
    }
}

/* An include whose path does not resolve (user_config_resolve_include_path()): skipped, said with the including file
   and @p line_num (issue #1027), never silently. */
static void
include_unresolved_skipped(const char** include_stack, int include_stack_size, int line_num) {
    const int err = errno;
    LOG_WARN("Config: %s line %d: an include path that cannot be resolved (%s) is skipped\n",
             include_stack_size > 0 ? include_stack[include_stack_size - 1] : "(config)", line_num,
             user_config_include_unresolved_reason(err));
}

namespace {
/* An include's candidate config, wiped on every exit from its scope, a refusal's early return included: an included
   file can hold a credential (a RadioReference app key, an rdio-scanner key or URL), and a refused or failed include's
   candidate is discarded (review round 2). */
struct include_candidate {
    dsdneoUserConfig cfg;

    explicit include_candidate(const dsdneoUserConfig& from) : cfg(from) {}

    ~include_candidate() { DSD_SECURE_ZERO(&cfg, sizeof cfg); }

    include_candidate(const include_candidate&) = delete;
    include_candidate& operator=(const include_candidate&) = delete;
    include_candidate(include_candidate&&) = delete;
    include_candidate& operator=(include_candidate&&) = delete;
};
} // namespace

/* Apply the include @p inc_path atomically. A missing or invalid one is skipped, and counted
   (dsdneoUserConfig::includes_left_out), without discarding values already composed from earlier includes, and one
   whose open fails is skipped whole, never applied without what it includes (issue #1043); a read error or a refusal in
   one fails the whole load (issue #931), returned. Nested includes keep their precedence below the file that names
   them. */
static int
apply_one_include(const char* inc_path, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                  int include_stack_size) {
    include_candidate held(*cfg);
    dsdneoUserConfig& candidate = held.cfg;
    const int nested_rc = process_nested_includes(inc_path, &candidate, depth, include_stack, include_stack_size);
    const int child_rc = nested_rc == 0 ? user_config_load_no_reset(inc_path, &candidate, 0) : nested_rc;
    if (user_cfg_load_failed_whole(child_rc)) {
        return child_rc;
    }
    if (child_rc == 0) {
        *cfg = candidate;
    } else {
        cfg->includes_left_out = candidate.includes_left_out + 1; /* with those it left out before it failed */
        cfg->includes_unopened = candidate.includes_unopened;
    }
    return 0;
}

static int
process_includes_stream(FILE* fp, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                        int include_stack_size) {
    if (depth > DSD_USER_CONFIG_MAX_INCLUDE_DEPTH) {
        return -1;
    }
    if (!fp) {
        return -1;
    }

    user_config_line_buffer line_buffer;
    char* const line = line_buffer.text;
    int got = 0;
    int line_num = 0;
    int invalid = 0;
    while ((got = user_config_read_line(fp, line, sizeof line_buffer.text, &invalid)) > 0) {
        line_num++;
        char inc_path[USER_CONFIG_INCLUDE_PATH_SIZE];
        int parse_rc = user_config_parse_include_directive_line(line, inc_path, sizeof inc_path);
        if (invalid) { /* ignored whole, a section's header too; the base pass says so */
            /* What is missing of the line may be its "=" or its path, so that the first word has to do. */
            cfg->includes_left_out += dsd_strncasecmp(line, "include", 7) == 0;
            continue;
        }
        if (include_path_too_long_skipped(parse_rc, include_stack, include_stack_size, line_num, sizeof inc_path)) {
            cfg->includes_left_out++;
            continue;
        }
        if (parse_rc < 0) {
            break;
        }
        if (parse_rc == 0) {
            continue;
        }
        char resolved_inc_path[USER_CONFIG_INCLUDE_PATH_SIZE];
        const char* including_path = include_stack_size > 0 ? include_stack[include_stack_size - 1] : NULL;
        if (user_config_resolve_include_path(including_path, inc_path, resolved_inc_path, sizeof resolved_inc_path)
            != 0) {
            cfg->includes_unopened += errno == ENOMEM;
            include_unresolved_skipped(include_stack, include_stack_size, line_num);
            cfg->includes_left_out++;
            continue;
        }
        DSD_SNPRINTF(inc_path, sizeof inc_path, "%s", resolved_inc_path);
        inc_path[sizeof inc_path - 1] = '\0';
        if (user_config_include_stack_contains_path(include_stack, include_stack_size, inc_path)) {
            continue; /* skip circular include */
        }
        if (depth >= DSD_USER_CONFIG_MAX_INCLUDE_DEPTH) {
            cfg->includes_left_out++;
            continue;
        }
        const int include_rc = apply_one_include(inc_path, cfg, depth, include_stack, include_stack_size);
        if (include_rc != 0) {
            return include_rc;
        }
    }

    return got < 0 ? DSD_USER_CONFIG_READ_ERROR : 0;
}

static int
process_includes(const char* path, dsdneoUserConfig* cfg, int depth, const char** include_stack,
                 int include_stack_size) {
    char opened_path[2048];
    errno = 0;
    FILE* fp = dsd_path_fopen_resolved_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        /* The root file is opened here first, at the path as the public loader expanded it, once: one that is not
           there is told apart (DSD_USER_CONFIG_NOT_FOUND), and one that is there but does not open is said
           (DSD_USER_CONFIG_OPEN_FAILED, issue #1043). An include's is skipped by its caller. */
        const int err = errno;
        if (depth != 0) {
            cfg->includes_unopened += include_may_open_later(path, err);
            return -1;
        }
        return (err == ENOENT || err == ENOTDIR) ? DSD_USER_CONFIG_NOT_FOUND : note_root_open_failed(path, err);
    }

    int rc = process_includes_stream(fp, cfg, depth, include_stack, include_stack_size);
    fclose(fp);
    return note_read_error(rc, opened_path);
}

static int
build_target_profile_name(const char* profile_name, char* target_profile, size_t target_profile_size) {
    if (!target_profile || target_profile_size == 0) {
        return 0;
    }
    target_profile[0] = '\0';
    if (!profile_name || profile_name[0] == '\0') {
        return 0;
    }
    /* A name that does not fit a section name whole selects nothing, never a section its first bytes name. */
    const size_t prefixed = strlen("profile.") + strlen(profile_name);
    if (prefixed >= target_profile_size || prefixed >= USER_CONFIG_SECTION_BYTES) {
        return 0;
    }
    DSD_SNPRINTF(target_profile, target_profile_size, "profile.%s", profile_name);
    user_config_lowercase_ascii(target_profile);
    return 1;
}

static void
update_profile_section_state(const char* current_section, const char* target_profile, int* in_target_profile,
                             int* profile_found) {
    if (!in_target_profile || !profile_found || !current_section || !target_profile) {
        return;
    }
    *in_target_profile = (target_profile[0] != '\0' && strcmp(current_section, target_profile) == 0);
    if (*in_target_profile) {
        *profile_found = 1;
    }
}

static int
should_skip_profile_overlay_line(int in_target_profile, const char* current_section, const char* key) {
    if (in_target_profile) {
        return 0;
    }
    if (strncmp(current_section, "profile.", 8) == 0) {
        return 1;
    }
    if (current_section[0] == '\0' && dsd_strcasecmp(key, "include") == 0) {
        return 1;
    }
    return 1;
}

/* A profile pass line: an overlay of the profile loaded is applied, any other line skipped (1 either way); -1 for an
   overlay whose device name is too long, which refuses the whole config (text_value_refuses_config()). */
static int
handle_profile_overlay_key(dsdneoUserConfig* cfg, const char* current_section, int in_target_profile, const char* key,
                           const char* val) {
    if (in_target_profile) {
        char section[64];
        char key_lc[64];
        if (split_profile_key(key, section, key_lc) && text_value_refuses_config(section, key_lc, val)) {
            return -1;
        }
        apply_profile_key(cfg, key, val);
        return 1;
    }
    return should_skip_profile_overlay_line(in_target_profile, current_section, key);
}

/* A line too long to read in the profile loaded (@p in_target_profile) whose key names a Pulse device refuses the whole
   config (dropped_line_refuses_config()); @p line is the part read. */
static int
profile_dropped_line_refuses_config(int in_target_profile, const char* line, size_t line_size) {
    return in_target_profile && dropped_line_refuses_config("", line, line_size, 1);
}

/* Whether the profile @p profile_name asked for was never found. */
static int
profile_missing(const char* profile_name, int profile_found) {
    return profile_name && *profile_name && !profile_found;
}

/* The profile pass's reading of @p line as a section line (see base_section_line(); the base pass warned). */
static int
profile_section_line(const char* line, char* current_section, size_t current_section_size, const char* target_profile,
                     int* section_ignored, int* in_target_profile, int* profile_found) {
    const int section_result = parse_section_header_line(line, current_section, current_section_size);
    if (section_result == -2) {
        *section_ignored = 1; /* its lines are no profile's */
        *in_target_profile = 0;
        return 1;
    }
    if (section_result < 0) {
        return 1;
    }
    if (section_result > 0) {
        *section_ignored = 0;
        update_profile_section_state(current_section, target_profile, in_target_profile, profile_found);
        return 1;
    }
    return *section_ignored;
}

static int
load_config_internal_stream(FILE* fp, const char* profile_name, dsdneoUserConfig* cfg) {
    if (!fp || !cfg) {
        return -1;
    }
    trunk_scan_lists_begin_layer(cfg);

    /* Includes are already processed by dsd_user_config_load_profile() before
     * calling this function. This function only extracts profile overlay keys. */
    const input_scope_guard scope_guard; /* the profile's input.* keys, one section */

    user_config_line_buffer line_buffer;
    char* const line = line_buffer.text;
    char current_section[USER_CONFIG_SECTION_BYTES];
    current_section[0] = '\0';
    int section_ignored = 0; /* under a header whose name is too long */
    char target_profile[64];
    (void)build_target_profile_name(profile_name, target_profile, sizeof target_profile);

    int in_target_profile = 0;
    int profile_found = 0;

    int invalid = 0;
    int got = 0;
    while ((got = user_config_read_line(fp, line, sizeof line_buffer.text, &invalid)) > 0) {
        if (invalid) {
            /* The base pass has said it ignored the line; an overlay of the profile loaded naming a device refuses the
               config. */
            if (profile_dropped_line_refuses_config(in_target_profile, line, sizeof line_buffer.text)) {
                return DSD_USER_CONFIG_DEVICE_NAME_REFUSED;
            }
            continue;
        }
        if (config_line_trim_is_blank(line)) {
            continue;
        }

        if (profile_section_line(line, current_section, sizeof current_section, target_profile, &section_ignored,
                                 &in_target_profile, &profile_found)) {
            continue;
        }

        user_config_strip_inline_comment(line);
        user_config_trim_ascii_whitespace(line);
        if (line[0] == '\0') {
            continue;
        }

        char* key = NULL;
        char* val = NULL;
        if (!parse_key_value_fields(line, &key, &val)) {
            continue;
        }
        if (handle_profile_overlay_key(cfg, current_section, in_target_profile, key, val) < 0) {
            return DSD_USER_CONFIG_DEVICE_NAME_REFUSED;
        }
    }
    if (got < 0) {
        return DSD_USER_CONFIG_READ_ERROR;
    }
    input_scope_end(cfg);

    /* A profile asked for and not in the file read to its end (issue #1043): never an open failure. */
    if (profile_missing(profile_name, profile_found)) {
        return DSD_USER_CONFIG_PROFILE_NOT_FOUND;
    }

    return 0;
}

static int
load_config_internal(const char* path, const char* profile_name, dsdneoUserConfig* cfg, int depth,
                     const char** include_stack, int include_stack_size) {
    (void)depth;
    (void)include_stack;
    (void)include_stack_size;

    if (!path || !cfg) {
        return -1;
    }

    char opened_path[2048];
    errno = 0;
    FILE* fp = dsd_path_fopen_resolved_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        return note_root_open_failed(path, errno); /* the root, gone since its first two opens */
    }

    int rc = load_config_internal_stream(fp, profile_name, cfg);
    fclose(fp);
    return note_read_error(rc, opened_path);
}

int
dsd_user_config_load_profile(const char* path, const char* profile_name, dsdneoUserConfig* cfg) {
    if (!cfg) {
        return -1;
    }

    /* Reset config once at start */
    user_cfg_reset(cfg);
    char root_path[2048];
    if (dsd_path_expand_user(path, root_path, sizeof root_path) != 0) {
        return -1;
    }

    /* Process includes first (they provide base values that can be overridden); a read error or a refused device name
       in any file fails the load, and nothing of it is used. */
    const char* stack[1] = {root_path};
    const int includes_rc = process_includes(root_path, cfg, 0, stack, 1);
    if (includes_rc != 0) {
        return finish_public_load(includes_rc, cfg); /* the root did not open or read: never opened again */
    }

    /* Now load the main config (which overrides included values) */
    int rc = user_config_load_no_reset(root_path, cfg, 1);
    if (rc != 0 || !profile_name || !*profile_name) {
        return finish_public_load(rc, cfg);
    }

    /* Now overlay profile settings */
    return finish_public_load(load_config_internal(root_path, profile_name, cfg, 0, stack, 1), cfg);
}

int
dsd_user_config_load_whole(const char* path, const char* profile_name, dsdneoUserConfig* cfg) {
    if (!cfg) {
        return -1;
    }
    int rc = dsd_user_config_load_profile(path, profile_name, cfg);
    if (rc == 0 && cfg->includes_left_out != 0) {
        rc = DSD_USER_CONFIG_INCLUDES_LEFT_OUT;
    } else if (rc == 0 && dsd_user_config_if_keys_refused_key(cfg) != nullptr) {
        rc = DSD_USER_CONFIG_IF_KEYS_REFUSED;
    }
    if (rc != 0) {
        DSD_SECURE_ZERO(cfg, sizeof *cfg); /* it can hold a key */
        user_cfg_reset(cfg);
    }
    return rc;
}

const char*
dsd_user_config_load_failure(int rc) {
    switch (rc) {
        case DSD_USER_CONFIG_NOT_FOUND: return "the file is not there";
        case DSD_USER_CONFIG_OPEN_FAILED: return "the file cannot be opened";
        case DSD_USER_CONFIG_READ_ERROR: return "a file of it cannot be read to its end";
        case DSD_USER_CONFIG_VERSION_UNSUPPORTED: return "its version is not 1";
        case DSD_USER_CONFIG_PROFILE_NOT_FOUND: return "it has no such profile";
        case DSD_USER_CONFIG_DEVICE_NAME_REFUSED: return "a text in it is too long or cannot be used";
        case DSD_USER_CONFIG_INCLUDES_LEFT_OUT: return "a file that it includes cannot be used";
        case DSD_USER_CONFIG_IF_KEYS_REFUSED: return "an if_ key in it needs source = \"ifaudio\" in the same section";
        default: return "its path cannot be used";
    }
}

static int
extract_profile_section_name(char* line, const char** out_profile_name) {
    if (!line || !out_profile_name) {
        return 0;
    }
    user_config_trim_ascii_whitespace(line);
    if (line[0] != '[') {
        return 0;
    }
    char* end = strchr(line, ']');
    if (!end) {
        return 0;
    }
    /* Read as the loader reads a header (user_config_parse_section_header()): trimmed, and none when its name is too
       long, so a listed name is one that loads. The name keeps its case. */
    if (user_config_parse_section_header(line, nullptr, 0U, 0) != 1) {
        return 0;
    }
    *end = '\0';
    char* section = line + 1;
    user_config_trim_ascii_whitespace(section);
    char prefix[9];
    DSD_SNPRINTF(prefix, sizeof prefix, "%.8s", section);
    user_config_lowercase_ascii(prefix); /* ASCII whatever the locale, as the loader reads headers (issue #1042) */
    if (strcmp(prefix, "profile.") != 0) {
        return 0;
    }
    const char* profile_name = section + 8;
    if (profile_name[0] == '\0') {
        return 0;
    }
    *out_profile_name = profile_name;
    return 1;
}

static int
append_profile_name_to_buffer(const char* profile_name, const char** names, int* count, int max_names, char* names_buf,
                              size_t names_buf_size, size_t* buf_used) {
    if (!profile_name || !names || !count || !names_buf || !buf_used || *count >= max_names) {
        return 0;
    }
    size_t name_len = strlen(profile_name);
    if (*buf_used + name_len + 1 > names_buf_size) {
        return 0;
    }
    names[*count] = names_buf + *buf_used;
    DSD_MEMCPY(names_buf + *buf_used, profile_name, name_len + 1);
    *buf_used += name_len + 1;
    (*count)++;
    return 1;
}

/* Whether @p a and @p b are one profile name to the loader, which folds ASCII letters only, whatever the locale. */
static int
profile_names_fold_equal(const char* a, const char* b) {
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        const char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
        const char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
        if (ca != cb) {
            return 0;
        }
    }
    return *a == *b;
}

/* Whether @p name folds to one of the @p count names listed. */
static int
profile_name_listed(const char* name, const char* const* names, int count) {
    for (int i = 0; i < count; i++) {
        if (profile_names_fold_equal(name, names[i])) {
            return 1;
        }
    }
    return 0;
}

namespace {
/* What a profile list holds while its stream is read. */
struct profile_list_state {
    const char** names;
    int count;
    int max_names;
    char* names_buf;
    size_t names_buf_size;
    size_t buf_used;
    int omitted;
    int overflow;
};
} // namespace

/* Take the section @p profile_name into @p st (issue #1043): a name a listed one folds to is that profile again (the
   loader applies every section of it), neither listed nor counted twice; past the list, a section is counted whatever
   its name, as nothing holds the names seen there. */
static void
profile_list_take(profile_list_state* st, const char* profile_name) {
    if (profile_name_listed(profile_name, st->names, st->count)) {
        return;
    }
    if (!append_profile_name_to_buffer(profile_name, st->names, &st->count, st->max_names, st->names_buf,
                                       st->names_buf_size, &st->buf_used)) {
        st->overflow |= st->omitted == INT_MAX;
        st->omitted += st->omitted < INT_MAX ? 1 : 0;
    }
}

int
dsd_user_config_list_profiles_stream(FILE* stream, const char** names, char* names_buf, size_t names_buf_size,
                                     int max_names, int* out_omitted) {
    if (out_omitted != NULL) {
        *out_omitted = 0;
    }
    if (!stream || !names || !names_buf || names_buf_size == 0 || max_names <= 0) {
        return -1;
    }

    if (seek_config_stream_to_start(stream) != 0) {
        return -1;
    }

    profile_list_state st = {names, 0, max_names, names_buf, names_buf_size, 0U, 0, 0};
    user_config_line_buffer line_buffer;
    char* const line = line_buffer.text;

    /* Read to the end even once the output is full: a read error after it still fails the list (issue #931), and the
       sections past it are counted (issue #1043). */
    int got = 0;
    while ((got = user_config_read_line(stream, line, sizeof line_buffer.text, NULL)) > 0) {
        const char* profile_name = NULL;
        if (extract_profile_section_name(line, &profile_name)) {
            profile_list_take(&st, profile_name);
        }
    }

    if (got < 0 || st.overflow) {
        return -1; /* a read error lists nothing, nor does a count that does not fit */
    }
    if (out_omitted != NULL) {
        *out_omitted = st.omitted;
    }
    return st.count;
}

int
dsd_user_config_list_profiles(const char* path, const char** names, char* names_buf, size_t names_buf_size,
                              int max_names, int* out_omitted) {
    if (out_omitted != NULL) {
        *out_omitted = 0;
    }
    if (!path || !names || !names_buf || names_buf_size == 0 || max_names <= 0) {
        return -1;
    }

    char opened_path[2048];
    FILE* fp = dsd_path_fopen_user_read_file(path, opened_path, sizeof opened_path);
    if (!fp) {
        return -1;
    }

    int count = dsd_user_config_list_profiles_stream(fp, names, names_buf, names_buf_size, max_names, out_omitted);
    fclose(fp);
    if (count < 0) {
        LOG_WARN("Config: a read error in %s; no profiles listed\n", opened_path);
    }
    return count;
}
