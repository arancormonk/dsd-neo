// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/log.h>
#include <initializer_list>
#include <stdio.h>
#include "test_support.h"

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            DSD_FPRINTF(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                        \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

static void
test_roundtrip() {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "airspy-config");
    CHECK(fd >= 0);
    const char text[] = "[input]\nsource=airspy\nairspy_serial=0123456789ABCDEF\nrtl_freq=851.375M\n"
                        "airspy_gain_mode=manual\nairspy_lna_gain=12\nairspy_bias_tee=true\n";
    CHECK(dsd_write(fd, text, sizeof text - 1) == (int)(sizeof text - 1));
    CHECK(dsd_close(fd) == 0);
    static dsdneoUserConfig config;
    CHECK(dsd_user_config_load(path, &config) == 0);
    CHECK(config.input_source == DSDCFG_INPUT_AIRSPY && config.airspy.lna_gain == 12 && config.airspy.bias_tee == 1);
    CHECK(dsd_user_config_save_atomic(path, &config) == 0);
    static dsdneoUserConfig saved;
    CHECK(dsd_user_config_load(path, &saved) == 0);
    CHECK(saved.airspy.gain_mode == DSD_AIRSPY_MANUAL && saved.airspy.sample_rate == 0);
    CHECK(strcmp(saved.airspy.serial, "0123456789ABCDEF") == 0);
    static dsd_opts configured;
    static dsd_state state;
    dsd_apply_user_config_to_opts(&saved, &configured, &state);
    CHECK(dsd_opts_audio_in_dev_is_airspy_spec(configured.audio_in_dev));
    CHECK(configured.airspy.lna_gain == 12 && configured.rtlsdr_center_freq == 851375000);
    CHECK(dsd_airspy_config_set(&configured.airspy, "airspy_serial", "FEDCBA9876543210") == 0);
    CHECK(dsd_normalize_airspy_input_spec(&configured) == 0);
    CHECK(strcmp(configured.airspy.serial, "FEDCBA9876543210") == 0);
    CHECK(remove(path) == 0);
    /* A different CLI override cannot erase an invalid explicit INI selector. */
    saved.airspy_invalid = 1;
    dsd_apply_user_config_to_opts(&saved, &configured, &state);
    CHECK(dsd_airspy_config_set(&configured.airspy, "airspy_sample_rate", "auto") == 0);
    CHECK(dsd_normalize_airspy_input_spec(&configured) != 0);
}

static char last_warning[1024];
static char last_error[1024];

static void
capture_log(dsd_neo_log_level_t level, const char* text, void*) {
    if (level == LOG_LEVEL_WARN) {
        DSD_SNPRINTF(last_warning, sizeof last_warning, "%s", text);
    } else if (level == LOG_LEVEL_ERROR) {
        DSD_SNPRINTF(last_error, sizeof last_error, "%s", text);
    }
}

static void
test_snapshot_threshold() {
    static dsd_opts opts;
    static dsd_state state;
    static dsdneoUserConfig cfg;
    dsd_airspy_config_defaults(&opts.airspy);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "airspy");
    opts.input_warn_db = -55.0;
    dsd_snapshot_opts_to_user_config(&opts, &state, &cfg);
    CHECK(cfg.input_warn_db_is_set && fabs(cfg.input_warn_db - (-55.0)) < 1e-9);
    FILE* out = tmpfile();
    CHECK(out != NULL);
    dsd_user_config_render_ini(&cfg, out);
    CHECK(fseek(out, 0, SEEK_SET) == 0);
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof line, out)) {
        found |= strstr(line, "input_warn_db = -55.0") != NULL;
    }
    CHECK(fclose(out) == 0);
    CHECK(found);
}

static bool
renders_line(const dsdneoUserConfig* cfg, const char* want) {
    FILE* out = tmpfile();
    CHECK(out != NULL);
    dsd_user_config_render_ini(cfg, out);
    CHECK(fseek(out, 0, SEEK_SET) == 0);
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof line, out)) {
        found |= strstr(line, want) != NULL;
    }
    CHECK(fclose(out) == 0);
    return found;
}

/* Issue #1174: an Airspy takes no frequency correction. A start on one runs none, whatever its config or the options
   before it name, and a save of the session writes no rtl_ppm; the [input] an I/Q replay keeps for its save is written
   as the file had it. A SoapySDR input keeps both. A frequency that cannot be read stays none at the start, which the
   receiver refuses. */
