// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1027 D7: what a save writes, a load reads back. Part of RUNTIME_CONFIG_USER (config_round_trip_tests()).
 */

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/types.h>
#include <vector>
#include "config_round_trip_tests.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/posix_compat.h"
#include "test_env.h"
#include "test_support.h"

namespace {

/* A new empty temp file's path in @p path; 1 on failure. */
int
rt_temp_path(char* path, size_t size) {
    const int fd = dsd_test_mkstemp(path, size, "dsdneo_config_round_trip");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    (void)dsd_close(fd);
    return 0;
}

/* @p text written to a new temp file, its path in @p path; 1 on failure, said. */
int
rt_write_temp(const std::string& text, char* path, size_t size) {
    const int fd = dsd_test_mkstemp(path, size, "dsdneo_config_round_trip");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    const ssize_t wrote = dsd_write(fd, text.data(), text.size());
    (void)dsd_close(fd);
    if (wrote < 0 || (size_t)wrote != text.size()) {
        DSD_FPRINTF(stderr, "FAIL: writing %s failed\n", path);
        (void)remove(path);
        return 1;
    }
    return 0;
}

/* The file at @p path, whole; "" when it cannot be read. */
std::string
rt_file_text(const char* path) {
    std::string text;
    FILE* in = dsd_fopen_existing_regular_file(path, "rb");
    if (in == nullptr) {
        return text;
    }
    char buf[4096];
    size_t got = 0U;
    while ((got = fread(buf, 1U, sizeof buf, in)) > 0U) {
        text.append(buf, got);
    }
    fclose(in);
    return text;
}

/* What dsd_user_config_render_ini() writes for @p cfg, through a project temp file (tmpfile() can fail on Windows,
   in the drive root); a temp file that cannot be made is said, and gives "". */
std::string
rt_render(const dsdneoUserConfig* cfg) {
    std::string text;
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_config_render");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for a render: %s\n", strerror(errno));
        return text;
    }
    FILE* tmp = dsd_test_fdopen(fd, "w+b");
    if (tmp == nullptr) {
        DSD_FPRINTF(stderr, "FAIL: opening the render's temp file failed: %s\n", strerror(errno));
        (void)dsd_close(fd);
        (void)remove(path);
        return text;
    }
    dsd_user_config_render_ini(cfg, tmp);
    if (fseek(tmp, 0L, SEEK_SET) == 0) {
        char buf[4096];
        size_t got = 0U;
        while ((got = fread(buf, 1U, sizeof buf, tmp)) > 0U) {
            text.append(buf, got);
        }
    }
    fclose(tmp);
    (void)remove(path);
    return text;
}

/* How many times @p needle occurs in @p haystack. */
size_t
rt_count(const std::string& haystack, const std::string& needle) {
    size_t n = 0U;
    for (size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size())) {
        n++;
    }
    return n;
}

/* @p cfg saved to a new temp file and loaded back into @p back; the save's rc in @p save_rc. 1 on a harness failure. */
int
rt_save_and_reload(const dsdneoUserConfig* cfg, dsdneoUserConfig* back, int* save_rc) {
    char path[DSD_TEST_PATH_MAX];
    if (rt_temp_path(path, sizeof path) != 0) {
        return 1;
    }
    *save_rc = dsd_user_config_save_atomic(path, cfg);
    dsd_user_config_init(back);
    const int load_rc = *save_rc == 0 ? dsd_user_config_load(path, back) : 0;
    (void)remove(path);
    return load_rc != 0 ? 1 : 0;
}

/* A raw I/Q stream [input] of @p source (iqtcp, iqudp), as the API's config_apply builds one key by key. */
void
rt_iq_stream_input(dsdneoUserConfig* cfg, const char* source = "iqtcp") {
    dsd_user_config_init(cfg);
    (void)dsd_user_config_apply_section(cfg, "input");
    (void)dsd_user_config_apply_key(cfg, "input", "source", source);
    (void)dsd_user_config_apply_key(cfg, "input", "iq_host", "127.0.0.1");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_port", "1234");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_rate", "240000");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_format", "cs16");
}

/* A decoder fixture on the heap, never static (dsd_opts and dsd_state are large): zeroed, and freed with the state's
   extensions when it goes. */
struct rt_session {
    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));

    rt_session() = default;

    ~rt_session() {
        if (state != nullptr) {
            dsd_state_ext_free_all(state);
        }
        free(opts);
        free(state);
    }

    rt_session(const rt_session&) = delete;
    rt_session& operator=(const rt_session&) = delete;
    rt_session(rt_session&&) = delete;
    rt_session& operator=(rt_session&&) = delete;

    bool
    ok() const {
        return opts != nullptr && state != nullptr;
    }
};

dsdneoUserConfig*
rt_new_config(void) {
    return static_cast<dsdneoUserConfig*>(calloc(1, sizeof(dsdneoUserConfig)));
}

/*
 * Issue #1027 item 4: digital_resample is written by the policy it runs. `off"#` runs as auto; it was saved as
 * `"off"#"`, which reloads as off. The save now writes the effective name ("auto"), which reloads as the policy that
 * ran; a policy named in another case saves in its canonical spelling.
 */
int
test_digital_resample_saves_its_effective_name(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || back == nullptr) {
        free(cfg);
        free(back);
        return 1;
    }
    int rc = 0;

    static const struct {
        const char* value;
        int mode;
        const char* line;
    } cases[] = {
        {"off\"#", 0, "digital_resample = \"auto\"\n"},
        {"OFF", 2, "digital_resample = \"off\"\n"},
        {"On", 1, "digital_resample = \"on\"\n"},
        {"bogus;x", 0, "digital_resample = \"auto\"\n"},
    };

    for (const auto& c : cases) {
        rt_iq_stream_input(cfg);
        (void)dsd_user_config_apply_key(cfg, "input", "digital_resample", c.value);
        const std::string text = rt_render(cfg);
        int save_rc = -1;
        if (rt_save_and_reload(cfg, back, &save_rc) != 0 || save_rc != 0) {
            DSD_FPRINTF(stderr, "FAIL: digital_resample '%s': save rc %d\n", c.value, save_rc);
            rc |= 1;
            continue;
        }
        if (rt_count(text, c.line) != 1U || rt_count(text, "digital_resample") != 1U
            || dsd_user_config_digital_resample_after(cfg, -1) != c.mode
            || dsd_user_config_digital_resample_after(back, -1) != c.mode) {
            DSD_FPRINTF(stderr, "FAIL: digital_resample '%s' runs %d, reloads %d; rendered:\n%s\n", c.value,
                        dsd_user_config_digital_resample_after(cfg, -1),
                        dsd_user_config_digital_resample_after(back, -1), text.c_str());
            rc |= 1;
        }
    }
    free(cfg);
    free(back);
    return rc;
}

/*
 * Issue #1027 B28: `digital_resample = ""` is the documented reset to auto, which the loader holds as "auto";
 * --validate-config refused it (`Invalid value (allowed: auto|on|off)`), in the base config and in a profile. It now
 * validates, as the loader takes it; an unknown name is still an error.
 */
int
test_validate_accepts_an_empty_digital_resample(void) {
    static const struct {
        const char* ini;
        int valid;
    } cases[] = {
        {"[input]\ndigital_resample = \"\"\n", 1},
        {"[input]\nsource = \"pulse\"\n\n[profile.p]\ninput.digital_resample = \"\"\n", 1},
        {"[input]\ndigital_resample = \"sometimes\"\n", 0},
        {"[input]\nsource = \"pulse\"\n\n[profile.p]\ninput.digital_resample = \"sometimes\"\n", 0},
    };

    int rc = 0;
    for (const auto& c : cases) {
        char path[DSD_TEST_PATH_MAX];
        if (rt_write_temp(c.ini, path, sizeof path) != 0) {
            rc |= 1;
            continue;
        }
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof diags);
        const int validate_rc = dsd_user_config_validate(path, &diags);
        bool named = false;
        for (int d = 0; d < diags.count; d++) {
            named = named
                    || (diags.items[d].level == DSDCFG_DIAG_ERROR
                        && strstr(diags.items[d].key, "digital_resample") != nullptr);
        }
        dsdcfg_diags_free(&diags);
        (void)remove(path);
        if ((validate_rc == 0) != (c.valid != 0) || named == (c.valid != 0)) {
            DSD_FPRINTF(stderr, "FAIL: --validate-config of:\n%s: rc %d, an error on digital_resample %d\n", c.ini,
                        validate_rc, named ? 1 : 0);
            rc |= 1;
        }
    }
    return rc;
}

/*
 * Issue #1027 review round 3: every [input] a save writes names its digital_resample, auto included, so an omitted key
 * never carries a meaning: a C caller's [input] naming none writes `"auto"`, as it runs at the start.
 */
int
test_digital_resample_always_named(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    if (cfg == nullptr) {
        return 1;
    }
    dsd_user_config_init(cfg);
    (void)dsd_user_config_apply_section(cfg, "input");
    (void)dsd_user_config_apply_key(cfg, "input", "input_warn_db", "-30");
    const std::string text = rt_render(cfg);
    free(cfg);
    if (rt_count(text, "digital_resample = \"auto\"\n") != 1U || rt_count(text, "digital_resample") != 1U) {
        DSD_FPRINTF(stderr, "FAIL: an [input] naming no digital_resample renders:\n%s\n", text.c_str());
        return 1;
    }
    return 0;
}

/*
 * Issue #1027 B4: every [input] applies its digital_resample, whatever its source (apply_input_config()), so every
 * [input] saves it, once: a sourceless one (a replay's retained [input]) and a PCM one dropped it, and the next start
 * of the save ran auto.
 */
int
test_digital_resample_saved_for_every_source(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || back == nullptr) {
        free(cfg);
        free(back);
        return 1;
    }

    static const struct {
        const char* source; /* nullptr: none named */
        const char* key;
        const char* value;
    } cases[] = {
        {nullptr, "input_warn_db", "-30"},      {"file", "file_path", "a.wav"},
        {"pulse", "pulse_source", "mic"},       {"tcp", "tcp_host", "127.0.0.1"},
        {"udp", "udp_addr", "127.0.0.1"},       {"rtl", "rtl_freq", "851375000"},
        {"rtltcp", "rtltcp_host", "127.0.0.1"}, {"soapy", "soapy_args", "driver=rtlsdr"},
        {"airspy", "rtl_freq", "851375000"},    {"iqtcp", "iq_host", "127.0.0.1"},
        {"iqudp", "iq_host", "127.0.0.1"},      {"ifaudio", "if_freq", "851375000"},
    };

    int rc = 0;
    for (const auto& c : cases) {
        dsd_user_config_init(cfg);
        (void)dsd_user_config_apply_section(cfg, "input");
        if (c.source != nullptr) {
            (void)dsd_user_config_apply_key(cfg, "input", "source", c.source);
        }
        (void)dsd_user_config_apply_key(cfg, "input", c.key, c.value);
        if (c.source != nullptr && strncmp(c.source, "iq", 2) == 0) {
            rt_iq_stream_input(cfg, c.source);
        }
        (void)dsd_user_config_apply_key(cfg, "input", "digital_resample", "off");
        const std::string text = rt_render(cfg);
        int save_rc = -1;
        const int harness = rt_save_and_reload(cfg, back, &save_rc);
        if (harness != 0 || save_rc != 0 || rt_count(text, "digital_resample = \"off\"\n") != 1U
            || rt_count(text, "digital_resample") != 1U || dsd_user_config_digital_resample_after(back, -1) != 2) {
            DSD_FPRINTF(stderr, "FAIL: digital_resample off under source %s: save rc %d, reloads %d; rendered:\n%s\n",
                        c.source ? c.source : "(none)", save_rc, dsd_user_config_digital_resample_after(back, -1),
                        text.c_str());
            rc |= 1;
        }
    }
    free(cfg);
    free(back);
    return rc;
}

