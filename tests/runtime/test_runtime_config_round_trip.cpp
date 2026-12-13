// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1027 D7: what a save writes, a load reads back. Part of RUNTIME_CONFIG_USER (config_round_trip_tests()).
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "config_round_trip_tests.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "test_support.h"

namespace {

std::string g_rt_log;

void
rt_capture_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (text != nullptr) {
        g_rt_log += text;
    }
}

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

/* What dsd_user_config_render_ini() writes for @p cfg. */
std::string
rt_render(const dsdneoUserConfig* cfg) {
    std::string text;
    FILE* tmp = tmpfile();
    if (tmp == nullptr) {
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

/* A raw I/Q stream [input], as the API's config_apply builds one key by key. */
void
rt_iq_stream_input(dsdneoUserConfig* cfg) {
    dsd_user_config_init(cfg);
    (void)dsd_user_config_apply_section(cfg, "input");
    (void)dsd_user_config_apply_key(cfg, "input", "source", "iqtcp");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_host", "127.0.0.1");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_port", "1234");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_rate", "240000");
    (void)dsd_user_config_apply_key(cfg, "input", "iq_format", "cs16");
}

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
        {"ifaudio", "if_freq", "851375000"},
    };

    int rc = 0;
    for (const auto& c : cases) {
        dsd_user_config_init(cfg);
        (void)dsd_user_config_apply_section(cfg, "input");
        if (c.source != nullptr) {
            (void)dsd_user_config_apply_key(cfg, "input", "source", c.source);
        }
        (void)dsd_user_config_apply_key(cfg, "input", c.key, c.value);
        if (c.source != nullptr && strcmp(c.source, "iqtcp") == 0) {
            rt_iq_stream_input(cfg);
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
    static dsd_opts opts;
    static dsd_state state;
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
            const char* want = mode == 1 ? "digital_resample = \"on\"\n" : "digital_resample = \"off\"\n";
            const size_t lines = rt_count(text, "digital_resample");
            if (!snap->has_input || (mode == 0 ? lines != 0U : (lines != 1U || rt_count(text, want) != 1U))) {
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
 * Issue #1027 B28: a patch that names digital_resample empty (the API's config_apply resetting it to auto, which the
 * session then runs) resets a replay's retained policy too: the merge could not tell the empty value from an omitted
 * key, so the save kept off. A patch naming only input_warn_db keeps the retained policy.
 */
int
test_retained_digital_resample_reset(void) {
    static dsd_state state;
    dsdneoUserConfig* retained = rt_new_config();
    dsdneoUserConfig* patch = rt_new_config();
    dsdneoUserConfig* held = rt_new_config();
    if (retained == nullptr || patch == nullptr || held == nullptr) {
        free(retained);
        free(patch);
        free(held);
        return 1;
    }
    int rc = 0;
    for (int reset = 1; reset >= 0; reset--) {
        DSD_MEMSET(&state, 0, sizeof state);
        rt_iq_stream_input(retained);
        (void)dsd_user_config_apply_key(retained, "input", "digital_resample", "off");
        rc |= dsd_user_config_retain_input(&state, retained) != 0 ? 1 : 0;
        dsd_user_config_init(patch);
        (void)dsd_user_config_apply_section(patch, "input");
        if (reset) {
            (void)dsd_user_config_apply_key(patch, "input", "digital_resample", "");
        } else {
            (void)dsd_user_config_apply_key(patch, "input", "input_warn_db", "-30");
        }
        rc |= dsd_user_config_merge_retained_input(&state, patch) != 0 ? 1 : 0;
        DSD_MEMSET(held, 0, sizeof *held);
        const int got = dsd_user_config_retained_input(&state, held);
        const int saves = dsd_user_config_digital_resample_after(held, -1);
        const int want = reset ? 0 : 2;
        if (!got || saves != want) {
            DSD_FPRINTF(stderr, "FAIL: retained digital_resample %s: the save holds %d, want %d\n",
                        reset ? "reset to empty" : "beside input_warn_db", saves, want);
            rc |= 1;
        }
        dsd_state_ext_free_all(&state);
    }
    free(retained);
    free(patch);
    free(held);
    return rc;
}

} // namespace

int
config_round_trip_tests(void) {
    dsd_neo_log_set_tap(rt_capture_log, nullptr);
    int rc = 0;
    rc |= test_digital_resample_saves_its_effective_name();
    rc |= test_digital_resample_saved_for_every_source();
    rc |= test_pcm_snapshot_keeps_digital_resample();
    rc |= test_retained_digital_resample_reset();
    dsd_neo_log_set_tap(nullptr, nullptr);
    return rc;
}