static void
test_no_correction() {
    static dsdneoUserConfig config;
    dsd_user_config_init(&config);
    CHECK(dsd_user_config_apply_section(&config, "input") == 1);
    CHECK(dsd_user_config_apply_key(&config, "input", "source", "airspy") == 1);
    CHECK(dsd_user_config_apply_key(&config, "input", "rtl_ppm", "5") == 1);
    CHECK(dsd_user_config_apply_key(&config, "input", "rtl_freq", "not a frequency") == 1);
    static dsd_opts opts;
    static dsd_state state;
    static dsdneoUserConfig saved;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_ppm_error = 7;
    opts.rtlsdr_center_freq = 850000000;
    dsd_apply_user_config_to_opts(&config, &opts, &state);
    CHECK(opts.rtlsdr_ppm_error == 0 && opts.rtlsdr_center_freq == 0);
    opts.rtlsdr_ppm_error = 7; /* as another input's spec left it, before the receiver answers */
    dsd_snapshot_opts_to_user_config(&opts, &state, &saved);
    CHECK(saved.input_source == DSDCFG_INPUT_AIRSPY && !saved.rtl_ppm_is_set);
    CHECK(!renders_line(&saved, "rtl_ppm"));

    CHECK(dsd_user_config_retain_input(&state, &config) == 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "iqreplay:capture.json");
    dsd_snapshot_opts_to_user_config(&opts, &state, &saved);
    CHECK(saved.input_source == DSDCFG_INPUT_AIRSPY && saved.rtl_ppm == 5);
    CHECK(renders_line(&saved, "rtl_ppm = 5"));
    dsd_user_config_forget_retained_input(&state);

    CHECK(dsd_user_config_apply_key(&config, "input", "source", "soapy") == 1);
    dsd_apply_user_config_to_opts(&config, &opts, &state);
    CHECK(opts.rtlsdr_ppm_error == 5);
    dsd_snapshot_opts_to_user_config(&opts, &state, &saved);
    CHECK(renders_line(&saved, "rtl_ppm = 5"));
}

static void
test_invalid_config() {
    const char* invalid[] = {"airspy_vga_gain=99",     "airspy_lna_agc=2",     "airspy_bias_tee=maybe",
                             "airspy_sample_rate=100", "airspy_gain_mode=bad", "airspy_serial=bad"};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        char path[DSD_TEST_PATH_MAX];
        int fd = dsd_test_mkstemp(path, sizeof path, "airspy-invalid");
        CHECK(fd >= 0);
        char text[256];
        int n = DSD_SNPRINTF(text, sizeof text, "[input]\nsource=airspy\nairspy_vga_gain=5\n%s\n", invalid[i]);
        CHECK(dsd_write(fd, text, (size_t)n) == n);
        CHECK(dsd_close(fd) == 0);
        static dsdneoUserConfig cfg;
        last_warning[0] = '\0';
        CHECK(dsd_user_config_load(path, &cfg) == 0);
        char key[80];
        DSD_SNPRINTF(key, sizeof key, "%s", invalid[i]);
        *strchr(key, '=') = '\0';
        CHECK(strstr(last_warning, key) != NULL);
        CHECK(strstr(last_warning, strchr(invalid[i], '=') + 1) != NULL);
        CHECK(cfg.airspy.vga_gain == 5);
        dsdcfg_diagnostics_t diags;
        dsdcfg_diags_init(&diags);
        (void)dsd_user_config_validate(path, &diags);
        CHECK(diags.count > 0);
        bool diagnosed = false;
        for (int j = 0; j < diags.count; ++j) {
            diagnosed |= strcmp(diags.items[j].key, key) == 0;
        }
        CHECK(diagnosed);
        dsdcfg_diags_free(&diags);
        static dsd_opts opts;
        static dsd_state state;
        dsd_apply_user_config_to_opts(&cfg, &opts, &state);
        if (strcmp(key, "airspy_serial") == 0) {
            last_error[0] = '\0';
            CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
            CHECK(strstr(last_error, "airspy_serial") != NULL);
            CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_vga_gain", "6") == 0);
            CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
            DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "airspy:serial=0123456789ABCDEF:851M");
            CHECK(dsd_normalize_airspy_input_spec(&opts) == 0);
            CHECK(opts.airspy_config_error == 0);
        } else {
            CHECK(dsd_normalize_airspy_input_spec(&opts) == 0);
        }
        CHECK(remove(path) == 0);
    }
}