/*
 * Issue #1027 B4: a session on a PCM input saves the digital resample policy it holds (a config with a Pulse or file
 * [input] and `digital_resample = "off"`, which a later radio row runs): its snapshot dropped it. Auto saves none.
 */
int
test_pcm_snapshot_keeps_digital_resample(void) {
    rt_session session;
    if (!session.ok()) {
        return 1;
    }
    dsd_opts& opts = *session.opts;
    dsd_state& state = *session.state;
    dsdneoUserConfig* snap = rt_new_config();
    if (snap == nullptr) {
        return 1;
    }
    static const char* inputs[] = {"pulse", "pulse:mic", "capture.wav", "udp:127.0.0.1:7355", "tcp:127.0.0.1:7355",
                                   "tcp",   "udp"};
    int rc = 0;
    for (const char* input : inputs) {
        for (int mode = 0; mode <= 2; mode++) {
            DSD_MEMSET(&opts, 0, sizeof opts);
            DSD_MEMSET(&state, 0, sizeof state);
            DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", input);
            opts.digital_resample_mode = mode;
            dsd_snapshot_opts_to_user_config(&opts, &state, snap);
            const std::string text = rt_render(snap);
            static const char* const k_want[] = {"digital_resample = \"auto\"\n", "digital_resample = \"on\"\n",
                                                 "digital_resample = \"off\"\n"};
            const size_t lines = rt_count(text, "digital_resample");
            if (!snap->has_input || lines != 1U || rt_count(text, k_want[mode]) != 1U) {
                DSD_FPRINTF(stderr, "FAIL: %s snapshot at digital_resample mode %d; rendered:\n%s\n", input, mode,
                            text.c_str());
                rc |= 1;
            }
            dsd_state_ext_free_all(&state);
        }
    }
    free(snap);
    return rc;
}

/*
 * Issue #1027 B28 and review round 2: a replay's retained [input] holds the policy the replay runs. A patch naming it
 * empty (reset to auto) resets it: the merge could not tell the empty value from an omitted key, so the save kept off.
 * A live patch whose [input] names only input_warn_db keeps the running policy (apply_input_config()), and the retained
 * [input] keeps it too. A patch naming off keeps off. The source and endpoint stay.
 */
int
test_retained_digital_resample_follows_what_runs(void) {
    rt_session session;
    if (!session.ok()) {
        return 1;
    }
    dsd_state& state = *session.state;
    dsdneoUserConfig* retained = rt_new_config();
    dsdneoUserConfig* patch = rt_new_config();
    dsdneoUserConfig* held = rt_new_config();
    if (retained == nullptr || patch == nullptr || held == nullptr) {
        free(retained);
        free(patch);
        free(held);
        return 1;
    }

    static const struct {
        const char* label;
        const char* key;
        const char* value;
        int runs;
    } cases[] = {
        {"reset to empty", "digital_resample", "", 0},
        {"beside input_warn_db", "input_warn_db", "-30", 2},
        {"named off", "digital_resample", "off", 2},
    };

    int rc = 0;
    for (const auto& c : cases) {
        DSD_MEMSET(&state, 0, sizeof state);
        rt_iq_stream_input(retained);
        (void)dsd_user_config_apply_key(retained, "input", "digital_resample", "off");
        rc |= dsd_user_config_retain_input(&state, retained) != 0 ? 1 : 0;
        dsd_user_config_init(patch);
        (void)dsd_user_config_apply_section(patch, "input");
        (void)dsd_user_config_apply_key(patch, "input", c.key, c.value);
        /* The reset names auto, so the merge takes it; a patch that names another key names no policy. */
        const std::string patch_text = rt_render(patch);
        const bool reset = strcmp(c.key, "digital_resample") == 0 && c.value[0] == '\0';
        const bool unnamed = strcmp(c.key, "digital_resample") != 0;
        if ((reset
             && (strcmp(patch->digital_resample, "auto") != 0
                 || rt_count(patch_text, "digital_resample = \"auto\"\n") != 1U
                 || rt_count(patch_text, "digital_resample") != 1U))
            || (unnamed
                && (patch->digital_resample[0] != '\0'
                    || rt_count(patch_text, "digital_resample = \"auto\"\n") != 1U))) {
            DSD_FPRINTF(stderr, "FAIL: retained digital_resample %s: the patch holds \"%.8s\"; rendered:\n%s\n",
                        c.label, patch->digital_resample, patch_text.c_str());
            rc |= 1;
        }
        const int runs = dsd_user_config_digital_resample_after(patch, 2); /* the replay runs off */
        rc |= dsd_user_config_merge_retained_input(&state, patch) != 0 ? 1 : 0;
        DSD_MEMSET(held, 0, sizeof *held);
        const int got = dsd_user_config_retained_input(&state, held);
        const int saves = dsd_user_config_digital_resample_after(held, -1);
        if (!got || runs != c.runs || saves != c.runs || held->input_source != DSDCFG_INPUT_IQTCP
            || strcmp(held->iq_host, "127.0.0.1") != 0) {
            DSD_FPRINTF(stderr, "FAIL: retained digital_resample %s: runs %d, the save holds %d, want %d\n", c.label,
                        runs, saves, c.runs);
            rc |= 1;
        }
        dsd_state_ext_free_all(&state);
    }
    free(retained);
    free(patch);
    free(held);
    return rc;
}

/* A quoted text key of the writer, the source whose [input] writes it (nullptr: its own section's), and whether its
   value goes in through the API (0: a C caller's field, set directly, as rtl_serial's raw serial). */
struct rt_text_key {
    const char* section;
    const char* key;
    const char* source;
    int path;
};

const rt_text_key k_rt_text_keys[] = {
    {"input", "pulse_source", "pulse", 0},
    {"input", "rtl_serial", "rtl", 0},
    {"input", "rtl_serial", "airspy", 0},
    {"input", "rtl_freq", "rtl", 0},
    {"input", "rtl_freq", "rtltcp", 0},
    {"input", "rtl_freq", "soapy", 0},
    {"input", "rtl_freq", "airspy", 0},
    {"input", "rtltcp_host", "rtltcp", 0},
    {"input", "soapy_args", "soapy", 0},
    {"input", "soapy_profile", "soapy", 0},
    {"input", "soapy_stream_format", "soapy", 0},
    {"input", "soapy_antenna", "soapy", 0},
    {"input", "soapy_clock", "soapy", 0},
    {"input", "soapy_settings", "soapy", 0},
    {"input", "soapy_gains", "soapy", 0},
    {"input", "file_path", "file", 1},
    {"input", "tcp_host", "tcp", 0},
    {"input", "udp_addr", "udp", 0},
    {"input", "iq_host", "iqtcp", 0},
    {"input", "iq_rate", "iqtcp", 0},
    {"input", "iq_format", "iqtcp", 0},
    {"input", "iq_freq", "iqtcp", 0},
    {"input", "if_device", "ifaudio", 0},
    {"input", "if_freq", "ifaudio", 0},
    {"output", "pulse_sink", nullptr, 0},
    {"mode", "dmr_lrrp_ports", nullptr, 0},
    {"mode", "dmr_udp_comp_ports", nullptr, 0},
    {"trunking", "chan_csv", nullptr, 1},
    {"trunking", "group_csv", nullptr, 1},
    {"trunking", "p25_bandplan_csv", nullptr, 1},
    {"trunking", "src_csv", nullptr, 1},
    {"radioreference", "username", nullptr, 0},
    {"radioreference", "app_key", nullptr, 0},
    {"trunk_scan", "targets_csv", nullptr, 1},
    {"trunk_scan", "targets_csv_2", nullptr, 1},
    {"trunk_scan", "targets_csv_3", nullptr, 1},
    {"trunk_scan", "targets_csv_4", nullptr, 1},
    {"trunk_scan", "targets_csv_5", nullptr, 1},
    {"trunk_scan", "targets_csv_6", nullptr, 1},
    {"trunk_scan", "targets_csv_7", nullptr, 1},
    {"trunk_scan", "targets_csv_8", nullptr, 1},
    {"logging", "event_log", nullptr, 1},
    {"logging", "frame_log", nullptr, 1},
    {"logging", "p25_sm_log", nullptr, 1},
    {"recording", "per_call_wav_dir", nullptr, 1},
    {"recording", "static_wav", nullptr, 1},
    {"recording", "raw_wav", nullptr, 1},
    {"recording", "rdio_api_url", nullptr, 0},
    {"recording", "rdio_api_key", nullptr, 0},
};

/* The field the key fills, for a C caller's value (rtl_serial) and a path no load gives (one the loader would expand);
   nullptr for a key with no such field. */
char*
rt_text_key_field(dsdneoUserConfig* cfg, const rt_text_key& k, size_t* size) {
    struct field {
        const char* key;
        char* at;
        size_t size;
    };

    const field fields[] = {
        {"rtl_serial", cfg->rtl_serial, sizeof cfg->rtl_serial},
        {"file_path", cfg->file_path, sizeof cfg->file_path},
        {"chan_csv", cfg->trunk_chan_csv, sizeof cfg->trunk_chan_csv},
        {"group_csv", cfg->trunk_group_csv, sizeof cfg->trunk_group_csv},
        {"p25_bandplan_csv", cfg->trunk_p25_bandplan_csv, sizeof cfg->trunk_p25_bandplan_csv},
        {"src_csv", cfg->trunk_src_csv, sizeof cfg->trunk_src_csv},
        {"event_log", cfg->event_log, sizeof cfg->event_log},
        {"frame_log", cfg->frame_log, sizeof cfg->frame_log},
        {"p25_sm_log", cfg->p25_sm_log, sizeof cfg->p25_sm_log},
        {"per_call_wav_dir", cfg->per_call_wav_dir, sizeof cfg->per_call_wav_dir},
        {"static_wav", cfg->static_wav_path, sizeof cfg->static_wav_path},
        {"raw_wav", cfg->raw_wav_path, sizeof cfg->raw_wav_path},
    };
    for (const field& f : fields) {
        if (strcmp(f.key, k.key) == 0) {
            *size = f.size;
            return f.at;
        }
    }
    if (strncmp(k.key, "targets_csv", 11) == 0) {
        const int list = k.key[11] == '_' ? k.key[12] - '1' : 0;
        *size = sizeof cfg->trunk_scan_lists[list].path;
        return cfg->trunk_scan_lists[list].path;
    }
    return nullptr;
}

const char k_rt_before[] = "[input]\nsource = \"pulse\"\n\n[profile.kept]\ninput.pulse_source = \"Kept\"\n";
const char k_rt_poison[] = "x\"#y";

/* The text of @p k's [input] endpoint field the inactive control could overwrite (file_path, udp_addr), else the
   poison itself (a field the control leaves alone). */
std::string
rt_text_key_field_text(const dsdneoUserConfig* cfg, const rt_text_key& k) {
    if (strcmp(k.key, "file_path") == 0) {
        return cfg->file_path;
    }
    if (strcmp(k.key, "udp_addr") == 0) {
        return cfg->udp_addr;
    }
    return k_rt_poison;
}

/* The list number of a targets_csv key (1 for targets_csv), 0 for another key. */
int
rt_list_number(const char* key) {
    if (strncmp(key, "targets_csv", 11) != 0) {
        return 0;
    }
    return key[11] == '_' ? key[12] - '0' : 1;
}

/* A config whose section of @p k is present and active, with @p k at @p value (the earlier lists of a numbered
   targets_csv named, so it is in the span the writer writes). */
void
rt_text_key_config(dsdneoUserConfig* cfg, const rt_text_key& k, const char* value) {
    dsd_user_config_init(cfg);
    (void)dsd_user_config_apply_section(cfg, k.section);
    if (k.source != nullptr) {
        (void)dsd_user_config_apply_key(cfg, "input", "source", k.source);
    }
    const int list = rt_list_number(k.key);
    for (int i = 1; i < list; i++) {
        char key[32];
        char path[32];
        DSD_SNPRINTF(key, sizeof key, i == 1 ? "targets_csv" : "targets_csv_%d", i);
        DSD_SNPRINTF(path, sizeof path, "/lists/list%d.csv", i);
        (void)dsd_user_config_apply_key(cfg, "trunk_scan", key, path);
    }
    if (strcmp(k.key, "rtl_serial") == 0) {
        DSD_SNPRINTF(cfg->rtl_serial, sizeof cfg->rtl_serial, "%s", value);
        cfg->rtl_serial_is_set = 1;
    } else {
        (void)dsd_user_config_apply_key(cfg, k.section, k.key, value);
    }
    if (strcmp(k.key, "static_wav") == 0) {
        (void)dsd_user_config_apply_key(cfg, "recording", "per_call_wav", "false");
    }
}

/* Whether @p text holds a line `<key> = ` (whole key, at a line start). */
bool
rt_has_key_line(const std::string& text, const char* key) {
    const std::string line = std::string(key) + " = ";
    return text.compare(0, line.size(), line) == 0 || text.find("\n" + line) != std::string::npos;
}

/* One quoted key at @p value: its save refused naming it, the file (with a profile) byte for byte as it was; the raw
   render leaving it out, saying so; no log line holding the value. 0 when all hold. */
int
rt_expect_refused(const rt_text_key& k, const char* value, dsdneoUserConfig* cfg, const char* label) {
    char path[DSD_TEST_PATH_MAX];
    if (rt_write_temp(k_rt_before, path, sizeof path) != 0) {
        return 1;
    }
    config_user_test_log_clear();
    const int save_rc = dsd_user_config_save_atomic(path, cfg);
    const std::string saved_log = config_user_test_log();
    const std::string after = rt_file_text(path);
    (void)remove(path);
    config_user_test_log_clear();
    const std::string text = rt_render(cfg);
    const std::string render_log = config_user_test_log();
    const std::string named = std::string(" ") + k.key + " ";
    int rc = 0;
    if (save_rc == 0 || after != k_rt_before || saved_log.find(named) == std::string::npos) {
        DSD_FPRINTF(stderr, "FAIL: %s %s (source %s): save rc %d, file %s, key %snamed\n", label, k.key,
                    k.source ? k.source : "-", save_rc, after == k_rt_before ? "kept" : "changed",
                    saved_log.find(named) == std::string::npos ? "not " : "");
        rc = 1;
    }
    if (rt_has_key_line(text, k.key) || render_log.find(named) == std::string::npos) {
        DSD_FPRINTF(stderr, "FAIL: %s %s (source %s): the render %s it, %s\n", label, k.key, k.source ? k.source : "-",
                    rt_has_key_line(text, k.key) ? "wrote" : "left out",
                    render_log.find(named) == std::string::npos ? "silently" : "saying so");
        rc = 1;
    }
    /* "~" alone is in the reason the log gives. */
    if (strcmp(value, "~") != 0
        && (saved_log.find(value) != std::string::npos || render_log.find(value) != std::string::npos)) {
        DSD_FPRINTF(stderr, "FAIL: %s %s: a log line holds the value\n", label, k.key);
        rc = 1;
    }
    return rc;
}

/*
 * Issue #1027 B5: every quoted text key the writer emits is written only when the loader reads its line back as the
 * value: `x"#y` puts the '#' outside quotes on the written line, so it reloaded as `x`. Its save is refused naming the
 * key, the file (and its profile sections, issue #1042) byte for byte as it was, and the raw render (--print-config,
 * apart from bootstrap's credential redaction) leaves the key out, saying so; neither logs the value (an app key or an
 * rdio-scanner key is a credential). Controls: `x#y` (a '#' the quotes keep) saves and reloads, and the same `x"#y`
 * where the writer does not write it (another source, the section absent) saves.
 */
int
test_quoted_text_keys_read_back(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || back == nullptr) {
        free(cfg);
        free(back);
        return 1;
    }
    int rc = 0;
    for (const rt_text_key& k : k_rt_text_keys) {
        rt_text_key_config(cfg, k, k_rt_poison);
        rc |= rt_expect_refused(k, k_rt_poison, cfg, "quoted");

        /* The valid control: a '#' inside the quotes reads back. A serial holds no '"' either way. */
        const char* valid = strcmp(k.key, "if_freq") == 0 ? "851.375M" : "x#y";
        rt_text_key_config(cfg, k, valid);
        int save_rc = -1;
        if (rt_save_and_reload(cfg, back, &save_rc) != 0 || save_rc != 0) {
            DSD_FPRINTF(stderr, "FAIL: quoted %s = \"%s\" (source %s): save rc %d\n", k.key, valid,
                        k.source ? k.source : "-", save_rc);
            rc |= 1;
        } else {
            const std::string line = std::string(k.key) + " = \"" + valid + "\"\n";
            const std::string reloaded = rt_render(back);
            if (reloaded.find(line) == std::string::npos) {
                DSD_FPRINTF(stderr, "FAIL: quoted %s = \"%s\" (source %s) did not read back\n", k.key, valid,
                            k.source ? k.source : "-");
                rc |= 1;
            }
        }

        /* The inactive control: the writer writes no such line, so the value refuses nothing. */
        rt_text_key_config(cfg, k, k_rt_poison);
        if (k.source != nullptr) {
            /* Another source, its own endpoint set; the poisoned field stays as it is. */
            if (strcmp(k.source, "file") == 0) {
                cfg->input_source = DSDCFG_INPUT_UDP;
                DSD_SNPRINTF(cfg->udp_addr, sizeof cfg->udp_addr, "%s", "127.0.0.1");
            } else {
                cfg->input_source = DSDCFG_INPUT_FILE;
                DSD_SNPRINTF(cfg->file_path, sizeof cfg->file_path, "%s", "kept.wav");
            }
            dsd_user_config_drop_if_keys(cfg);
            /* The IF fields raw, their flags and named-key bookkeeping gone: the writer of another source writes
               neither. */
            if (strcmp(k.key, "if_device") == 0) {
                DSD_SNPRINTF(cfg->if_device, sizeof cfg->if_device, "%s", k_rt_poison);
            } else if (strcmp(k.key, "if_freq") == 0) {
                DSD_SNPRINTF(cfg->if_freq, sizeof cfg->if_freq, "%s", k_rt_poison);
            }
        } else if (strcmp(k.section, "output") == 0) {
            cfg->has_output = 0;
        } else if (strcmp(k.section, "mode") == 0) {
            cfg->has_mode = 0;
        } else if (strcmp(k.section, "trunking") == 0) {
            cfg->has_trunking = 0;
        } else if (strcmp(k.section, "radioreference") == 0) {
            cfg->has_radioreference = 0;
        } else if (strcmp(k.section, "trunk_scan") == 0) {
            cfg->has_trunk_scan = 0;
        } else if (strcmp(k.section, "logging") == 0) {
            cfg->has_logging = 0;
        } else if (strcmp(k.section, "recording") == 0) {
            cfg->has_recording = 0;
        }
        const bool poisoned = rt_text_key_field_text(cfg, k) == k_rt_poison;
        if (!poisoned || rt_has_key_line(rt_render(cfg), k.key) || rt_save_and_reload(cfg, back, &save_rc) != 0
            || save_rc != 0) {
            DSD_FPRINTF(stderr, "FAIL: quoted %s inactive (source %s): save rc %d, poisoned value %s\n", k.key,
                        k.source ? k.source : "-", save_rc, poisoned ? "kept" : "overwritten");
            rc |= 1;
        }
    }
    free(cfg);
    free(back);
    return rc;
}

/*
 * Issue #1027 B5: a C caller's raw rtl_serial (not marked refused) is written only when the loader takes it as a serial
 * (dsd_rtl_serial_is_valid()): `bad:serial` or a serial with a leading or trailing space saved fine, and the reload
 * cleared it and refused the RTL-SDR input (apply_rtl_serial()). Its save is refused naming the key and the render
 * leaves it out; a valid serial saves and reads back, and a serial marked refused saves as the marker.
 */