static void
test_forgiving_tail() {
    static dsd_opts opts;
    dsd_airspy_config_defaults(&opts.airspy);

    const struct {
        const char* spec;
        int bandwidth;
        int volume;
        const char* warning_field;
    } cases[] = {{"airspy:851.375M:25:0:2", 48, 2, "bandwidth"},  {"airspy:851.375M:12:0:0", 12, 0, ""},
                 {"airspy:851.375M:24:-55.5:9", 24, 3, "volume"}, {"airspy:851.375M:24::-1", 24, 0, "volume"},
                 {"airspy:851.375M:extra::bad", 48, 0, "volume"}, {"airspy:851.375M:24::2", 24, 2, ""}};

    for (const auto& c : cases) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", c.spec);
        double old_sql = opts.rtl_squelch_level;
        last_warning[0] = '\0';
        CHECK(dsd_normalize_airspy_input_spec(&opts) == 0);
        CHECK(opts.rtlsdr_center_freq == 851375000 && opts.rtl_dsp_bw_khz == c.bandwidth
              && opts.rtl_volume_multiplier == c.volume);
        CHECK(strstr(last_warning, c.warning_field) != NULL);
        /* An empty squelch field leaves the squelch as it was. */
        if (strstr(c.spec, "::")) {
            CHECK(fabs(opts.rtl_squelch_level - old_sql) < 1e-12 && strstr(last_warning, "squelch") == NULL);
        }
    }

    /* Issue #899 B14: the squelch field is no part of the forgiving tail: one --squelch refuses fails the spec, naming
       the field, as on rtl:, rtltcp: and soapy: (it was skipped with a warning), and the spec changes nothing. */
    for (const char* spec : {"airspy:851.375M:24:bad:2", "airspy:851.375M:24:nan:2", "airspy:851.375M:24:auto+31:2",
                             "airspy:851.375M:extra:bad:bad"}) {
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
        opts.rtl_squelch_margin_db = 12;
        opts.rtl_volume_multiplier = 1;
        opts.rtlsdr_center_freq = 155340000U;
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", spec);
        last_error[0] = '\0';
        CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
        CHECK(strstr(last_error, "squelch field") != NULL);
        CHECK(strcmp(opts.audio_in_dev, spec) == 0 && opts.rtlsdr_center_freq == 155340000U
              && opts.rtl_volume_multiplier == 1 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE
              && opts.rtl_squelch_margin_db == 12);
    }
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
}

/* Issue #806 BUG-4: --validate-config and the startup's config apply agree on an Airspy at a 72 kHz DSP bandwidth
   decoding TETRA. The validator said nothing while the startup fell back to 48 kHz with a warning (and TETRA decoded
   nothing); now the apply and the Airspy spec normalization keep 72 kHz, which the live rate step lands the Airspy's
   capture rate on, with no word. For a width the bandwidth cannot filter this checks the validator's error and that
   the apply keeps the 24 kHz the startup check holds it to; that the startup itself refuses it, with the validator's
   text, is RUNTIME_AIRSPY_CONFIG_WIDTH_STARTUP's (tests/cmake/RunCliSmoke.cmake). */
static void
test_validate_agrees_with_startup() {
    static const struct {
        const char* ini;
        int want_bw_khz;
        int want_errors;
    } cases[] = {
        {"[input]\nsource = \"airspy\"\nrtl_freq = \"851000000\"\nrtl_bw_khz = 72\n[mode]\ndecode = \"tetra\"\n", 72,
         0},
        {"[input]\nsource = \"airspy\"\nrtl_bw_khz = 72\n[mode]\ndecode = \"analog\"\n", 72, 0},
        {"[input]\nsource = \"airspy\"\nrtl_bw_khz = 24\n[mode]\ndecode = \"analog\"\n[analog]\n"
         "nfm_bandwidth_hz = 25000\n",
         24, 1},
    };

    for (const auto& c : cases) {
        char path[DSD_TEST_PATH_MAX];
        int fd = dsd_test_mkstemp(path, sizeof path, "airspy-validate");
        CHECK(fd >= 0);
        const size_t len = strlen(c.ini);
        CHECK(dsd_write(fd, c.ini, len) == (int)len);
        CHECK(dsd_close(fd) == 0);
        dsdcfg_diagnostics_t diags;
        dsdcfg_diags_init(&diags);
        (void)dsd_user_config_validate(path, &diags);
        CHECK(diags.error_count == c.want_errors && diags.warning_count == 0);
        dsdcfg_diags_free(&diags);

        static dsdneoUserConfig cfg;
        static dsd_opts opts;
        static dsd_state state;
        CHECK(dsd_user_config_load(path, &cfg) == 0);
        dsd_apply_user_config_to_opts(&cfg, &opts, &state);
        last_warning[0] = '\0';
        CHECK(dsd_normalize_airspy_input_spec(&opts) == 0);
        CHECK(opts.rtl_dsp_bw_khz == c.want_bw_khz && last_warning[0] == '\0');
        CHECK(remove(path) == 0);
    }
}