int
test_raw_rtl_serial_the_loader_refuses(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || back == nullptr) {
        free(cfg);
        free(back);
        return 1;
    }
    const rt_text_key k = {"input", "rtl_serial", "rtl", 0};
    static const char* refused[] = {"bad:serial", " leading", "trailing ", "ctl\x01char"};
    int rc = 0;
    for (const char* value : refused) {
        rt_text_key_config(cfg, k, value);
        rc |= rt_expect_refused(k, value, cfg, "raw serial");
    }

    static const struct {
        const char* value;
        int marked;
        const char* line;
    } kept[] = {
        {"00000001", 0, "rtl_serial = \"00000001\"\n"},
        {"bad:serial", 1, "rtl_serial = \":\"\n"},
    };

    for (const auto& c : kept) {
        rt_text_key_config(cfg, k, c.value);
        cfg->rtl_serial_invalid = c.marked;
        int save_rc = -1;
        const std::string text = rt_render(cfg);
        if (rt_save_and_reload(cfg, back, &save_rc) != 0 || save_rc != 0 || rt_count(text, c.line) != 1U
            || back->rtl_serial_invalid != c.marked || (c.marked == 0 && strcmp(back->rtl_serial, c.value) != 0)) {
            DSD_FPRINTF(stderr, "FAIL: raw serial %s (marked %d): save rc %d, reloaded invalid %d; rendered:\n%s\n",
                        c.value, c.marked, save_rc, back->rtl_serial_invalid, text.c_str());
            rc |= 1;
        }
    }
    free(cfg);
    free(back);
    return rc;
}

/*
 * Issue #1027 B21: a path key is also expanded on load ($VAR, ${VAR}, a ~ that is a whole path component at its
 * start): a value holding one (a session's literal `-i '/tmp/$B.wav'`, a C caller's path) saved fine and reloaded as
 * another file. Its save is refused naming the key and the render leaves it out; a '$' no variable follows, and a '~'
 * inside a component, read as themselves and save.
 */
int
test_path_keys_refuse_what_the_loader_expands(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || back == nullptr) {
        free(cfg);
        free(back);
        return 1;
    }
    (void)dsd_test_setenv("DSDNEO_RT_B", "other", 1);
    static const char* expanded[] = {"/tmp/$DSDNEO_RT_B.wav", "/tmp/${DSDNEO_RT_B}.wav",    "~/rt.wav", "~",
                                     "/tmp/~/rt.wav",         "/tmp/$DSDNEO_RT_UNSET_X.wav"};
    static const char* literal[] = {"/tmp/a$-b.wav", "/tmp/a~b.wav", "/tmp/cost$.wav", "/tmp/~rt.wav"};
    int rc = 0;
    for (const rt_text_key& k : k_rt_text_keys) {
        if (!k.path) {
            continue;
        }
        for (const char* value : expanded) {
            rt_text_key_config(cfg, k, "placeholder.csv");
            size_t size = 0U;
            char* field = rt_text_key_field(cfg, k, &size);
            DSD_SNPRINTF(field, size, "%s", value);
            rc |= rt_expect_refused(k, value, cfg, "path");
        }
        for (const char* value : literal) {
            rt_text_key_config(cfg, k, "placeholder.csv");
            size_t size = 0U;
            char* field = rt_text_key_field(cfg, k, &size);
            DSD_SNPRINTF(field, size, "%s", value);
            int save_rc = -1;
            const std::string line = std::string(k.key) + " = \"" + value + "\"\n";
            if (rt_save_and_reload(cfg, back, &save_rc) != 0 || save_rc != 0
                || rt_render(back).find(line) == std::string::npos) {
                DSD_FPRINTF(stderr, "FAIL: path %s = \"%s\": save rc %d, or it did not read back\n", k.key, value,
                            save_rc);
                rc |= 1;
            }
        }
    }
    (void)dsd_test_unsetenv("DSDNEO_RT_B");

    /* The save checks a path's expansion in the room the loader expands it in: 1019 bytes and `$A$B`, A holding the
       text `$A$B` and B unset, expands back to itself in 2048 bytes, but the loader's 1024 fill up at A, its $B left
       unread, so it refused the path and the reload held none. */
    (void)dsd_test_setenv("DSDNEO_RT_A", "$DSDNEO_RT_A$DSDNEO_RT_B", 1);
    (void)dsd_test_unsetenv("DSDNEO_RT_B");
    const std::string tail = "$DSDNEO_RT_A$DSDNEO_RT_B";
    const std::string full = "/" + std::string(sizeof cfg->file_path - 1U - tail.size() - 1U, 'q') + tail;
    const rt_text_key file_key = {"input", "file_path", "file", 1};
    rt_text_key_config(cfg, file_key, "placeholder.wav");
    DSD_SNPRINTF(cfg->file_path, sizeof cfg->file_path, "%s", full.c_str());
    if (full.size() != sizeof cfg->file_path - 1U) {
        DSD_FPRINTF(stderr, "FAIL: the expansion-room path is %zu bytes\n", full.size());
        rc |= 1;
    }
    rc |= rt_expect_refused(file_key, full.c_str(), cfg, "path in the loader's room");
    (void)dsd_test_unsetenv("DSDNEO_RT_A");
    free(cfg);
    free(back);
    return rc;
}

/* One input whose value a snapshot takes from a spec or the options: the key, the room its field has, and how a value
   of a given length is put in front of the snapshot (rt_whole_set()). */
enum rt_whole_how {
    RT_FILE_PATH,
    RT_SOAPY_ARGS,
    RT_RTLTCP_SPEC_HOST,
    RT_RTLTCP_SESSION_HOST,
    RT_RTL_SPEC_FREQ,
    RT_RTLTCP_SPEC_FREQ,
    RT_TCP_SPEC_HOST,
    RT_TCP_SESSION_HOST,
    RT_TCP_EMPTY_HOST_FIELD,
    RT_UDP_SPEC_ADDR,
    RT_UDP_SESSION_ADDR,
    RT_UDP_EMPTY_ADDR_FIELD,
};

struct rt_whole_case {
    const char* label;
    const char* key;
    size_t field_size;
    rt_whole_how how;
};

std::string
rt_host_of(size_t n) {
    std::string host(n, 'h');
    for (size_t i = 63U; i < n; i += 64U) {
        host[i] = '.'; /* DNS labels of 63 */
    }
    return host;
}

void
rt_set_dev(dsd_opts* opts, const std::string& dev) {
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", dev.c_str());
}

/* @p opts running the input of @p how with a value @p n bytes long; the value. */
std::string
rt_whole_set(dsd_opts* o, rt_whole_how how, size_t n) {
    std::string host = rt_host_of(n);
    std::string freq = std::string(n - 9U, '0') + "851375000";
    std::string text = "/" + std::string(n - 1U, 'v');
    switch (how) {
        case RT_FILE_PATH: rt_set_dev(o, text); return text;
        case RT_SOAPY_ARGS: rt_set_dev(o, "soapy:" + text); return text;
        case RT_RTL_SPEC_FREQ: rt_set_dev(o, "rtl:0:" + freq); return freq;
        case RT_RTLTCP_SPEC_FREQ: rt_set_dev(o, "rtltcp:127.0.0.1:1234:" + freq); return freq;
        case RT_RTLTCP_SPEC_HOST: rt_set_dev(o, "rtltcp:" + host + ":1234"); break;
        case RT_RTLTCP_SESSION_HOST:
            rt_set_dev(o, "rtltcp");
            DSD_SNPRINTF(o->rtltcp_hostname, sizeof o->rtltcp_hostname, "%s", host.c_str());
            break;
        case RT_TCP_SPEC_HOST: rt_set_dev(o, "tcp:" + host + ":7355"); break;
        case RT_TCP_SESSION_HOST:
            rt_set_dev(o, "tcp");
            DSD_SNPRINTF(o->tcp_hostname, sizeof o->tcp_hostname, "%s", host.c_str());
            break;
        case RT_TCP_EMPTY_HOST_FIELD:
            rt_set_dev(o, "tcp::7355");
            DSD_SNPRINTF(o->tcp_hostname, sizeof o->tcp_hostname, "%s", host.c_str());
            break;
        case RT_UDP_SPEC_ADDR: rt_set_dev(o, "udp:" + host + ":7355"); break;
        case RT_UDP_SESSION_ADDR:
            rt_set_dev(o, "udp");
            DSD_SNPRINTF(o->udp_in_bindaddr, sizeof o->udp_in_bindaddr, "%s", host.c_str());
            break;
        case RT_UDP_EMPTY_ADDR_FIELD:
            rt_set_dev(o, "udp::7355");
            DSD_SNPRINTF(o->udp_in_bindaddr, sizeof o->udp_in_bindaddr, "%s", host.c_str());
            break;
    }
    return host;
}

constexpr rt_whole_case k_rt_whole_cases[] = {
    {"-i path", "file_path", sizeof(dsdneoUserConfig::file_path), RT_FILE_PATH},
    {"soapy args", "soapy_args", sizeof(dsdneoUserConfig::soapy_args), RT_SOAPY_ARGS},
    {"rtl_tcp spec host", "rtltcp_host", sizeof(dsdneoUserConfig::rtltcp_host), RT_RTLTCP_SPEC_HOST},
    {"rtl_tcp session host", "rtltcp_host", sizeof(dsdneoUserConfig::rtltcp_host), RT_RTLTCP_SESSION_HOST},
    {"rtl spec frequency", "rtl_freq", sizeof(dsdneoUserConfig::rtl_freq), RT_RTL_SPEC_FREQ},
    {"rtl_tcp spec frequency", "rtl_freq", sizeof(dsdneoUserConfig::rtl_freq), RT_RTLTCP_SPEC_FREQ},
    {"tcp spec host", "tcp_host", sizeof(dsdneoUserConfig::tcp_host), RT_TCP_SPEC_HOST},
    {"bare tcp session host", "tcp_host", sizeof(dsdneoUserConfig::tcp_host), RT_TCP_SESSION_HOST},
    {"tcp spec, empty host field", "tcp_host", sizeof(dsdneoUserConfig::tcp_host), RT_TCP_EMPTY_HOST_FIELD},
    {"udp spec address", "udp_addr", sizeof(dsdneoUserConfig::udp_addr), RT_UDP_SPEC_ADDR},
    {"bare udp session address", "udp_addr", sizeof(dsdneoUserConfig::udp_addr), RT_UDP_SESSION_ADDR},
    {"udp spec, empty address field", "udp_addr", sizeof(dsdneoUserConfig::udp_addr), RT_UDP_EMPTY_ADDR_FIELD},
};

/*
 * Issue #1027 B22, B27: a session's input value longer than its config field (a -i path up to 2047 bytes in
 * file_path's 1024, a Soapy argument string in 256, an rtl_tcp or TCP host in 128, a UDP address in 64, an RTL-SDR
 * frequency field in 64; from the spec or, for an empty or bare one, from the session's host) was cut to fit, and the
 * save named another file or endpoint. The snapshot leaves it empty and marks it: the save is refused naming the key,
 * the file as it was; the render leaves it out, saying so; the rest of the snapshot is whole (next-start checks read
 * it). One byte shorter, the longest value the field holds, saves and reads back.
 */
int
test_snapshot_values_held_whole(void) {
    rt_session session;
    if (!session.ok()) {
        return 1;
    }
    dsd_opts& opts = *session.opts;
    dsd_state& state = *session.state;
    dsdneoUserConfig* snap = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (snap == nullptr || back == nullptr) {
        free(snap);
        free(back);
        return 1;
    }
    int rc = 0;
    for (const rt_whole_case& c : k_rt_whole_cases) {
        for (size_t extra = 0U; extra <= 1U; extra++) {
            const size_t n = c.field_size - 1U + extra;
            DSD_MEMSET(&opts, 0, sizeof opts);
            DSD_MEMSET(&state, 0, sizeof state);
            opts.trunk_enable = 1;
            DSD_SNPRINTF(opts.event_out_file, sizeof opts.event_out_file, "%s", "/logs/events.log");
            const std::string value = rt_whole_set(&opts, c.how, n);
            dsd_snapshot_opts_to_user_config(&opts, &state, snap);
            const bool whole = snap->has_input && snap->has_trunking && snap->trunk_enabled && snap->has_logging
                               && strcmp(snap->event_log, "/logs/events.log") == 0;
            if (!whole) {
                DSD_FPRINTF(stderr, "FAIL: %s, %zu bytes: the rest of the snapshot is not whole\n", c.label, n);
                rc |= 1;
            }
            const rt_text_key k = {"input", c.key, "-", 0};
            if (extra == 0U) {
                int save_rc = -1;
                /* The whole value, every byte of it: a snapshot that dropped its last byte would still name the key. */
                const std::string line = std::string(c.key) + " = \"" + value + "\"\n";
                if (rt_save_and_reload(snap, back, &save_rc) != 0 || save_rc != 0
                    || rt_render(back).find(line) == std::string::npos) {
                    DSD_FPRINTF(stderr, "FAIL: %s, %zu bytes (fits): save rc %d, or no %s read back\n", c.label, n,
                                save_rc, c.key);
                    rc |= 1;
                }
                continue;
            }
            const char* marked = dsd_user_config_unholdable_key(snap);
            if (marked == nullptr || strcmp(marked, c.key) != 0) {
                DSD_FPRINTF(stderr, "FAIL: %s, %zu bytes: marked %s, want %s\n", c.label, n, marked ? marked : "(none)",
                            c.key);
                rc |= 1;
            }
            rc |= rt_expect_refused(k, value.c_str(), snap, "whole");
            dsd_state_ext_free_all(&state);
        }
    }
    free(snap);
    free(back);
    return rc;
}

/*
 * Issue #1027 B27 (review round 2): an RTL-SDR or rtl_tcp frequency field too long for rtl_freq is no loss when the
 * session tuned to a frequency it holds as a number: the snapshot writes that number, and no mark refuses the save.
 */
int
test_live_frequency_clears_the_overlong_mark(void) {
    rt_session session;
    dsdneoUserConfig* snap = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    int rc = session.ok() && snap != nullptr && back != nullptr ? 0 : 1;
    static const rt_whole_how k_hows[] = {RT_RTL_SPEC_FREQ, RT_RTLTCP_SPEC_FREQ};
    for (size_t i = 0; rc == 0 && i < sizeof k_hows / sizeof k_hows[0]; i++) {
        DSD_MEMSET(session.opts, 0, sizeof *session.opts);
        DSD_MEMSET(session.state, 0, sizeof *session.state);
        (void)rt_whole_set(session.opts, k_hows[i], sizeof(dsdneoUserConfig::rtl_freq));
        session.opts->rtlsdr_center_freq = 851375000U;
        dsd_snapshot_opts_to_user_config(session.opts, session.state, snap);
        const char* marked = dsd_user_config_unholdable_key(snap);
        int save_rc = -1;
        const int harness = rt_save_and_reload(snap, back, &save_rc);
        if (marked != nullptr || harness != 0 || save_rc != 0 || strcmp(back->rtl_freq, "851375000") != 0) {
            DSD_FPRINTF(stderr,
                        "FAIL: an overlong frequency field tuned to 851375000: marked %s, save rc %d, reloaded "
                        "\"%s\"\n",
                        marked ? marked : "(none)", save_rc, back->rtl_freq);
            rc |= 1;
        }
        dsd_state_ext_free_all(session.state);
    }
    free(snap);
    free(back);
    return rc;
}

/*
 * Issue #1027 B22, B27: a snapshot's unholdable mark goes when its key takes a replacement in memory
 * (dsd_user_config_apply_key()): the field held the new value, but the mark stayed, so the save was refused and the
 * render left the value out. A replacement the key refuses (one longer than the field) keeps the field and its mark.
 */
int
test_replaced_key_drops_its_unholdable_mark(void) {
    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));
    dsdneoUserConfig* snap = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    const bool ready = opts != nullptr && state != nullptr && snap != nullptr && back != nullptr;
    int rc = ready ? 0 : 1;

    static const struct {
        rt_whole_how how;
        const char* key;
        const char* good;
    } cases[] = {
        {RT_FILE_PATH, "file_path", "real.wav"},           {RT_SOAPY_ARGS, "soapy_args", "driver=rtlsdr"},
        {RT_RTLTCP_SPEC_HOST, "rtltcp_host", "127.0.0.1"}, {RT_RTL_SPEC_FREQ, "rtl_freq", "851375000"},
        {RT_TCP_SPEC_HOST, "tcp_host", "127.0.0.1"},       {RT_UDP_SPEC_ADDR, "udp_addr", "127.0.0.1"},
    };

    for (size_t i = 0; ready && i < sizeof cases / sizeof cases[0]; i++) {
        const auto& c = cases[i];
        size_t field_size = 0U;
        for (const rt_whole_case& w : k_rt_whole_cases) {
            if (w.how == c.how) {
                field_size = w.field_size;
            }
        }
        for (int refused = 1; refused >= 0; refused--) {
            DSD_MEMSET(opts, 0, sizeof *opts);
            DSD_MEMSET(state, 0, sizeof *state);
            (void)rt_whole_set(opts, c.how, field_size);
            dsd_snapshot_opts_to_user_config(opts, state, snap);
            const std::string too_long(field_size + 16U, 'x');
            const int key_rc = dsd_user_config_apply_key(snap, "input", c.key,
                                                         refused ? (std::string("/") + too_long).c_str() : c.good);
            const char* marked = dsd_user_config_unholdable_key(snap);
            int save_rc = -1;
            const int harness = rt_save_and_reload(snap, back, &save_rc);
            const std::string line = std::string(c.key) + " = \"" + c.good + "\"\n";
            const bool held = refused ? (marked != nullptr && strcmp(marked, c.key) == 0 && save_rc != 0)
                                      : (key_rc == 1 && marked == nullptr && harness == 0 && save_rc == 0
                                         && rt_render(back).find(line) != std::string::npos);
            if (!held) {
                DSD_FPRINTF(stderr, "FAIL: a marked %s, then %s: key rc %d, marked %s, save rc %d\n", c.key,
                            refused ? "a replacement too long" : "a valid replacement", key_rc,
                            marked ? marked : "(none)", save_rc);
                rc |= 1;
            }
            dsd_state_ext_free_all(state);
        }
    }
    free(opts);
    free(state);
    free(snap);
    free(back);
    return rc;
}

/*
 * Issue #1027 B22, B27 (review round 2): a value a snapshot could not hold whole is never retained: a replay's save could
 * not write it. A marked snapshot is not retained (the copy held stays), and a merge with a patch carrying a mark keeps
 * the copy held; it was retained marked, and every later save of the replay refused.
 */
int
test_retained_input_never_holds_an_unholdable_mark(void) {
    rt_session session;
    if (!session.ok()) {
        return 1;
    }
    dsd_opts& opts = *session.opts;
    dsd_state& state = *session.state;
    dsdneoUserConfig* earlier = rt_new_config();
    dsdneoUserConfig* marked = rt_new_config();
    dsdneoUserConfig* held = rt_new_config();
    int rc = earlier == nullptr || marked == nullptr || held == nullptr ? 1 : 0;
    for (int merge = 0; rc == 0 && merge <= 1; merge++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        rt_set_dev(&opts, "/captures/earlier.wav");
        dsd_snapshot_opts_to_user_config(&opts, &state, earlier);
        rt_set_dev(&opts, "/" + std::string(1500U, 'p'));
        dsd_snapshot_opts_to_user_config(&opts, &state, marked);
        const int retained = dsd_user_config_retain_input(&state, earlier);
        /* A key of its own, which a merge would take: the whole patch is refused, so it does not. */
        marked->input_warn_db = -44.0;
        marked->input_warn_db_is_set = 1;
        const int second =
            merge ? dsd_user_config_merge_retained_input(&state, marked) : dsd_user_config_retain_input(&state, marked);
        DSD_MEMSET(held, 0, sizeof *held);
        const int got = dsd_user_config_retained_input(&state, held);
        if (dsd_user_config_unholdable_key(marked) == nullptr || retained != 0 || second != 0 || !got
            || dsd_user_config_unholdable_key(held) != nullptr || strcmp(held->file_path, "/captures/earlier.wav") != 0
            || (held->input_warn_db_is_set && held->input_warn_db < -43.5)) {
            DSD_FPRINTF(stderr, "FAIL: a marked snapshot %s: the copy held is \"%.32s\", marked %s\n",
                        merge ? "merged" : "retained", held->file_path,
                        dsd_user_config_unholdable_key(held) ? dsd_user_config_unholdable_key(held) : "(none)");
            rc |= 1;
        }
        dsd_state_ext_free_all(&state);
    }
    free(earlier);
    free(marked);
    free(held);
    return rc;
}

/*
 * Issue #1027 B25: an Airspy [input] whose airspy_serial the loader refused (airspy_invalid) keeps the serial it had (the
 * default, or a valid one an earlier line named), and the start refuses the Airspy input. A replay over that config
 * retains the section, and its save wrote the serial it had: an empty one, which opens the first Airspy found, or the
 * earlier valid one. The save writes the refusal marker the RTL-SDR serial uses (`airspy_serial = ":"`), so the reload
 * is refused again; a valid serial saves as itself. A session whose Airspy selection was refused saves it refused too.
 */