int
main(int argc, char** argv) {
    dsd_neo_log_set_tap(capture_log, NULL);
    if (argc > 1) {
        if (strcmp(argv[1], "M1") == 0) {
            test_snapshot_threshold();
        }
        if (strcmp(argv[1], "M2") == 0) {
            test_invalid_config();
        }
        if (strcmp(argv[1], "B4") == 0) {
            test_forgiving_tail();
        }
        return 0;
    }
    test_snapshot_threshold();
    test_no_correction();
    test_invalid_config();
    test_forgiving_tail();
    test_validate_agrees_with_startup();
    test_roundtrip();
    static dsd_opts opts;
    dsd_airspy_config_defaults(&opts.airspy);
    CHECK(opts.airspy.sensitivity_gain == 10 && !opts.airspy.bias_tee);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_gain_mode", "manual") == 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_lna_gain", "15") == 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_lna_gain", "16") != 0 && opts.airspy.lna_gain == 15);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_bias_tee", "true") == 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_bias_tee", "2") != 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_sample_rate", "10000000") == 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_sample_rate", "10000001") != 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_sample_rate", "auto") == 0 && opts.airspy.sample_rate == 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_serial", "1234") != 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_lna_gain", "auto") != 0);
    CHECK(dsd_airspy_config_set(&opts.airspy, "airspy_sample_rate", "true") != 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:0:3");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == 24 && opts.rtl_volume_multiplier == 3
          && dsd_squelch_is_off(opts.rtl_squelch_level));

    /* The squelch field takes the squelch grammar's words too (issue #518 follow-up): auto[+N] keeps the level for a
       switch back, off is off, and --squelch wins over the field. */
    opts.rtl_squelch_level = 1e-6;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:auto+6:2");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO
          && opts.rtl_squelch_margin_db == 6 && fabs(opts.rtl_squelch_level - 1e-6) < 1e-15);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:off:2");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL
          && dsd_squelch_is_off(opts.rtl_squelch_level));
    /* Issue #899 B14: a positive number is a linear mean power, as --squelch reads it (301 and up were refused). */
    for (double linear : {301.0, 500.0}) {
        last_warning[0] = '\0';
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "airspy:851.375M:24:%.0f:2", linear);
        CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && last_warning[0] == '\0'
              && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL && fabs(opts.rtl_squelch_level - linear) < 1e-9);
    }
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:-65.5:2");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0
          && fabs(opts.rtl_squelch_level - dsd_squelch_level_from_sql(-65.5)) < 1e-15);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:off:2");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && dsd_squelch_is_off(opts.rtl_squelch_level));
    opts.rtl_squelch_cli_set = 1;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851.375M:24:auto:2");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL);
    opts.rtl_squelch_cli_set = 0;

    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:serial=0123456789abcdef:851.375M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0);
    CHECK(opts.audio_in_type == AUDIO_IN_RTL && opts.rtlsdr_center_freq == 851375000);
    CHECK(strcmp(opts.audio_in_dev, "airspy:serial=0123456789abcdef") == 0);
    CHECK(!dsd_opts_source_uses_effective_input_rate(&opts));
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:serial=invalid:851M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:23M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:1701M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) != 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:851M:extra");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == 48);

    /* Issue #806: an Airspy runs every selectable DSP bandwidth, 72 kHz included (the live rate step lands its capture
       rate on it), so the spec's field and a bandwidth in force from another input or a preset (-fT's 72 kHz, BUG-3:
       it ran 48 kHz with a warning that blamed a bandwidth the user never set) are kept, with no warning. Only a
       bandwidth no input takes falls back to 48 kHz, and says so. */
    for (int bw : {4, 6, 8, 12, 16, 24, 48, 72}) {
        last_warning[0] = '\0';
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "airspy:420.1M:%d:0:2", bw);
        CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == bw && last_warning[0] == '\0');
        CHECK(opts.rtl_dsp_bw_source == DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
    last_warning[0] = '\0';
    dsd_opts_set_rtl_dsp_bw(&opts, 72, DSD_RTL_DSP_BW_SOURCE_PRESET);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:420.1M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == 72 && last_warning[0] == '\0');
    CHECK(opts.rtl_dsp_bw_source == DSD_RTL_DSP_BW_SOURCE_PRESET);
    last_warning[0] = '\0';
    opts.rtl_dsp_bw_khz = 24;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:420.1M");
    CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == 24 && last_warning[0] == '\0');
    for (int bw : {96, 25, 0}) {
        last_warning[0] = '\0';
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "airspy:420.1M:%d:0:2", bw);
        CHECK(dsd_normalize_airspy_input_spec(&opts) == 0 && opts.rtl_dsp_bw_khz == 48);
        char want[64];
        DSD_SNPRINTF(want, sizeof want, "Airspy bandwidth %d kHz is unsupported; using 48 kHz.", bw);
        CHECK(strstr(last_warning, want) != NULL);
    }
    return 0;
}