int
test_refused_airspy_selection_stays_refused(void) {
    rt_session session;
    if (!session.ok()) {
        return 1;
    }
    dsd_opts& opts = *session.opts;
    dsd_state& state = *session.state;
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* snap = rt_new_config();
    dsdneoUserConfig* back = rt_new_config();
    if (cfg == nullptr || snap == nullptr || back == nullptr) {
        free(cfg);
        free(snap);
        free(back);
        return 1;
    }

    static const struct {
        const char* serials;
        int refused;
    } cases[] = {
        {"airspy_serial = \"bad\"\n", 1},
        {"airspy_serial = \"0123456789ABCDEF\"\nairspy_serial = \"bad\"\n", 1},
        {"airspy_serial = \"0123456789ABCDEF\"\n", 0},
    };

    int rc = 0;
    for (const auto& c : cases) {
        const std::string ini = std::string("[input]\nsource = \"airspy\"\nrtl_freq = \"851375000\"\n") + c.serials;
        char path[DSD_TEST_PATH_MAX];
        if (rt_write_temp(ini, path, sizeof path) != 0) {
            rc |= 1;
            continue;
        }
        dsd_user_config_init(cfg);
        const int load_rc = dsd_user_config_load(path, cfg);
        (void)remove(path);
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        dsd_apply_user_config_to_opts(cfg, &opts, &state);
        /* --iq-replay over the config: the replay runs, and its saves write the retained [input]. */
        opts.audio_in_type = AUDIO_IN_RTL;
        opts.iq_replay_requested = 1;
        rt_set_dev(&opts, "iqreplay:/captures/a.iq.json");
        rc |= dsd_user_config_retain_input(&state, cfg) != 0 ? 1 : 0;
        dsd_snapshot_opts_to_user_config(&opts, &state, snap);
        const std::string text = rt_render(snap);
        int save_rc = -1;
        const int reload = rt_save_and_reload(snap, back, &save_rc);
        dsd_state_ext_free_all(&state);
        /* The next start of the save. */
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        dsd_apply_user_config_to_opts(back, &opts, &state);
        const int start_rc = dsd_normalize_airspy_input_spec(&opts);
        const bool marker = text.find("airspy_serial = \":\"\n") != std::string::npos;
        /* A valid serial saves, reloads and opens as itself, never as another Airspy or the first found. */
        const bool kept = c.refused != 0
                          || (strcmp(back->airspy.serial, "0123456789ABCDEF") == 0
                              && strcmp(opts.airspy.serial, "0123456789ABCDEF") == 0);
        if (load_rc != 0 || cfg->airspy_invalid != c.refused || reload != 0 || save_rc != 0
            || back->airspy_invalid != c.refused || (start_rc != 0) != (c.refused != 0) || marker != (c.refused != 0)
            || rt_count(text, "airspy_serial") != 1U || !kept) {
            DSD_FPRINTF(stderr,
                        "FAIL: Airspy serials %s: loaded invalid %d, save rc %d, reloaded invalid %d, next start %d; "
                        "rendered:\n%s\n",
                        c.serials, cfg->airspy_invalid, save_rc, back->airspy_invalid, start_rc, text.c_str());
            rc |= 1;
        }
        dsd_state_ext_free_all(&state);
    }

    /* Options naming the Airspy whose configured serial was refused (airspy_config_error) snapshot it refused. (The CLI
       refuses such an Airspy input before --print-config exports it: the export exits 1.) */
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    dsd_airspy_config_defaults(&opts.airspy);
    rt_set_dev(&opts, "airspy");
    opts.airspy_config_error = 1;
    dsd_snapshot_opts_to_user_config(&opts, &state, snap);
    const std::string text = rt_render(snap);
    if (!snap->airspy_invalid || text.find("airspy_serial = \":\"\n") == std::string::npos) {
        DSD_FPRINTF(stderr, "FAIL: a session's refused Airspy serial saved as:\n%s\n", text.c_str());
        rc |= 1;
    }
    dsd_state_ext_free_all(&state);
    free(cfg);
    free(snap);
    free(back);
    return rc;
}

/*
 * Issue #1027 B25: a replay's retained Airspy [input] whose serial was refused takes a patch: one naming a valid serial
 * (or an empty one, the first Airspy) corrects the selection, and the save writes that serial; the retained refusal
 * stayed set (the merge took the patch's 0 as no key) and the save wrote the refusal marker over the correction. A patch
 * naming another Airspy key, or another [input] key, keeps the refusal.
 */
int
test_corrected_airspy_serial_clears_its_refusal(void) {
    static const char k_ini[] = "[input]\nsource = \"airspy\"\nrtl_freq = \"851375000\"\nairspy_serial = \"bad\"\n";

    static const struct {
        const char* key;
        const char* value;
        int refused;
        const char* line;
    } cases[] = {
        {"airspy_serial", "0123456789ABCDEF", 0, "airspy_serial = \"0123456789ABCDEF\"\n"},
        {"airspy_serial", "", 0, "airspy_serial = \"\"\n"},
        {"airspy_lna_gain", "7", 1, "airspy_serial = \":\"\n"},
        {"input_warn_db", "-30", 1, "airspy_serial = \":\"\n"},
    };

    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* patch = rt_new_config();
    dsdneoUserConfig* held = rt_new_config();
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));
    char path[DSD_TEST_PATH_MAX];
    const bool ready = cfg != nullptr && patch != nullptr && held != nullptr && state != nullptr
                       && rt_write_temp(k_ini, path, sizeof path) == 0;
    int rc = ready ? 0 : 1;
    for (size_t i = 0; ready && i < sizeof cases / sizeof cases[0]; i++) {
        const auto& c = cases[i];
        dsd_user_config_init(cfg);
        const int load_rc = dsd_user_config_load(path, cfg);
        DSD_MEMSET(state, 0, sizeof *state);
        const int retain_rc = dsd_user_config_retain_input(state, cfg);
        dsd_user_config_init(patch);
        (void)dsd_user_config_apply_section(patch, "input");
        (void)dsd_user_config_apply_key(patch, "input", c.key, c.value);
        const int merge_rc = dsd_user_config_merge_retained_input(state, patch);
        DSD_MEMSET(held, 0, sizeof *held);
        const int got = dsd_user_config_retained_input(state, held);
        const std::string text = rt_render(held);
        if (load_rc != 0 || !cfg->airspy_invalid || retain_rc != 0 || merge_rc != 0 || !got
            || held->airspy_invalid != c.refused || rt_count(text, c.line) != 1U
            || rt_count(text, "airspy_serial") != 1U) {
            DSD_FPRINTF(stderr,
                        "FAIL: a refused Airspy serial, then a patch naming %s = \"%s\": refused %d, want %d; "
                        "rendered:\n%s\n",
                        c.key, c.value, held->airspy_invalid, c.refused, text.c_str());
            rc |= 1;
        }
        dsd_state_ext_free_all(state);
    }
    if (ready) {
        (void)remove(path);
    }
    free(cfg);
    free(patch);
    free(held);
    free(state);
    return rc;
}

/*
 * Issue #1027 review round 2: a C caller's patch can name an Airspy serial the rules refuse without airspy_invalid.
 * Over a retained refused selection it cleared the refusal, and the save wrote no Airspy keys at all
 * (dsd_airspy_config_render() writes none for settings it refuses), so the reload opened the first Airspy. The merge
 * keeps the refusal for such a serial, and a save of an Airspy [input] whose settings cannot be written is refused.
 */
int
test_raw_invalid_airspy_serial_keeps_the_refusal(void) {
    static const char k_ini[] = "[input]\nsource = \"airspy\"\nrtl_freq = \"851375000\"\nairspy_serial = \"bad\"\n";
    rt_session session;
    dsdneoUserConfig* cfg = rt_new_config();
    dsdneoUserConfig* patch = rt_new_config();
    dsdneoUserConfig* held = rt_new_config();
    char path[DSD_TEST_PATH_MAX];
    const bool ready = session.ok() && cfg != nullptr && patch != nullptr && held != nullptr
                       && rt_write_temp(k_ini, path, sizeof path) == 0;
    int rc = ready ? 0 : 1;
    if (ready) {
        dsd_user_config_init(cfg);
        const int load_rc = dsd_user_config_load(path, cfg);
        (void)remove(path);
        rc |= load_rc != 0 || dsd_user_config_retain_input(session.state, cfg) != 0 ? 1 : 0;
        dsd_user_config_init(patch);
        patch->has_input = 1;
        DSD_SNPRINTF(patch->airspy.serial, sizeof patch->airspy.serial, "%s", "wrong");
        rc |= dsd_user_config_merge_retained_input(session.state, patch) != 0 ? 1 : 0;
        DSD_MEMSET(held, 0, sizeof *held);
        (void)dsd_user_config_retained_input(session.state, held);
        const std::string text = rt_render(held);
        if (!held->airspy_invalid || rt_count(text, "airspy_serial = \":\"\n") != 1U) {
            DSD_FPRINTF(stderr, "FAIL: a raw invalid Airspy serial over a refusal: refused %d; rendered:\n%s\n",
                        held->airspy_invalid, text.c_str());
            rc |= 1;
        }
        /* Review round 3: a raw gain the rules refuse is not a serial refusal. Over a valid retained Airspy the patch
           is refused whole: the copy held keeps its serial and gain, and stays unrefused. */
        static const char k_valid[] = "[input]\nsource = \"airspy\"\nrtl_freq = \"851375000\"\n"
                                      "airspy_serial = \"0123456789ABCDEF\"\nairspy_lna_gain = \"5\"\n";
        char valid_path[DSD_TEST_PATH_MAX];
        if (rt_write_temp(k_valid, valid_path, sizeof valid_path) == 0) {
            dsd_user_config_init(cfg);
            const int valid_rc = dsd_user_config_load(valid_path, cfg);
            (void)remove(valid_path);
            dsd_state_ext_free_all(session.state);
            rc |= valid_rc != 0 || dsd_user_config_retain_input(session.state, cfg) != 0 ? 1 : 0;
            dsd_user_config_init(patch);
            patch->has_input = 1;
            patch->airspy = cfg->airspy;
            patch->airspy.lna_gain = 99;
            (void)dsd_user_config_merge_retained_input(session.state, patch);
            DSD_MEMSET(held, 0, sizeof *held);
            (void)dsd_user_config_retained_input(session.state, held);
            if (held->airspy_invalid || held->airspy.lna_gain != 5
                || strcmp(held->airspy.serial, "0123456789ABCDEF") != 0) {
                DSD_FPRINTF(stderr, "FAIL: a raw invalid Airspy gain over a valid selection: refused %d, gain %d\n",
                            held->airspy_invalid, held->airspy.lna_gain);
                rc |= 1;
            }
        } else {
            rc |= 1;
        }
        /* An Airspy [input] whose raw settings the writer cannot write is not saved, refused serial or not. */
        for (int refused = 0; refused <= 1; refused++) {
            dsd_user_config_init(cfg);
            (void)dsd_user_config_apply_section(cfg, "input");
            (void)dsd_user_config_apply_key(cfg, "input", "source", "airspy");
            cfg->airspy.lna_gain = 99;
            cfg->airspy_invalid = refused;
            char gain_path[DSD_TEST_PATH_MAX];
            if (rt_write_temp(k_rt_before, gain_path, sizeof gain_path) == 0) {
                const int save_rc = dsd_user_config_save_atomic(gain_path, cfg);
                const std::string after = rt_file_text(gain_path);
                (void)remove(gain_path);
                if (save_rc == 0 || after != k_rt_before) {
                    DSD_FPRINTF(stderr, "FAIL: an Airspy [input] with a raw invalid gain (refused %d): save rc %d\n",
                                refused, save_rc);
                    rc |= 1;
                }
            } else {
                rc |= 1;
            }
        }
        /* An Airspy [input] whose raw settings the writer cannot write is not saved. */
        dsd_user_config_init(cfg);
        (void)dsd_user_config_apply_section(cfg, "input");
        (void)dsd_user_config_apply_key(cfg, "input", "source", "airspy");
        DSD_SNPRINTF(cfg->airspy.serial, sizeof cfg->airspy.serial, "%s", "wrong");
        char before[DSD_TEST_PATH_MAX];
        if (rt_write_temp(k_rt_before, before, sizeof before) == 0) {
            const int save_rc = dsd_user_config_save_atomic(before, cfg);
            const std::string after = rt_file_text(before);
            (void)remove(before);
            if (save_rc == 0 || after != k_rt_before) {
                DSD_FPRINTF(stderr, "FAIL: an Airspy [input] with a raw invalid serial: save rc %d, file %s\n", save_rc,
                            after == k_rt_before ? "kept" : "changed");
                rc |= 1;
            }
        } else {
            rc |= 1;
        }
    }
    free(cfg);
    free(patch);
    free(held);
    return rc;
}

/* A text key the loader holds in a field of @p field_size bytes, under @p source's [input] (nullptr: its own section). */
struct rt_long_key {
    const char* section;
    const char* key;
    size_t field_size;
    const char* source;
};

constexpr rt_long_key k_rt_long_keys[] = {
    {"input", "rtltcp_host", sizeof(dsdneoUserConfig::rtltcp_host), "rtltcp"},
    {"input", "soapy_args", sizeof(dsdneoUserConfig::soapy_args), "soapy"},
    {"input", "soapy_profile", sizeof(dsdneoUserConfig::soapy_profile), "soapy"},
    {"input", "soapy_stream_format", sizeof(dsdneoUserConfig::soapy_stream_format), "soapy"},
    {"input", "soapy_antenna", sizeof(dsdneoUserConfig::soapy_antenna), "soapy"},
    {"input", "soapy_clock", sizeof(dsdneoUserConfig::soapy_clock), "soapy"},
    {"input", "soapy_settings", sizeof(dsdneoUserConfig::soapy_settings), "soapy"},
    {"input", "soapy_gains", sizeof(dsdneoUserConfig::soapy_gains), "soapy"},
    {"input", "tcp_host", sizeof(dsdneoUserConfig::tcp_host), "tcp"},
    {"input", "udp_addr", sizeof(dsdneoUserConfig::udp_addr), "udp"},
    {"mode", "dmr_lrrp_ports", sizeof(dsdneoUserConfig::dmr_lrrp_ports), nullptr},
    {"mode", "dmr_udp_comp_ports", sizeof(dsdneoUserConfig::dmr_udp_comp_ports), nullptr},
    {"radioreference", "username", sizeof(dsdneoUserConfig::rr_username), nullptr},
    {"radioreference", "app_key", sizeof(dsdneoUserConfig::rr_app_key), nullptr},
};

/* The INI of @p k at a value of @p n bytes, in its section or (@p profile) in a profile overlay. */
std::string
rt_long_key_ini(const rt_long_key& k, size_t n, bool profile) {
    const std::string value(n, 'w');
    std::string ini = "[" + std::string(k.section) + "]\n";
    if (k.source != nullptr) {
        ini += "source = \"" + std::string(k.source) + "\"\n";
    }
    if (profile) {
        return ini + "[profile.p]\n" + k.section + "." + k.key + " = \"" + value + "\"\n";
    }
    return ini + k.key + " = \"" + value + "\"\n";
}

/*
 * Issue #1027 follow-up: the loader cut a text value longer than its field to fit (a SoapySDR argument string, an
 * rtl_tcp, TCP or UDP host, the DMR port lists, the RadioReference account), so the config named another device,
 * endpoint or account. A value one byte too long refuses the whole config, as a device name too long does
 * (DSD_USER_CONFIG_DEVICE_NAME_REFUSED): the root, a profile overlay and the API's key by key; the log names the key,
 * never the value; --validate-config reports an error on it. The longest value the field holds loads whole.
 */
int
test_loader_refuses_text_longer_than_its_field(void) {
    dsdneoUserConfig* cfg = rt_new_config();
    if (cfg == nullptr) {
        return 1;
    }
    int rc = 0;
    for (const rt_long_key& k : k_rt_long_keys) {
        for (size_t extra = 0U; extra <= 1U; extra++) {
            const size_t n = k.field_size - 1U + extra;
            const std::string value(n, 'w');
            char path[DSD_TEST_PATH_MAX];
            if (rt_write_temp(rt_long_key_ini(k, n, false), path, sizeof path) != 0) {
                rc |= 1;
                continue;
            }
            config_user_test_log_clear();
            const int load_rc = dsd_user_config_load(path, cfg);
            const std::string log = config_user_test_log();
            const std::string named = std::string(" ") + k.key + " ";
            dsdcfg_diagnostics_t diags;
            DSD_MEMSET(&diags, 0, sizeof diags);
            const int validate_rc = dsd_user_config_validate(path, &diags);
            bool diag_named = false;
            for (int d = 0; d < diags.count; d++) {
                diag_named =
                    diag_named
                    || (diags.items[d].level == DSDCFG_DIAG_ERROR && strstr(diags.items[d].key, k.key) != nullptr);
            }
            dsdcfg_diags_free(&diags);
            (void)remove(path);
            if (extra == 0U) {
                const std::string line = std::string(k.key) + " = \"" + value + "\"\n";
                if (load_rc != 0 || rt_render(cfg).find(line) == std::string::npos) {
                    DSD_FPRINTF(stderr, "FAIL: %s, %zu bytes (fits): load rc %d, or not held whole\n", k.key, n,
                                load_rc);
                    rc |= 1;
                }
                continue;
            }
            if (load_rc != DSD_USER_CONFIG_DEVICE_NAME_REFUSED || log.find(named) == std::string::npos
                || log.find(value.substr(0, 16)) != std::string::npos || validate_rc != -1 || !diag_named) {
                DSD_FPRINTF(
                    stderr, "FAIL: %s, %zu bytes (one over): load rc %d, key %snamed, --validate-config %d/%d\n", k.key,
                    n, load_rc, log.find(named) == std::string::npos ? "not " : "", validate_rc, diag_named ? 1 : 0);
                rc |= 1;
            }
            /* A profile overlay naming it, and the API's key by key. */
            if (rt_write_temp(rt_long_key_ini(k, n, true), path, sizeof path) != 0) {
                rc |= 1;
                continue;
            }
            const int profile_rc = dsd_user_config_load_profile(path, "p", cfg);
            (void)remove(path);
            dsd_user_config_init(cfg);
            (void)dsd_user_config_apply_section(cfg, k.section);
            const int api_rc = dsd_user_config_apply_key(cfg, k.section, k.key, value.c_str());
            if (profile_rc != DSD_USER_CONFIG_DEVICE_NAME_REFUSED || api_rc != 0) {
                DSD_FPRINTF(stderr, "FAIL: %s, %zu bytes (one over): profile rc %d, API key rc %d\n", k.key, n,
                            profile_rc, api_rc);
                rc |= 1;
            }
        }
    }
    /* A line too long for the reader that names such a key refuses the config too, as a device key's does. */
    char path[DSD_TEST_PATH_MAX];
    if (rt_write_temp("[input]\nsource = \"soapy\"\nsoapy_args = \"" + std::string(9000U, 'w') + "\"\n", path,
                      sizeof path)
        == 0) {
        const int load_rc = dsd_user_config_load(path, cfg);
        (void)remove(path);
        if (load_rc != DSD_USER_CONFIG_DEVICE_NAME_REFUSED) {
            DSD_FPRINTF(stderr, "FAIL: a soapy_args line too long to read: load rc %d\n", load_rc);
            rc |= 1;
        }
    } else {
        rc |= 1;
    }
    free(cfg);
    return rc;
}

/*
 * Issue #1027 follow-up: a line too long to read, or holding a NUL byte, whose key the loader holds whole (a host, a
 * SoapySDR key, the DMR port lists, the RadioReference account, as well as an audio device) refuses the whole config.
 * --validate-config said the loader ignores such a line unless it names a Pulse or IF device; it now says which lines
 * fail the whole load.
 */
int
test_invalid_line_diagnostic_names_the_refusing_keys(void) {
    static const char k_ini[] = "[input]\nsource = \"tcp\"\ntcp_host = \"a\0b\"\n";
    const std::string ini(k_ini, sizeof k_ini - 1U);
    char path[DSD_TEST_PATH_MAX];
    if (rt_write_temp(ini, path, sizeof path) != 0) {
        return 1;
    }
    dsdneoUserConfig* cfg = rt_new_config();
    const int load_rc = cfg != nullptr ? dsd_user_config_load(path, cfg) : -1;
    free(cfg);
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    const int validate_rc = dsd_user_config_validate(path, &diags);
    bool said = false;
    for (int d = 0; d < diags.count; d++) {
        said = said
               || (diags.items[d].level == DSDCFG_DIAG_ERROR && diags.items[d].line_number == 3
                   && strstr(diags.items[d].message, "a host") != nullptr
                   && strstr(diags.items[d].message, "fails the whole load") != nullptr);
    }
    dsdcfg_diags_free(&diags);
    (void)remove(path);
    if (load_rc != DSD_USER_CONFIG_DEVICE_NAME_REFUSED || validate_rc != -1 || !said) {
        DSD_FPRINTF(stderr, "FAIL: a tcp_host line holding a NUL: load rc %d, --validate-config %d, %s\n", load_rc,
                    validate_rc, said ? "said" : "its line's error does not say it fails the whole load");
        return 1;
    }
    return 0;
}

/*
 * Issue #1027 review round 2: an include whose path expands to nothing (an unset variable) was reported as resolving to
 * a path longer than 1023 bytes, by the loader and by --validate-config (dsd_path_expand_user() gives ENAMETOOLONG for
 * an empty expansion too). It is skipped as before, said as an empty expansion.
 */
int
test_include_expanding_to_nothing_is_not_overlong(void) {
    (void)dsd_test_unsetenv("DSDNEO_RT_UNSET_INCLUDE_DIR");
    char root[DSD_TEST_PATH_MAX];
    if (rt_write_temp("include = \"$DSDNEO_RT_UNSET_INCLUDE_DIR\"\n[recording]\nper_call_wav = false\n", root,
                      sizeof root)
        != 0) {
        return 1;
    }
    dsdneoUserConfig* cfg = rt_new_config();
    config_user_test_log_clear();
    const int load_rc = cfg != nullptr ? dsd_user_config_load(root, cfg) : -1;
    const std::string log = config_user_test_log();
    free(cfg);
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    (void)dsd_user_config_validate(root, &diags);
    bool said = false;
    bool overlong = false;
    for (int d = 0; d < diags.count; d++) {
        if (strcmp(diags.items[d].key, "include") == 0 && diags.items[d].line_number == 1) {
            said = said || strstr(diags.items[d].message, "empty path") != nullptr;
            overlong = overlong || strstr(diags.items[d].message, "longer than") != nullptr;
        }
    }
    dsdcfg_diags_free(&diags);
    (void)remove(root);
    if (load_rc != 0 || log.find("empty path") == std::string::npos || log.find("longer than") != std::string::npos
        || !said || overlong) {
        DSD_FPRINTF(stderr, "FAIL: an include expanding to nothing: load rc %d, said %s; log:\n%s\n", load_rc,
                    said && !overlong ? "as empty" : "otherwise", log.c_str());
        return 1;
    }
    return 0;
}

#if !DSD_PLATFORM_WIN_NATIVE
/*
 * Issue #1027 follow-up: an include path longer than the loader's 1024-byte buffer was cut to its first 1023 bytes,
 * and the loader opened that path, another file (here one that exists, setting rdio_system_id). An include whose path
 * does not fit is an invalid include: skipped with a warning naming its line, never opened cut; --validate-config
 * reports an error on it. POSIX only: a 1023-byte path needs long directory names.
 */
int
test_include_path_longer_than_its_buffer_is_skipped(void) {
    char base[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(base, sizeof base, "dsdneo_long_include") == nullptr) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    /* Directories of 200 bytes, then a file name, so the file's path is exactly 1023 bytes. */
    const size_t want = 1023U;
    std::string dir = base;
    std::vector<std::string> made;
    int rc = 0;
    while (want - dir.size() - 1U > 255U) {
        dir += "/" + std::string(200U, 'd');
        if (dsd_mkdir(dir.c_str(), 0700) != 0) {
            DSD_FPRINTF(stderr, "FAIL: mkdir of a long directory failed: %s\n", strerror(errno));
            rc = 1;
            break;
        }
        made.push_back(dir);
    }
    const std::string file = dir + "/" + std::string(want - dir.size() - 1U, 'f');
    FILE* out = rc == 0 ? dsd_fopen_private(file.c_str(), "wb") : nullptr;
    if (out != nullptr) {
        static const char k_included[] = "[recording]\nrdio_system_id = 77\n";
        rc |= fwrite(k_included, 1U, sizeof k_included - 1U, out) != sizeof k_included - 1U ? 1 : 0;
        rc |= fclose(out) != 0 ? 1 : 0;
    } else {
        rc = 1;
    }
    char root[DSD_TEST_PATH_MAX];
    if (rc == 0 && file.size() == want
        && rt_write_temp("include = \"" + file + "x\"\n[recording]\nper_call_wav = false\n", root, sizeof root) == 0) {
        dsdneoUserConfig* cfg = rt_new_config();
        config_user_test_log_clear();
        const int load_rc = cfg != nullptr ? dsd_user_config_load(root, cfg) : -1;
        const std::string log = config_user_test_log();
        dsdcfg_diagnostics_t diags;
        DSD_MEMSET(&diags, 0, sizeof diags);
        const int validate_rc = dsd_user_config_validate(root, &diags);
        bool named = false;
        for (int d = 0; d < diags.count; d++) {
            named = named
                    || (diags.items[d].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[d].key, "include") == 0
                        && diags.items[d].line_number == 1);
        }
        dsdcfg_diags_free(&diags);
        if (load_rc != 0 || cfg == nullptr || cfg->rdio_system_id == 77 || log.find("include") == std::string::npos
            || validate_rc != -1 || !named) {
            DSD_FPRINTF(stderr,
                        "FAIL: an include path of 1024 bytes: load rc %d, the cut path %s, %s, --validate-config %d "
                        "(error on its line %d)\n",
                        load_rc, cfg != nullptr && cfg->rdio_system_id == 77 ? "opened" : "not opened",
                        log.find("include") == std::string::npos ? "no warning" : "warned", validate_rc, named ? 1 : 0);
            rc = 1;
        }
        free(cfg);
        (void)remove(root);
    } else {
        rc = 1;
    }
    (void)remove(file.c_str());
    for (auto it = made.rbegin(); it != made.rend(); ++it) {
        (void)remove(it->c_str());
    }
    (void)remove(base);
    return rc;
}

/* Long directories under @p base (each made appended to @p made), and the path of a file in the last that is @p want
   bytes long, which is never made: a system whose paths hold at most 1023 bytes (macOS) could not make a longer one,
   and an include of it is refused before it is opened. "" on failure. */
std::string
rt_long_include_path(const std::string& base, size_t want, std::vector<std::string>* made, std::string* dir_out) {
    std::string dir = base;
    while (want - dir.size() - 1U > 255U) {
        dir += "/" + std::string(200U, 'd');
        if (dsd_mkdir(dir.c_str(), 0700) != 0) {
            DSD_FPRINTF(stderr, "FAIL: mkdir of a long directory failed: %s\n", strerror(errno));
            return "";
        }
        made->push_back(dir);
    }
    *dir_out = dir;
    return dir + "/" + std::string(want - dir.size() - 1U, 'f');
}

/* @p root loaded and validated: 0 when the include on its line 1 was skipped with a warning naming the include and its
   length, never opened, and --validate-config reported that error on that line. */
int
rt_expect_include_skipped(const char* label, const char* root) {
    dsdneoUserConfig* cfg = rt_new_config();
    if (cfg == nullptr) {
        return 1;
    }
    config_user_test_log_clear();
    const int load_rc = dsd_user_config_load(root, cfg);
    const std::string log = config_user_test_log();
    dsdcfg_diagnostics_t diags;
    DSD_MEMSET(&diags, 0, sizeof diags);
    const int validate_rc = dsd_user_config_validate(root, &diags);
    bool named = false;
    for (int d = 0; d < diags.count; d++) {
        named = named
                || (diags.items[d].level == DSDCFG_DIAG_ERROR && strcmp(diags.items[d].key, "include") == 0
                    && diags.items[d].line_number == 1
                    && strstr(diags.items[d].message, "longer than 1023 bytes") != nullptr);
    }
    dsdcfg_diags_free(&diags);
    const bool warned = log.find("line 1") != std::string::npos && log.find("include") != std::string::npos
                        && log.find("longer than 1023 bytes") != std::string::npos;
    int rc = 0;
    if (load_rc != 0 || cfg->rdio_system_id == 77 || !warned || validate_rc != -1 || !named) {
        DSD_FPRINTF(stderr, "FAIL: %s: load rc %d, the include %s, %s, --validate-config %d (error on its line %d)\n",
                    label, load_rc, cfg->rdio_system_id == 77 ? "opened" : "not opened",
                    warned ? "warned" : "no warning naming its line", validate_rc, named ? 1 : 0);
        rc = 1;
    }
    free(cfg);
    return rc;
}

/*
 * Issue #1027 follow-up: an include whose path fits its buffer but resolves (after $VAR or ~ expansion, or joined to
 * the including file's directory) to a path longer than the loader's 1024-byte buffer was skipped silently, while
 * --validate-config, resolving into 2048 bytes, opened it and reported nothing. Both passes now resolve into the same
 * buffer, and the loader warns naming the including file and line, as --validate-config reports an error there.
 */
int
test_include_resolving_past_its_buffer_is_skipped(void) {
    char base[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(base, sizeof base, "dsdneo_long_include") == nullptr) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    std::vector<std::string> made;
    std::string dir;
    /* The include names a file it never opens: none is made (macOS could not make it). */
    const std::string file = rt_long_include_path(base, 1034U, &made, &dir);
    int rc = file.empty() ? 1 : 0;
    const std::string name = file.empty() ? std::string() : file.substr(dir.size() + 1U);
    char root[DSD_TEST_PATH_MAX];
    if (rc == 0) {
        (void)dsd_test_setenv("DSDNEO_RT_LONG_DIR", dir.c_str(), 1);
        if (rt_write_temp("include = \"$DSDNEO_RT_LONG_DIR/" + name + "\"\n", root, sizeof root) == 0) {
            rc |= rt_expect_include_skipped("an include expanding to 1034 bytes", root);
            (void)remove(root);
        } else {
            rc = 1;
        }
        (void)dsd_test_unsetenv("DSDNEO_RT_LONG_DIR");
        /* A relative include, joined to the including file's directory. */
        const std::string relative_root = dir + "/r.ini";
        FILE* out = dsd_fopen_private(relative_root.c_str(), "wb");
        if (out != nullptr) {
            const std::string text = "include = \"" + name + "\"\n";
            rc |= fwrite(text.data(), 1U, text.size(), out) != text.size() ? 1 : 0;
            rc |= fclose(out) != 0 ? 1 : 0;
            rc |= rt_expect_include_skipped("a relative include resolving to 1034 bytes", relative_root.c_str());
            (void)remove(relative_root.c_str());
        } else {
            rc = 1;
        }
    }
    for (auto it = made.rbegin(); it != made.rend(); ++it) {
        (void)remove(it->c_str());
    }
    (void)remove(base);
    return rc;
}
#endif

} // namespace

int
config_round_trip_tests(void) {
    int rc = 0;
    rc |= test_digital_resample_saves_its_effective_name();
    rc |= test_digital_resample_saved_for_every_source();
    rc |= test_digital_resample_always_named();
    rc |= test_validate_accepts_an_empty_digital_resample();
    rc |= test_pcm_snapshot_keeps_digital_resample();
    rc |= test_retained_digital_resample_follows_what_runs();
    rc |= test_quoted_text_keys_read_back();
    rc |= test_raw_rtl_serial_the_loader_refuses();
    rc |= test_path_keys_refuse_what_the_loader_expands();
    rc |= test_snapshot_values_held_whole();
    rc |= test_retained_input_never_holds_an_unholdable_mark();
    rc |= test_replaced_key_drops_its_unholdable_mark();
    rc |= test_live_frequency_clears_the_overlong_mark();
    rc |= test_refused_airspy_selection_stays_refused();
    rc |= test_corrected_airspy_serial_clears_its_refusal();
    rc |= test_raw_invalid_airspy_serial_keeps_the_refusal();
    rc |= test_loader_refuses_text_longer_than_its_field();
    rc |= test_invalid_line_diagnostic_names_the_refusing_keys();
    rc |= test_include_expanding_to_nothing_is_not_overlong();
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= test_include_path_longer_than_its_buffer_is_skipped();
    rc |= test_include_resolving_past_its_buffer_is_skipped();
#endif
    return rc;
}
