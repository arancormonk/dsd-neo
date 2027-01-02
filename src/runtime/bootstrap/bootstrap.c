// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/core/wav_recording.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/git_ver.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/scan_options.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbe_release.h"

static void
bootstrap_set_exit_rc(int* out_exit_rc, int rc) {
    if (out_exit_rc) {
        *out_exit_rc = rc;
    }
}

#define DSD_BOOTSTRAP_PATH_MAX 2048

static int
bootstrap_expand_user_config_path(const char* cfg_path, char* resolved, size_t resolved_size, int* out_exit_rc) {
    if (dsd_path_expand_user(cfg_path, resolved, resolved_size) == 0) {
        return 1;
    }
    LOG_ERROR("Config path is empty, invalid, or too long\n");
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 0;
}

static int
bootstrap_open_existing_config_path_for_stderr(const char* cfg_path, char* resolved, size_t resolved_size,
                                               int* out_exit_rc, FILE** out_stream) {
    if (!out_stream) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return 0;
    }
    *out_stream = dsd_path_fopen_user_read_file(cfg_path, resolved, resolved_size);
    if (*out_stream) {
        return 1;
    }
    DSD_FPRINTF(stderr, "Config path must name an existing regular file: %s\n", cfg_path ? cfg_path : "(null)");
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 0;
}

static int
bootstrap_is_ini_path(const char* path) {
    if (!path) {
        return 0;
    }
    size_t n = strlen(path);
    if (n < 4) {
        return 0;
    }
    const char* ext = path + (n - 4);
    return ext[0] == '.' && dsd_strcasecmp(ext + 1, "ini") == 0;
}

typedef struct {
    int enable_config_cli;
    int force_bootstrap_cli;
    int print_config_cli;
    int dump_template_cli;
    int validate_config_cli;
    int strict_config_cli;
    int list_profiles_cli;
    const char* config_path_cli;
    const char* profile_cli;
    const char* validate_path_cli;
    int cfg_path_positional_ini;
    int no_config_cli; /* --no-config: accepted, but it does nothing since config loading became opt-in */
    dsd_start_policy policy;
} bootstrap_cli_args;

static void
bootstrap_disable_autosave(dsd_state* state) {
    state->config_autosave_enabled = 0;
    state->config_autosave_path[0] = '\0';
}

static void
bootstrap_enable_autosave_for_path(dsd_state* state, const char* cfg_path) {
    if (strlen(cfg_path) >= sizeof state->config_autosave_path) {
        /* Not held whole (an explicit path this long is refused before): no autosave through a cut name. */
        LOG_WARN("WARNING: Config autosave is off: the config path is too long to keep.\n");
        bootstrap_disable_autosave(state);
        return;
    }
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", cfg_path);
    /* No autosave through a path naming a variable the session itself sets (issue #947): at exit it may name another
       file than the one loaded. The path stays the session's config, which an explicit save writes. */
    if (dsd_user_config_path_names_session_variable(cfg_path)) {
        LOG_WARN("WARNING: Config autosave is off: %s names a DSD_NEO_ variable, which the session's settings may "
                 "change.\n",
                 cfg_path);
        state->config_autosave_enabled = 0;
        return;
    }
    state->config_autosave_enabled = 1;
}

static int
bootstrap_cli_try_flag(const char* arg, const char* flag, int* out_flag) {
    if (strcmp(arg, flag) != 0) {
        return 0;
    }
    *out_flag = 1;
    return 1;
}

static int
bootstrap_cli_try_config_option(int argc, char** argv, int* i, bootstrap_cli_args* args) {
    if (strcmp(argv[*i], "--config") != 0) {
        return 0;
    }
    args->enable_config_cli = 1;
    if (*i + 1 < argc && argv[*i + 1][0] != '-') {
        args->config_path_cli = argv[++(*i)];
    }
    return 1;
}

static int
bootstrap_cli_try_validate_option(int argc, char** argv, int* i, bootstrap_cli_args* args) {
    if (strcmp(argv[*i], "--validate-config") != 0) {
        return 0;
    }
    args->validate_config_cli = 1;
    if (*i + 1 < argc && argv[*i + 1][0] != '-') {
        args->validate_path_cli = argv[++(*i)];
    }
    return 1;
}

static int
bootstrap_cli_try_profile_option(int argc, char** argv, int* i, bootstrap_cli_args* args) {
    if (strcmp(argv[*i], "--profile") != 0) {
        return 0;
    }
    if (*i + 1 < argc) {
        args->profile_cli = argv[++(*i)];
    }
    return 1;
}

/* The long option at argv[*@p i], a bootstrap option or not, with the value the parser gives it stepped over
   (dsd_cli_long_option_span()): no option's value is ever read as a bootstrap option (issue #931). Nonzero when the
   parser knows it. */
static int
bootstrap_cli_try_skip_long_option(int argc, char** argv, int* i) {
    const int span = dsd_cli_long_option_span(argc, argv, *i);
    if (span <= 0) {
        return 0;
    }
    *i += span - 1;
    return 1;
}

/* A bootstrap option at argv[*@p i], read in place with its value: --config and --validate-config take the next
   argument unless it starts with '-', --profile takes it whatever it is. */
static int
bootstrap_cli_try_own_option(int argc, char** argv, int* i, bootstrap_cli_args* args) {
    const char* arg = argv[*i];
    return bootstrap_cli_try_config_option(argc, argv, i, args)
           || bootstrap_cli_try_validate_option(argc, argv, i, args)
           || bootstrap_cli_try_profile_option(argc, argv, i, args)
           || bootstrap_cli_try_flag(arg, "--interactive-setup", &args->force_bootstrap_cli)
           || bootstrap_cli_try_flag(arg, "--print-config", &args->print_config_cli)
           || bootstrap_cli_try_flag(arg, "--dump-config-template", &args->dump_template_cli)
           || bootstrap_cli_try_flag(arg, "--strict-config", &args->strict_config_cli)
           || bootstrap_cli_try_flag(arg, "--list-profiles", &args->list_profiles_cli)
           || bootstrap_cli_try_flag(arg, "--no-config", &args->no_config_cli);
}

/* Bootstrap's options, read as the parser reads the argv (issue #931): its long-option pass, up to the first "--" that
   is no long option's value, steps over every long option's value by the parser's arity, so a value that reads like a
   bootstrap option ("--rdio-api-key --print-config", "--rdio-api-key --config x.ini") is the value it is, and nothing
   after that "--" is an option. Whether -s gives the file rate is left to getopt itself (opts->input_rate_cli_seen),
   whose own rules (stopping at an operand or not) only it knows. */
static void
bootstrap_parse_cli_args(int argc, char** argv, bootstrap_cli_args* args) {
    if (!args) {
        return;
    }
    DSD_MEMSET(args, 0, sizeof(*args));
    for (int i = 1; i < argc && argv[i] != NULL; i++) {
        if (strcmp(argv[i], "--") == 0) {
            break;
        }
        if (!bootstrap_cli_try_own_option(argc, argv, &i, args)) {
            (void)bootstrap_cli_try_skip_long_option(argc, argv, &i);
        }
    }
}

static void
bootstrap_apply_positional_ini_shortcut(int argc, char** argv, bootstrap_cli_args* args) {
    if (!args || args->enable_config_cli) {
        return;
    }
    if (argc == 2 && argv[1] != NULL && argv[1][0] != '-' && bootstrap_is_ini_path(argv[1])) {
        args->enable_config_cli = 1;
        args->config_path_cli = argv[1];
        args->cfg_path_positional_ini = 1;
    }
}

static int
bootstrap_config_load_requested(const bootstrap_cli_args* args, const char* config_env) {
    return args->enable_config_cli || (config_env && *config_env);
}

static const char*
bootstrap_explicit_config_path_for_load(const bootstrap_cli_args* args, const char* config_env) {
    if (args->config_path_cli && *args->config_path_cli) {
        return args->config_path_cli;
    }
    if (config_env && *config_env) {
        return config_env;
    }
    return NULL;
}

/* The autosave keeps an explicit config path as given, so it must fit whole: DSD_NEO_CONFIG's value as this start read
   it once (@p config_env, @p config_env_too_long; never read again, issue #1043). */
static int
bootstrap_explicit_config_path_fits(const dsd_state* state, const char* cfg_path, const char* config_env,
                                    int config_env_too_long, int* out_exit_rc) {
    const size_t cap = sizeof state->config_autosave_path;
    if (strlen(cfg_path) < cap && (cfg_path != config_env || !config_env_too_long)) {
        return 1;
    }
    LOG_ERROR("Config path is too long (at most %zu bytes)\n", cap - 1U);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 0;
}

/* The --profile name as a message shows it (issue #1037): quoted when it may be printed (dsd_cli_value_is_printable():
   no leading '-', printable ASCII, so never an option the command line swallowed), else "named by --profile". */
static const char*
bootstrap_profile_shown(const bootstrap_cli_args* args, char* buf, size_t buf_size) {
    const char* name = args->profile_cli;
    if (name != NULL && name[0] != '\0' && dsd_cli_value_is_printable(name) && strlen(name) + 3U <= buf_size) {
        DSD_SNPRINTF(buf, buf_size, "'%s'", name);
        return buf;
    }
    return "named by --profile";
}

static int
bootstrap_load_user_config_from_path(const bootstrap_cli_args* args, const char* cfg_path, dsdneoUserConfig* user_cfg) {
    if (args->profile_cli && *args->profile_cli) {
        return dsd_user_config_load_profile(cfg_path, args->profile_cli, user_cfg);
    }
    return dsd_user_config_load(cfg_path, user_cfg);
}

static void
bootstrap_handle_loaded_user_config(dsd_opts* opts, dsd_state* state, const bootstrap_cli_args* args,
                                    int explicit_profile_selected, const dsdneoUserConfig* user_cfg,
                                    int* user_cfg_loaded, const char* cfg_path) {
    dsd_apply_user_config_to_opts_pre_cli(user_cfg, opts, state);
    *user_cfg_loaded = 1;
    /* What a session the command line turns into an I/Q replay saves as its [input] (issue #743). */
    if (dsd_user_config_retain_input(state, user_cfg) != 0) {
        LOG_WARN("WARNING: Out of memory keeping the config's [input]; an I/Q replay session saves none.\n");
    }
    if (explicit_profile_selected) {
        state->config_autosave_enabled = 0;
        LOG_INFO(
            "NOTICE: Autosave disabled for profiled config %s so the profile's settings are not saved into its base "
            "sections.\n",
            cfg_path);
        char shown[96];
        LOG_INFO("NOTICE: Loaded user config from %s (profile: %s)\n", cfg_path,
                 bootstrap_profile_shown(args, shown, sizeof shown));
        return;
    }
    LOG_INFO("NOTICE: Loaded user config from %s\n", cfg_path);
}

/* Why the profile asked for did not load, by the loader's result @p load_rc (issue #1043): the config is not there,
   did not open or read (the loader said why, with the file), or was read whole without the profile. */
static void
bootstrap_report_profile_not_loaded(const bootstrap_cli_args* args, const char* cfg_path, int load_rc) {
    char shown[96];
    const char* name = bootstrap_profile_shown(args, shown, sizeof shown);
    switch (load_rc) {
        case DSD_USER_CONFIG_NOT_FOUND:
            LOG_ERROR("Profile %s not loaded: config file %s does not exist\n", name, cfg_path);
            return;
        case DSD_USER_CONFIG_READ_ERROR:
            LOG_ERROR("Profile %s not loaded: the config could not be read (see above)\n", name);
            return;
        case DSD_USER_CONFIG_OPEN_FAILED:
        case DSD_USER_CONFIG_VERSION_UNSUPPORTED:
            LOG_ERROR("Profile %s not loaded: config file %s could not be read (see above)\n", name, cfg_path);
            return;
        case DSD_USER_CONFIG_PROFILE_NOT_FOUND:
            LOG_ERROR("Profile %s not found in config file %s\n", name, cfg_path);
            return;
        default: LOG_ERROR("Profile %s not loaded from config file %s\n", name, cfg_path); return;
    }
}

static int
bootstrap_handle_failed_user_config_load(dsd_state* state, const bootstrap_cli_args* args,
                                         int explicit_profile_selected, const char* config_env, const char* cfg_path,
                                         int load_rc, int* out_exit_rc) {
    /* A refused device name, or another text value longer than its key holds (issue #1027), stops the start (issue
       #947): the config would open another device or endpoint, or the default one, in place of the one it names. The
       loader said which key; nothing opens and nothing is autosaved. */
    if (load_rc == DSD_USER_CONFIG_DEVICE_NAME_REFUSED) {
        /* --validate-config opens no device: the start goes on without the config, its command line parsed as any
           other, and the validation it asks for (of this file, with its diagnostics, or another) is the run's. Not with
           a --profile (issue #1043): the profile asked for did not load, which stops the start as any profile's load
           failure does, before -h or another one-shot could end it as a success. */
        if (args->validate_config_cli && !explicit_profile_selected) {
            return DSD_BOOTSTRAP_CONTINUE;
        }
        LOG_ERROR("Config %s not loaded: it names an audio device (pulse_source, pulse_sink or if_device) or holds a "
                  "text value longer than its key holds, or a line of such a key (a device, a host or address, a "
                  "SoapySDR key, the DMR port lists, the RadioReference account) too long to read or holding a NUL "
                  "byte, which the loader refuses (see above); not starting.\n",
                  cfg_path);
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    /* A read error is said by the loader, once, with the file it is in (issue #931), as is a config that is there but
       did not open or has another version (issue #1043): none of them is a missing profile. */
    const int read_error = load_rc == DSD_USER_CONFIG_READ_ERROR;
    if (explicit_profile_selected) {
        bootstrap_report_profile_not_loaded(args, cfg_path, load_rc);
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    if (read_error) {
        LOG_WARN("WARNING: Config not loaded: a read error (see above); proceeding without config.\n");
    } else if (load_rc == DSD_USER_CONFIG_OPEN_FAILED || load_rc == DSD_USER_CONFIG_VERSION_UNSUPPORTED) {
        LOG_WARN("WARNING: Config %s not loaded (see above); proceeding without config.\n", cfg_path);
    } else if (load_rc == DSD_USER_CONFIG_NOT_FOUND && state->config_autosave_enabled) {
        LOG_INFO("NOTICE: Config file %s does not exist yet; running without it. A decode run that processes input may "
                 "create it with its settings.\n",
                 cfg_path);
    } else if (load_rc == DSD_USER_CONFIG_NOT_FOUND) {
        LOG_WARN("WARNING: Config file %s does not exist; proceeding without config.\n", cfg_path);
    } else if (args->config_path_cli || config_env || args->enable_config_cli) {
        LOG_WARN("WARNING: Failed to load config file from %s; proceeding without config.\n", cfg_path);
    }
    /* A config that is there but did not load (a read error, a version this build does not know, a file it may not
       open) is the user's, not this session's: the exit autosave would replace it with the session's settings. Only a
       config the loader's own open found not there at all (DSD_USER_CONFIG_NOT_FOUND: ENOENT or ENOTDIR, never a file
       it may not open) is written by the autosave, as a first run's, to that same file. */
    if (load_rc != DSD_USER_CONFIG_NOT_FOUND) {
        bootstrap_disable_autosave(state);
        LOG_WARN("WARNING: Autosave off: %s did not load, so it is left as it is.\n", cfg_path);
    }
    return DSD_BOOTSTRAP_CONTINUE;
}

/* A loaded config whose [input] names an IF key (if_device, if_freq, if_hz, if_spectrum, if_channel) in a section that
   does not name source = "ifaudio" itself (issue #947) stops the start with exit 1, before it applies: the keys belong
   to the IF audio input only. --validate-config reports it instead. 1 when refused. */
static int
bootstrap_refuse_if_keys_without_source(const bootstrap_cli_args* args, const dsdneoUserConfig* cfg,
                                        const char* cfg_path, int* out_exit_rc) {
    const char* key = dsd_user_config_if_keys_refused_key(cfg);
    if (key == NULL || args->validate_config_cli) {
        return 0;
    }
    LOG_ERROR("Config %s not loaded: its [input] names %s, which needs source = \"ifaudio\" in the same section (a "
              "profile names the source again); not starting.\n",
              cfg_path, key);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 1;
}

/* Config loading asked for the default config, and there is no default path: HOME, XDG_CONFIG_HOME or APPDATA unset,
   or a path too long to hold whole (issue #1024: a cut one names another file). A --profile needs the file, so the
   start stops; otherwise it runs without a config, and nothing is autosaved. */
static int
bootstrap_no_default_config_path(const bootstrap_cli_args* args, int explicit_profile_selected, int* out_exit_rc) {
    if (explicit_profile_selected) {
        char shown[96];
        LOG_ERROR("Error: profile %s needs a config file, and there is no default config path (its directory is "
                  "unset or too long).\n",
                  bootstrap_profile_shown(args, shown, sizeof shown));
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    LOG_WARN("WARNING: No default config path (its directory is unset or too long): running without a config, and "
             "nothing is autosaved.\n");
    return DSD_BOOTSTRAP_CONTINUE;
}

/* A --profile run never autosaves (its overlay would be written into the base sections): off as soon as the path is
   recorded, so no refusal after it (a load failure, the IF keys) returns a state with it on (issue #1043). The path is
   kept, as a loaded profile keeps it. */
static void
bootstrap_hold_autosave_for_profile(dsd_state* state, int explicit_profile_selected) {
    if (explicit_profile_selected) {
        state->config_autosave_enabled = 0;
    }
}

/* The option of the bootstrap's own that @p args has, NULL for none. */
static const char*
bootstrap_own_option_given(const bootstrap_cli_args* args) {
    const struct {
        int given;
        const char* option;
    } options[] = {
        {args->enable_config_cli, "--config"},
        {args->profile_cli != NULL, "--profile"},
        {args->no_config_cli, "--no-config"},
        {args->strict_config_cli, "--strict-config"},
        {args->print_config_cli, "--print-config"},
        {args->validate_config_cli, "--validate-config"},
        {args->list_profiles_cli, "--list-profiles"},
        {args->dump_template_cli, "--dump-config-template"},
        {args->force_bootstrap_cli, "--interactive-setup"},
    };

    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
        if (options[i].given) {
            return options[i].option;
        }
    }
    return NULL;
}

/* A start that nobody typed has no say in config files: 1 (said, exit code 1) when its arguments try. */
static int
bootstrap_refuse_own_options(const bootstrap_cli_args* args, int* out_exit_rc) {
    const char* option = args->policy.kind != DSD_START_TYPED ? bootstrap_own_option_given(args) : NULL;
    if (option == NULL) {
        return 0;
    }
    LOG_ERROR("%s is for a command line only, not for a saved system or a listed config.\n", option);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 1;
}

/* The config of a DSD_START_LISTED_CONFIG, whole or not at all. The path is the session's config, which the menus name. */
static int
bootstrap_load_listed_config(dsd_opts* opts, dsd_state* state, const dsd_start_policy* policy,
                             dsdneoUserConfig* user_cfg, int* user_cfg_loaded, int* out_exit_rc) {
    const char* path = policy->config_path != NULL ? policy->config_path : "";
    char shown[DSD_BOOTSTRAP_PATH_MAX];
    if (!bootstrap_expand_user_config_path(path, shown, sizeof shown, out_exit_rc)
        || !bootstrap_explicit_config_path_fits(state, path, "", 0, out_exit_rc)) {
        return DSD_BOOTSTRAP_ERROR;
    }
    const int rc = dsd_user_config_load_whole(path, policy->config_profile, user_cfg);
    if (rc != 0) {
        /* The reason first: who keeps this line may have room for its beginning alone. */
        LOG_ERROR("Config not loaded (%s): %s\n", dsd_user_config_load_failure(rc), shown);
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);
    dsd_apply_user_config_to_opts_pre_cli(user_cfg, opts, state);
    *user_cfg_loaded = 1;
    if (dsd_user_config_retain_input(state, user_cfg) != 0) {
        LOG_WARN("WARNING: Out of memory keeping the config's [input]; an I/Q replay session saves none.\n");
    }
    LOG_INFO("NOTICE: Loaded user config from %s; this session does not save into it.\n", shown);
    return DSD_BOOTSTRAP_CONTINUE;
}

static int
bootstrap_load_user_config_if_requested(dsd_opts* opts, dsd_state* state, const bootstrap_cli_args* args,
                                        const char* config_env, int config_env_too_long, int explicit_profile_selected,
                                        dsdneoUserConfig* user_cfg, int* user_cfg_loaded, int* out_exit_rc) {
    if (!opts || !state || !args || !user_cfg || !user_cfg_loaded) {
        return DSD_BOOTSTRAP_ERROR;
    }
    if (!bootstrap_config_load_requested(args, config_env)) {
        bootstrap_disable_autosave(state);
        return DSD_BOOTSTRAP_CONTINUE;
    }

    char resolved_cfg_path[DSD_BOOTSTRAP_PATH_MAX];
    int load_rc = -1;
    const char* explicit_cfg_path = bootstrap_explicit_config_path_for_load(args, config_env);
    const char* cfg_path = NULL;
    if (explicit_cfg_path) {
        if (!bootstrap_expand_user_config_path(explicit_cfg_path, resolved_cfg_path, sizeof resolved_cfg_path,
                                               out_exit_rc)) {
            return DSD_BOOTSTRAP_ERROR;
        }
        if (!bootstrap_explicit_config_path_fits(state, explicit_cfg_path, config_env, config_env_too_long,
                                                 out_exit_rc)) {
            return DSD_BOOTSTRAP_ERROR;
        }
        /* The loader and the exit autosave each expand the path as given once, as this did (the file the log names):
           the file whose open says whether it is there is the file the autosave writes, never one a second expansion
           of an expanded name reaches (`$A` holding `$B`). */
        cfg_path = resolved_cfg_path;
        bootstrap_enable_autosave_for_path(state, explicit_cfg_path);
        bootstrap_hold_autosave_for_profile(state, explicit_profile_selected);
        load_rc = bootstrap_load_user_config_from_path(args, explicit_cfg_path, user_cfg);
    } else {
        const char* default_cfg_path = dsd_user_config_default_path();
        if (!default_cfg_path || !*default_cfg_path) {
            return bootstrap_no_default_config_path(args, explicit_profile_selected, out_exit_rc);
        }
        cfg_path = default_cfg_path;
        bootstrap_enable_autosave_for_path(state, cfg_path);
        bootstrap_hold_autosave_for_profile(state, explicit_profile_selected);
        load_rc = bootstrap_load_user_config_from_path(args, default_cfg_path, user_cfg);
    }

    if (load_rc == 0) {
        if (bootstrap_refuse_if_keys_without_source(args, user_cfg, cfg_path, out_exit_rc)) {
            return DSD_BOOTSTRAP_ERROR;
        }
        bootstrap_handle_loaded_user_config(opts, state, args, explicit_profile_selected, user_cfg, user_cfg_loaded,
                                            cfg_path);
        return DSD_BOOTSTRAP_CONTINUE;
    }

    if (load_rc == DSD_USER_CONFIG_DEVICE_NAME_REFUSED) {
        bootstrap_disable_autosave(state); /* the start stops: nothing may write the file it refused */
    }
    return bootstrap_handle_failed_user_config_load(state, args, explicit_profile_selected, config_env, cfg_path,
                                                    load_rc, out_exit_rc);
}

/* DSD_NEO_CONFIG as this start reads it, once (issue #1043): its value, NULL when unset or empty, and whether it is
   longer than a config path the start keeps (the autosave's). Every check and the load use this one read, so no
   later value, and no other snapshot, mixes in. */
typedef struct {
    char text[DSD_ENV_PATH_MAX];
    const char* path;
    int too_long;
} bootstrap_config_env;

/* The config of a start, by what the start comes from. */
static int
bootstrap_load_start_config(dsd_opts* opts, dsd_state* state, const bootstrap_cli_args* args,
                            const bootstrap_config_env* env, int explicit_profile_selected, dsdneoUserConfig* user_cfg,
                            int* user_cfg_loaded, int* out_exit_rc) {
    if (args->policy.kind == DSD_START_LISTED_CONFIG) {
        return bootstrap_load_listed_config(opts, state, &args->policy, user_cfg, user_cfg_loaded, out_exit_rc);
    }
    return bootstrap_load_user_config_if_requested(opts, state, args, env->path, env->too_long,
                                                   explicit_profile_selected, user_cfg, user_cfg_loaded, out_exit_rc);
}

static int
bootstrap_parse_runtime_args(dsd_opts* opts, dsd_state* state, int argc, char** argv, int cfg_path_positional_ini,
                             const dsdneoUserConfig* user_cfg, int user_cfg_loaded, int* argc_effective,
                             int* out_exit_rc) {
    int parse_exit_rc = 1;
    const int parse_argc = cfg_path_positional_ini ? 1 : argc;
    opts->input_rate_cli_seen = 0; /* set by getopt's -s (issue #931) */
    int parse_rc = dsd_parse_args(parse_argc, argv, opts, state, argc_effective, &parse_exit_rc);
    if (parse_rc == DSD_PARSE_ONE_SHOT) {
        bootstrap_set_exit_rc(out_exit_rc, parse_exit_rc);
        return DSD_BOOTSTRAP_EXIT;
    }
    if (parse_rc == DSD_PARSE_ERROR) {
        bootstrap_set_exit_rc(out_exit_rc, parse_exit_rc);
        return DSD_BOOTSTRAP_ERROR;
    }
    if (parse_rc != DSD_PARSE_CONTINUE) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    /* A -s getopt read keeps its rate; the config's file input rate comes back otherwise. Only the parse's own getopt
       knows which -s it reads: one that stops at the first operand (POSIXLY_CORRECT, MSVC) reads none after it. */
    if (user_cfg_loaded && !opts->input_rate_cli_seen && user_cfg) {
        dsd_finalize_user_config_file_input_after_cli(user_cfg, opts, state);
    }
    /* The config and the command line are both in: say once that a journaled run keeps its uploads (issue #708). */
    (void)dsd_rdio_warn_journal_keeps_uploads(opts, 0);
    return DSD_BOOTSTRAP_CONTINUE;
}

static int
bootstrap_short_arg_consumes_value(char opt) {
    return strchr("stvziodcgnwBCRfmxASMGDLVUKbHXQ@!12567_9kIJ", opt) != NULL;
}

static int
bootstrap_short_arg_disables_inherited_trunk_scan(char opt) {
    return opt == 'C' || opt == 'T' || opt == 'Y' || opt == 'f' || opt == 'i' || opt == 'm' || opt == 'r' || opt == 's';
}

static int
bootstrap_long_arg_disables_inherited_trunk_scan(const char* arg) {
    if (!arg) {
        return 0;
    }
    return strcmp(arg, "--iq-replay") == 0 || strncmp(arg, "--iq-replay=", 12) == 0 || strcmp(arg, "--trunk-scan") == 0
           || strncmp(arg, "--trunk-scan=", 13) == 0 || strcmp(arg, "--trunk-scan-off") == 0
           || strncmp(arg, "--trunk-scan-off=", 17) == 0 || strcmp(arg, "--p25-bandplan") == 0
           || strncmp(arg, "--p25-bandplan=", 15) == 0;
}

static int
bootstrap_clamp_compacted_argc(int compacted_argc, int original_argc) {
    if (compacted_argc < 0) {
        return 0;
    }
    if (compacted_argc > original_argc) {
        return original_argc;
    }
    return compacted_argc;
}

static int
bootstrap_compacted_short_arg_disables_inherited_trunk_scan(const char* arg, int* out_consumes_next) {
    if (out_consumes_next) {
        *out_consumes_next = 0;
    }
    if (!arg) {
        return 0;
    }
    for (int j = 1; arg[j] != '\0'; j++) {
        if (bootstrap_short_arg_disables_inherited_trunk_scan(arg[j])) {
            return 1;
        }
        if (bootstrap_short_arg_consumes_value(arg[j])) {
            if (out_consumes_next && arg[j + 1] == '\0') {
                *out_consumes_next = 1;
            }
            return 0;
        }
    }
    return 0;
}

static int
bootstrap_compacted_arg_disables_inherited_trunk_scan(int argc, char** argv) {
    char** argv_copy = (char**)calloc((size_t)argc + 1U, sizeof(*argv_copy));
    if (!argv_copy) {
        return 1;
    }
    for (int i = 0; i < argc; i++) {
        argv_copy[i] = argv[i];
    }

    int compacted_argc = bootstrap_clamp_compacted_argc(dsd_cli_compact_args(argc, argv_copy), argc);
    int disables = 0;
    for (int i = 1, advance = 1; i < compacted_argc && !disables; i += advance) {
        advance = 1;
        const char* arg = argv_copy[i];
        if (!arg) {
            break;
        }
        if (arg[0] != '-' || arg[1] == '\0') {
            disables = 1;
            break;
        }
        if (arg[1] == '-') {
            /* An unconsumed "--" ends the options: whatever follows it is an operand, a positional input that turns
               the inherited scan off as any other does ("-- --iq-replay" too, issue #931). */
            if (arg[2] == '\0') {
                disables = i + 1 < compacted_argc && argv_copy[i + 1] != NULL;
                break;
            }
            continue;
        }

        int consumes_next = 0;
        if (bootstrap_compacted_short_arg_disables_inherited_trunk_scan(arg, &consumes_next)) {
            disables = 1;
        } else if (consumes_next && i + 1 < compacted_argc) {
            advance = 2;
        }
    }

    free((void*)argv_copy);
    return disables;
}

static int
bootstrap_cli_disables_inherited_trunk_scan(int argc, char** argv, int cfg_path_positional_ini) {
    if (cfg_path_positional_ini || argc <= 1 || !argv) {
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const char* arg = argv[i];
        if (!arg) {
            break;
        }
        /* The options end at a "--" that is no value. The option first (--p25-bandplan takes a free value and
           disables the inherited scan), then its value, by the parser's arity: a token, a key or a file name is any
           text, "--iq-replay" included; the compacted pass below drops it with its option. */
        if (strcmp(arg, "--") == 0) {
            break;
        }
        if (bootstrap_long_arg_disables_inherited_trunk_scan(arg)) {
            return 1;
        }
        if (bootstrap_cli_try_skip_long_option(argc, argv, &i)) {
            continue;
        }
    }
    return bootstrap_compacted_arg_disables_inherited_trunk_scan(argc, argv);
}

static void
bootstrap_apply_trunk_scan_pre_cli_gating(dsd_opts* opts, int argc, char** argv, int cfg_path_positional_ini,
                                          int user_cfg_loaded, int explicit_profile_selected) {
    if (!opts || !user_cfg_loaded || explicit_profile_selected || !opts->trunk_scan_enabled) {
        return;
    }
    if (bootstrap_cli_disables_inherited_trunk_scan(argc, argv, cfg_path_positional_ini)) {
        opts->trunk_scan_enabled = 0;
        opts->trunk_scan_off_by_cli = 1;
    }
}

/* --print-config's copy leaves out what can be a credential (issue #931): the rdio-scanner API key and URL (a URL can
   carry user:password@) and the RadioReference app key, with or without --show-keys, which reveals radio keys only. A
   save renders the full config to a private file (config_write_temp_file()). */
static void
bootstrap_print_config_drop_secrets(dsdneoUserConfig* eff) {
    DSD_SECURE_ZERO(eff->rdio_api_key, sizeof eff->rdio_api_key);
    DSD_SECURE_ZERO(eff->rdio_api_url, sizeof eff->rdio_api_url);
    DSD_SECURE_ZERO(eff->rr_app_key, sizeof eff->rr_app_key);
    if (eff->rr_username[0] == '\0') {
        eff->has_radioreference = 0; /* no empty [radioreference] header saying a key exists */
    }
}

static int bootstrap_refuse_config_file_path_spec(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc);
static int bootstrap_refuse_config_if_audio_without_spec(const dsd_opts* opts, const dsdneoUserConfig* cfg,
                                                         int* out_exit_rc);
static int bootstrap_refuse_if_audio_settings(const dsd_opts* opts, int* out_exit_rc);

/* The effective config, exported. An IF audio input it would run is checked first as the start checks it (issue #947):
   a config whose keys build no IF audio spec, or an IF centre or monitor width its open would refuse, fails the export
   with exit 1 instead of printing what the start would not run; so does a file input whose file_path names another
   input, which the snapshot would otherwise export as that input. A -i or --iq-replay on the command line runs instead
   of the config's input, as at the start. @p cfg is the loaded config, NULL for none. */
static int
bootstrap_handle_print_config(const bootstrap_cli_args* args, dsd_opts* opts, const dsd_state* state,
                              const dsdneoUserConfig* cfg, int* out_exit_rc) {
    if (!args->print_config_cli) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    int if_rc = bootstrap_refuse_config_file_path_spec(opts, cfg, out_exit_rc);
    if (if_rc == DSD_BOOTSTRAP_CONTINUE) {
        if_rc = bootstrap_refuse_config_if_audio_without_spec(opts, cfg, out_exit_rc);
    }
    if (if_rc == DSD_BOOTSTRAP_CONTINUE) {
        if_rc = bootstrap_refuse_if_audio_settings(opts, out_exit_rc);
    }
    if (if_rc != DSD_BOOTSTRAP_CONTINUE) {
        return if_rc;
    }
    int soapy_tuning_applied = 0;
    if (dsd_normalize_soapy_input_spec(opts, &soapy_tuning_applied) != 0) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    /* An RTL-SDR or rtl_tcp spec sets its tuning when the input opens, which --print-config comes before: read it now,
       as the engine will, or the export reports the option defaults instead of the spec's gain, frequency and the rest
       (issue #518 follow-up). A port it refuses fails the export, as it would fail the start. */
    if (dsd_rtl_input_spec_apply(opts) < 0) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    dsdneoUserConfig eff;
    dsd_snapshot_opts_to_user_config(opts, state, &eff);
    bootstrap_print_config_drop_secrets(&eff);
    if (dsd_user_config_render_ini(&eff, stdout) != 0) {
        LOG_ERROR("--print-config: the effective config was not printed\n");
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    bootstrap_set_exit_rc(out_exit_rc, 0);
    return DSD_BOOTSTRAP_EXIT;
}

static int
bootstrap_handle_dump_template(const bootstrap_cli_args* args, int* out_exit_rc) {
    if (!args->dump_template_cli) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    dsd_user_config_render_template(stdout);
    bootstrap_set_exit_rc(out_exit_rc, 0);
    return DSD_BOOTSTRAP_EXIT;
}

/* --validate-config's output for the validation of @p vpath (@p rc, @p diags), and its exit code: 0, 1 for errors, 2 for
   warnings under @p strict. OK only for a validation that passed with nothing to say (issue #1043): one whose
   diagnostics could not all be kept, or that failed with none, says so instead. */
static int
bootstrap_report_validation(const dsdcfg_diagnostics_t* diags, const char* vpath, int rc, int strict) {
    const int said = diags->count > 0 || diags->error_count > 0 || diags->warning_count > 0;
    if (said) {
        dsdcfg_diags_print(diags, stderr, vpath);
    }
    if (diags->dropped > 0) {
        /* Said with no allocation, whatever the path's length: memory just ran out (the path written as it is). */
        char tail[96];
        const int n = DSD_SNPRINTF(tail, sizeof tail,
                                   ": validation incomplete: %d diagnostic%s could not be kept (out of memory)\n",
                                   diags->dropped, diags->dropped == 1 ? "" : "s");
        (void)dsd_console_write(DSD_CONSOLE_DIAGNOSTIC, vpath, strlen(vpath));
        (void)dsd_console_write(DSD_CONSOLE_CONTINUATION, tail, n > 0 ? (size_t)n : 0U);
    } else if (!said) {
        DSD_FPRINTF(stderr, rc == 0 ? "%s: OK\n" : "%s: validation failed\n", vpath);
    }
    if (rc != 0 || diags->error_count > 0 || diags->dropped > 0) {
        return 1;
    }
    return (strict && diags->warning_count > 0) ? 2 : 0;
}

static int
bootstrap_handle_validate_config(const bootstrap_cli_args* args, const char* config_env, int* out_exit_rc) {
    if (!args->validate_config_cli) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    const char* explicit_vpath = args->validate_path_cli && *args->validate_path_cli
                                     ? args->validate_path_cli
                                     : bootstrap_explicit_config_path_for_load(args, config_env);
    char resolved_vpath[DSD_BOOTSTRAP_PATH_MAX];
    const char* vpath = NULL;
    FILE* validate_stream = NULL;
    dsdcfg_diagnostics_t diags;
    int rc = -1;
    if (explicit_vpath) {
        if (!bootstrap_open_existing_config_path_for_stderr(explicit_vpath, resolved_vpath, sizeof resolved_vpath,
                                                            out_exit_rc, &validate_stream)) {
            return DSD_BOOTSTRAP_ERROR;
        }
        vpath = resolved_vpath;
        fclose(validate_stream);
        /* The path as given: the validation expands it once, as the loader does, to the file just opened. */
        rc = dsd_user_config_validate(explicit_vpath, &diags);
    } else {
        const char* default_vpath = dsd_user_config_default_path();
        if (!default_vpath || !*default_vpath) {
            DSD_FPRINTF(stderr, "No config file path specified or found.\n");
            bootstrap_set_exit_rc(out_exit_rc, 1);
            return DSD_BOOTSTRAP_ERROR;
        }
        /* The default file must be there too, said with its path as an explicit one is (issue #1043). */
        if (!bootstrap_open_existing_config_path_for_stderr(default_vpath, resolved_vpath, sizeof resolved_vpath,
                                                            out_exit_rc, &validate_stream)) {
            return DSD_BOOTSTRAP_ERROR;
        }
        fclose(validate_stream);
        vpath = default_vpath;
        rc = dsd_user_config_validate(default_vpath, &diags);
    }

    const int exit_code = bootstrap_report_validation(&diags, vpath, rc, args->strict_config_cli);
    dsdcfg_diags_free(&diags);
    bootstrap_set_exit_rc(out_exit_rc, exit_code);
    return DSD_BOOTSTRAP_EXIT;
}

static int
bootstrap_handle_list_profiles(const bootstrap_cli_args* args, const char* config_env, int* out_exit_rc) {
    if (!args->list_profiles_cli) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    const char* explicit_lpath = bootstrap_explicit_config_path_for_load(args, config_env);
    char resolved_lpath[DSD_BOOTSTRAP_PATH_MAX];
    const char* lpath = NULL;
    const char* names[32];
    char names_buf[32 * 56]; /* room for 32 names of the most a profile name holds (55 bytes) */
    int count = -1;
    int omitted = 0;
    if (explicit_lpath) {
        FILE* list_stream = NULL;
        if (!bootstrap_open_existing_config_path_for_stderr(explicit_lpath, resolved_lpath, sizeof resolved_lpath,
                                                            out_exit_rc, &list_stream)) {
            return DSD_BOOTSTRAP_EXIT;
        }
        lpath = resolved_lpath;
        count = dsd_user_config_list_profiles_stream(list_stream, names, names_buf, sizeof names_buf, 32, &omitted);
        fclose(list_stream);
    } else {
        const char* default_lpath = dsd_user_config_default_path();
        if (!default_lpath || !*default_lpath) {
            DSD_FPRINTF(stderr, "No config file path specified or found.\n");
            bootstrap_set_exit_rc(out_exit_rc, 1);
            return DSD_BOOTSTRAP_EXIT;
        }
        lpath = default_lpath;
        count = dsd_user_config_list_profiles(default_lpath, names, names_buf, sizeof names_buf, 32, &omitted);
    }

    if (count < 0) {
        DSD_DIAG_FPRINTF(stderr, "Failed to read config file: %s\n", lpath);
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_EXIT;
    }

    if (count == 0) {
        printf("No profiles found in %s\n", lpath);
    } else {
        printf("Profiles in %s:\n", lpath);
        for (int i = 0; i < count; i++) {
            char shown[64];
            dsd_text_copy_for_display(shown, sizeof shown, names[i]); /* a section name the file holds (#1043) */
            printf("  %s\n", shown);
        }
        if (omitted > 0) { /* the list's room, said (issue #1043) */
            printf("  (%d more not shown: this list holds 32 at most)\n", omitted);
        }
    }
    bootstrap_set_exit_rc(out_exit_rc, 0);
    return DSD_BOOTSTRAP_EXIT;
}

/* The runtime config as the environment says now, published: 0, or -1 logged with exit 1 when it cannot be. Every
   step of a start that reads it checks this first: the snapshot left active by a refresh that failed is an earlier
   session's (issue #1037). */
static int
bootstrap_publish_config(int* out_exit_rc) {
    if (dsd_neo_config_init_checked() == 0) {
        return 0;
    }
    LOG_ERROR("Could not publish the runtime config\n");
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return -1;
}

/* The runtime config published now (-1, exit 1, when none can be, so no earlier session's config file is picked),
   then DSD_NEO_CONFIG read once into @p env, for a start of @p kind that looks at it. */
static int
bootstrap_get_config_env_path(dsd_start_kind kind, bootstrap_config_env* env, int* out_exit_rc) {
    env->text[0] = '\0';
    env->path = NULL;
    env->too_long = 0;
    if (bootstrap_publish_config(out_exit_rc) != 0) {
        return -1;
    }
    if (kind != DSD_START_TYPED) {
        return 0;
    }
    const size_t need = dsd_env_copy("DSD_NEO_CONFIG", env->text, sizeof env->text);
    if (need > 1U) {
        env->path = env->text;
        /* need counts the NUL; a value past the buffer is read cut, and is too long either way */
        env->too_long = need > sizeof(((dsd_state*)0)->config_autosave_path);
    }
    return 0;
}

static void
bootstrap_free_argv_copy(char** argv_copy, int argc) {
    if (!argv_copy) {
        return;
    }
    for (int i = 0; i < argc; i++) {
        if (argv_copy[i]) {
            DSD_SECURE_ZERO(argv_copy[i], strlen(argv_copy[i]));
        }
        free(argv_copy[i]);
    }
    free((void*)argv_copy);
}

static int
bootstrap_record_effective_cli_args(dsd_state* state, char** argv, int argc_effective, int playback_start,
                                    int* out_argc_effective) {
    if (!state || argc_effective < 0) {
        return DSD_BOOTSTRAP_ERROR;
    }
    char** argv_copy = (char**)calloc((size_t)argc_effective + 1U, sizeof(*argv_copy));
    if (!argv_copy) {
        return DSD_BOOTSTRAP_ERROR;
    }
    for (int i = 0; i < argc_effective; i++) {
        /* Retain only positional playback filenames. Parsed options can contain
         * secrets (including attached/clustered short options); blank placeholders
         * preserve getopt's playback indexing without retaining those bytes. */
        argv_copy[i] = dsd_strdup(i >= playback_start && argv[i] ? argv[i] : "");
        if (!argv_copy[i]) {
            bootstrap_free_argv_copy(argv_copy, i);
            return DSD_BOOTSTRAP_ERROR;
        }
    }

    bootstrap_free_argv_copy(state->cli_argv, state->cli_argc_effective);
    state->cli_argc_effective = argc_effective;
    state->cli_argv = argv_copy;
    if (out_argc_effective) {
        *out_argc_effective = argc_effective;
    }
    return DSD_BOOTSTRAP_CONTINUE;
}

static int
bootstrap_apply_runtime_config_after_cli(dsd_opts* opts, dsd_state* state, int* out_exit_rc) {
    /* Re-parse env-derived config after CLI mapping (options set DSD_NEO_* session overrides). */
    if (bootstrap_publish_config(out_exit_rc) != 0) {
        return -1;
    }
    dsd_apply_environment_to_start(dsd_neo_get_config(), opts, state);
    return 0;
}

static int
bootstrap_compacted_arg_is_trunking_ui_only(const char* arg) {
    if (!arg || arg[0] != '-' || arg[1] == '\0' || arg[1] == '-') {
        return 0;
    }
    for (int i = 1; arg[i] != '\0'; i++) {
        if (arg[i] != 'N') {
            return 0;
        }
    }
    return 1;
}

static int
bootstrap_effective_cli_has_trunking_override(int argc_effective, char** argv) {
    if (argc_effective <= 1) {
        return 0;
    }
    if (!argv) {
        return 1;
    }
    for (int i = 1; i < argc_effective; i++) {
        const char* arg = argv[i];
        if (!arg) {
            break;
        }
        if (bootstrap_compacted_arg_is_trunking_ui_only(arg)) {
            continue;
        }
        return 1;
    }
    return 0;
}

static void
bootstrap_apply_trunk_cli_gating(dsd_opts* opts, int argc_effective, char** argv, int user_cfg_loaded,
                                 int explicit_profile_selected) {
    if (bootstrap_effective_cli_has_trunking_override(argc_effective, argv) && user_cfg_loaded && !opts->trunk_cli_seen
        && !explicit_profile_selected) {
        opts->trunk_enable = 0;
    }
}

static int
bootstrap_handle_post_parse_actions(const bootstrap_cli_args* args, dsd_opts* opts, const dsd_state* state,
                                    const dsdneoUserConfig* cfg, const char* config_env, int* out_exit_rc) {
    int boot_rc = bootstrap_handle_print_config(args, opts, state, cfg, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }
    boot_rc = bootstrap_handle_dump_template(args, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }
    /* The validation and the list read the files the config load read (issue #1043): every path they expand (the
       config's, its includes', its path keys') reads the environment as the load did, not as the command line has set
       the session's DSD_NEO_* variables since. */
    const int was_session_free = dsd_config_expand_set_session_free(1);
    boot_rc = bootstrap_handle_validate_config(args, config_env, out_exit_rc);
    if (boot_rc == DSD_BOOTSTRAP_CONTINUE) {
        boot_rc = bootstrap_handle_list_profiles(args, config_env, out_exit_rc);
    }
    (void)dsd_config_expand_set_session_free(was_session_free);
    return boot_rc;
}

/* The trunking, -Y scanner and trunk-scan flags @p judged carries for bootstrap_config_tuning_key(): the loaded
   config's (@p cfg, NULL for none) or the session's. */
static void
bootstrap_config_tuning_flags(const dsd_opts* opts, const dsdneoUserConfig* cfg, dsdneoUserConfig* judged) {
    const int trunking = cfg && cfg->has_trunking;
    const int trunk_scan = cfg && cfg->has_trunk_scan;
    judged->has_trunking = 1;
    judged->trunk_enabled = ((trunking && cfg->trunk_enabled) || opts->trunk_enable == 1) ? 1 : 0;
    judged->trunk_scanner = ((trunking && cfg->trunk_scanner) || opts->scanner_mode == 1) ? 1 : 0;
    judged->has_trunk_scan = 1;
    judged->trunk_scan_enabled = ((trunk_scan && cfg->trunk_scan_enabled) || opts->trunk_scan_enabled == 1) ? 1 : 0;
}

/* The [trunking] or [trunk_scan] key that turns on trunking or a scan beside the stream, written "[section] key" into
   @p out; 0 for none, -1 out of memory. The loaded config's own keys count as it wrote them, before the command line's
   trunking override or its -i drops them for the session (bootstrap_apply_trunk_cli_gating(),
   bootstrap_apply_trunk_scan_pre_cli_gating()): the rule is the config's, as --validate-config and the next-start rules
   judge it. The session's flags are asked too, for a config the profile composed. The command line's own -T, -Y and
   --trunk-scan were refused while it was parsed. Which key is the next-start rule table's
   (dsd_user_config_fixed_stream_refused_key()), asked of a config of the stream with those flags
   (bootstrap_config_tuning_flags()). */
static int
bootstrap_config_tuning_key(const dsd_opts* opts, const dsdneoUserConfig* cfg, char* out, size_t out_size) {
    dsdneoUserConfig* judged = (dsdneoUserConfig*)calloc(1, sizeof *judged);
    if (!judged) {
        return -1;
    }
    judged->has_input = 1;
    if (dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) {
        judged->input_source = DSDCFG_INPUT_IFAUDIO;
    } else {
        judged->input_source =
            dsd_opts_audio_in_dev_is_iqudp_spec(opts->audio_in_dev) ? DSDCFG_INPUT_IQUDP : DSDCFG_INPUT_IQTCP;
    }
    bootstrap_config_tuning_flags(opts, cfg, judged);
    const char* section = NULL;
    const char* key = NULL;
    const int refused = dsd_user_config_fixed_stream_refused_key(judged, &section, &key);
    free(judged);
    if (!refused) {
        return 0;
    }
    DSD_SNPRINTF(out, out_size, "[%s] %s", section, key);
    return 1;
}

/* A fixed live stream input (an I/Q stream) decodes the one channel a device outside DSD-neo picks (issue #743, D8): a
   loaded config that turns on trunking, the -Y scanner or a trunk scan beside one, the stream named in the config or
   on the command line, is refused at startup, before anything opens, naming the key and the fix, as --validate-config
   and a runtime config apply refuse it (the next-start rules, issue #671). @p cfg is the loaded config, NULL for
   none. */
static int
bootstrap_refuse_config_tuning_on_fixed_stream(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc) {
    if (!dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev)) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    const dsd_fixed_stream_words* words =
        dsd_fixed_stream_words_of(dsd_opts_audio_in_dev_fixed_stream_kind(opts->audio_in_dev));
    char key[64];
    const int found = bootstrap_config_tuning_key(opts, cfg, key, sizeof key);
    if (found == 0) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    if (found < 0) {
        LOG_ERROR("Out of memory checking the config beside the %s.\n", words->name);
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return DSD_BOOTSTRAP_ERROR;
    }
    LOG_ERROR(
        "%s: %s cannot retune; it decodes only %s. Turn %s off in the config file, or start without that file (no "
        "--config, no .ini file argument, and DSD_NEO_CONFIG unset).\n",
        key, words->a_name, words->channel, key);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* A loaded config whose [input] source is iqtcp or iqudp but whose keys build no stream spec (issue #743) is refused at
   startup with exit 1, naming the key and the parser's reason, as a bad -i spec is: the session would otherwise run the
   input from before the config. Not when the command line names the input (-i, --iq-replay), which the session runs
   instead of the config's, whatever it names. --validate-config reports the same key, and a runtime config apply
   refuses the config whole. @p cfg is the loaded config, NULL for none. */
static int
bootstrap_refuse_config_iq_stream_without_spec(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc) {
    const char* key = cfg ? dsd_user_config_iq_stream_bad_key(cfg) : NULL;
    if (!key || opts->input_cli_seen || opts->iq_replay_requested) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    char spec[sizeof opts->audio_in_dev];
    char why[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    (void)dsd_user_config_iq_stream_input_spec(cfg, spec, sizeof spec, why, sizeof why);
    LOG_ERROR("Invalid I/Q stream input: [input] %s: %s\n", key, why);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* A loaded config whose file input's file_path is an input spec (an I/Q replay, an I/Q stream or the IF audio input,
   its scheme in any case; issue #947) is refused at startup with exit 1, before any device opens: the session would
   otherwise open that input, and save it under another source. Not when the command line names the input (-i,
   --iq-replay), which the session runs instead. --validate-config reports the same key. @p cfg is the loaded config,
   NULL for none. */
static int
bootstrap_refuse_config_file_path_spec(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc) {
    if (!cfg || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_FILE || opts->input_cli_seen
        || opts->iq_replay_requested) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    const char* refusal = dsd_user_config_file_path_refusal(cfg->file_path);
    if (!refusal) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    LOG_ERROR("Invalid file input: [input] %s\n", refusal);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* A loaded config whose [input] source is ifaudio but whose if_freq is no frequency (issue #947), refused as an I/Q
   stream [input] that builds no spec is (bootstrap_refuse_config_iq_stream_without_spec()). */
static int
bootstrap_refuse_config_if_audio_without_spec(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc) {
    if (!cfg || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_IFAUDIO || opts->input_cli_seen
        || opts->iq_replay_requested) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    char spec[sizeof opts->audio_in_dev];
    char why[DSD_IF_AUDIO_SPEC_TEXT_MAX + 128];
    if (dsd_user_config_if_audio_input_spec(cfg, spec, sizeof spec, why, sizeof why) == 0) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    LOG_ERROR("Invalid IF audio input: [input] %s\n", why);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* An IF audio input the config names (-i refused its own while it was parsed) in a build that cannot run one: no radio
   pipeline, or an audio backend that cannot open a sound card input exactly (AAudio, none; issue #947). */
static int
bootstrap_refuse_if_audio_build(const dsd_opts* opts, int* out_exit_rc) {
    if (!dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev) || opts->iq_replay_requested) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
#ifdef USE_RADIO
    const char* refusal = dsd_if_audio_backend_refusal(dsd_audio_backend_name());
    if (!refusal) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    LOG_ERROR("[input] source = \"ifaudio\": %s\n", refusal);
#else
    LOG_ERROR("[input] source = \"ifaudio\": requires a build with radio pipeline support\n");
#endif
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* An IF audio input the start runs (from the config or -i; issue #947) whose open would refuse it, refused here with
   exit 1 before the input opens: an IF centre the sound card's 48 kHz cannot convert, and an analog monitor certain
   from the options to be wider than the channel that IF carries
   (dsd_if_audio_band_width_refusal(): an explicit width, the AM default, the filtered NFM default at 20 kHz and up,
   and below that an NFM default neither the older filter nor none fits). */
static int
bootstrap_refuse_if_audio_settings(const dsd_opts* opts, int* out_exit_rc) {
    if (!dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev) || opts->iq_replay_requested) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    char why[256];
    const dsd_real_if_status status = dsd_real_if_check(DSD_IF_AUDIO_RATE_HZ, opts->real_if.if_hz);
    uint32_t rate_hz = 0U;
    const int am = opts->analog_demod == DSD_ANALOG_DEMOD_AM;
    if (status != DSD_REAL_IF_OK) {
        DSD_SNPRINTF(why, sizeof why, "an IF of %u Hz at 48 kHz cannot be converted: %s", (unsigned)opts->real_if.if_hz,
                     dsd_real_if_status_text(status));
    } else if (!dsd_opts_is_analog_family(opts)
               || dsd_input_dsp_stream_plan_check(opts->audio_in_dev, opts->rtl_dsp_bw_khz, opts->frame_tetra == 1,
                                                  &rate_hz, NULL, 0U)
                      != 0
               || !dsd_if_audio_band_width_refusal(am,
                                                   am ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz,
                                                   (int)rate_hz, opts->real_if.if_hz, why, sizeof why)) {
        return DSD_BOOTSTRAP_CONTINUE;
    }
    LOG_ERROR("IF audio: %s\n", why);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return DSD_BOOTSTRAP_ERROR;
}

/* The loaded config's refusals around its [input] (issues #743, #947): a file_path that is an input spec, an I/Q stream
   or IF audio [input] that builds none, an IF audio input this build cannot run or whose settings its open would
   refuse, then trunking or a scan beside any fixed live stream. */
static int
bootstrap_refuse_config_on_fixed_stream(const dsd_opts* opts, const dsdneoUserConfig* cfg, int* out_exit_rc) {
    int rc = bootstrap_refuse_config_file_path_spec(opts, cfg, out_exit_rc);
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        rc = bootstrap_refuse_config_iq_stream_without_spec(opts, cfg, out_exit_rc);
    }
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        rc = bootstrap_refuse_config_if_audio_without_spec(opts, cfg, out_exit_rc);
    }
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        rc = bootstrap_refuse_if_audio_build(opts, out_exit_rc);
    }
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        rc = bootstrap_refuse_if_audio_settings(opts, out_exit_rc);
    }
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        rc = bootstrap_refuse_config_tuning_on_fixed_stream(opts, cfg, out_exit_rc);
    }
    return rc;
}

static void
bootstrap_log_startup_banner(void) {
    LOG_INFO("NOTICE: ------------------------------------------------------------------------------\n");
    LOG_INFO("NOTICE: | Digital Speech Decoder: DSD-neo %s (%s) \n", GIT_TAG, GIT_HASH);
    LOG_INFO("NOTICE: ------------------------------------------------------------------------------\n");

    const char* versionstr = mbe_versionString();
    LOG_INFO("NOTICE: MBElib-neo Version: %s\n", versionstr);
    if (dsd_mbe_release_older(versionstr, DSD_MBE_MIN_RELEASE)) {
        LOG_ERROR("The mbelib-neo library that was loaded is %s; this build needs %s or newer. Until it is updated, a "
                  "saved frame that a soft-decision decoder had rejected plays silent on -r.\n",
                  versionstr, DSD_MBE_MIN_RELEASE);
    }

#ifdef USE_CODEC2
    LOG_INFO("NOTICE: CODEC2 Support Enabled\n");
#endif
}

/* A service name the receive or tone filters in force reject never shows (issue #637). It is kept, so a service can be
   blocked for a while; the warning says why it will not appear. */
static void
bootstrap_warn_unreachable_names(const dsd_opts* opts, const dsd_state* state) {
    dsd_scan_option_baseline configured;
    dsd_scan_option_baseline_configured(opts, state, &configured);
    char names[160];
    if (dsd_scan_option_unreachable_names(NULL, &configured, names, sizeof names) > 0) {
        LOG_WARN("WARNING: Service names that never show, because the receive filters reject their traffic: %s\n",
                 names);
    }
    /* A -C channel map the command line loaded, judged once every option after it is in force. */
    csvChanWarnUnreachableNames(state, &configured);
}

static int
bootstrap_maybe_run_interactive(const bootstrap_cli_args* args, int argc, int user_cfg_loaded, dsd_opts* opts,
                                dsd_state* state, int* out_exit_rc) {
    if (args->policy.kind == DSD_START_TYPED && (args->force_bootstrap_cli || (argc <= 1 && !user_cfg_loaded))) {
        if (args->force_bootstrap_cli) {
            /* Hide an exported DSD_NEO_NO_BOOTSTRAP for this session; the process environment stays as it is. */
            if (dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_NO_BOOTSTRAP", NULL) != 0) {
                LOG_WARN("Could not hide DSD_NEO_NO_BOOTSTRAP for this session; the setup may be skipped\n");
            }
            if (bootstrap_publish_config(out_exit_rc) != 0) {
                return -1;
            }
        }
        if (dsd_bootstrap_interactive(opts, state) != 0) {
            bootstrap_set_exit_rc(out_exit_rc, 1);
            return -1;
        }
    }
    return 0;
}

/* A new session (issue #1024): an earlier session's config applied in part, or its loads that did not apply, hold
   nothing here; an embedder may run sessions on one reused state. Done before anything can refuse the start. */
static void
bootstrap_reset_session(dsd_state* state, dsd_start_kind kind) {
    bootstrap_disable_autosave(state);
    state->config_autosave_off_session = kind != DSD_START_TYPED ? 1 : 0;
    state->config_start_kind = (int)kind;
    state->config_file_loaded_session = 0;
    state->config_composition = DSD_CONFIG_COMPOSITION_UNJUDGED;
    state->config_composition_unshown = 0;
    dsd_config_load_guard_reset();
    dsd_user_config_forget_retained_input(state);
}

/* A new session's outputs (issue #1023): the options only ask for them, and the run opens them when it starts. An
   earlier session's capture request (-c) and per-call retry bits on reused options are not this one's, and the
   recording status a frontend publishes before the run (Android publishes right after the configure) starts clean, the
   journal's included, and an event log that cannot open is said again. Nothing is opened or closed here. */
static void
bootstrap_reset_output_requests(dsd_opts* opts) {
    opts->symbol_out_open_at_start = 0;
    opts->wav_out_reopen = 0;
    opts->mbe_out_dir_ready = 0;
    dsd_wav_recording_session_reset();
    dsd_wav_journal_session_reset();
    dsd_event_log_session_reset();
}

/* The front-end settings a config, an option or a variable gives a session (dsd_apply_start_environment_to_opts()): a
   host that runs the next session on the same options starts it from the defaults (issue #1072). */
static void
bootstrap_reset_front_end(dsd_opts* opts) {
    opts->rtl_auto_ppm = 0;
    opts->rtl_iq_balance = 0;
    opts->rtl_iq_dc_block = 0;
    opts->rtl_iq_dc_shift = 0;
    opts->rtl_ted_gain = 0.0f;
    opts->rtltcp_autotune = 0;
}

/* A lone .ini argument (bootstrap_apply_positional_ini_shortcut()) as the `--config PATH` it stands for, into
   @p out (4 elements, NULL-terminated): it is checked as that option's value is, never as an operand. */
static void
bootstrap_positional_ini_as_config(char** argv, char** out) {
    static char k_config[] = "--config";
    out[0] = argv[0];
    out[1] = k_config;
    out[2] = argv[1];
    out[3] = NULL;
}

/* dsd_runtime_check_start_argv()'s checks of a readable argv: a lone .ini argument as the config's path, then the
   structure, the values and where a --profile reads from. 0 when sound, 1 with the refusal in @p msg. */
static int
bootstrap_check_readable_start_argv(int argc, char** argv, char* msg, size_t msg_size) {
    bootstrap_cli_args args;
    bootstrap_parse_cli_args(argc, argv, &args);
    bootstrap_apply_positional_ini_shortcut(argc, argv, &args);
    dsd_cli_argv_check chk;
    char* config_argv[4];
    int checked_argc = argc;
    char** checked_argv = argv;
    if (args.cfg_path_positional_ini) {
        bootstrap_positional_ini_as_config(argv, config_argv);
        checked_argc = 3;
        checked_argv = config_argv;
    }
    if (dsd_cli_check_argv(checked_argc, checked_argv, &chk) == DSD_CLI_ARGV_OK
        && dsd_cli_check_values(checked_argc, checked_argv, &chk) == DSD_CLI_ARGV_OK
        && dsd_cli_check_start_profile_source(checked_argc, checked_argv, &chk) == DSD_CLI_ARGV_OK) {
        return 0;
    }
    (void)dsd_cli_format_argv_refusal(&chk, msg, msg_size);
    return 1;
}

int
dsd_runtime_check_start_argv(int argc, char** argv, char* msg, size_t msg_size) {
    if (msg != NULL && msg_size > 0U) {
        msg[0] = '\0';
    }
    const int numeric_rc = dsd_c_numeric_init(); /* before anything reads a number (issue #1037) */
    if (numeric_rc != 0) {
        if (msg != NULL && msg_size > 0U) {
            DSD_SNPRINTF(msg, msg_size, "%s", dsd_c_numeric_init_error(numeric_rc));
        }
        return 1;
    }
    int readable = argc >= 1 && argv != NULL;
    for (int i = 0; readable && i < argc; i++) {
        readable = argv[i] != NULL; /* the pre-scan reads every counted element */
    }
    if (!readable) {
        if (msg != NULL && msg_size > 0U) {
            DSD_SNPRINTF(msg, msg_size, "%s", "the start's arguments could not be read");
        }
        return 1;
    }
    return bootstrap_check_readable_start_argv(argc, argv, msg, msg_size);
}

/* Whether the cluster of short options @p arg has one that prints and ends. @p span receives how many arguments it
   takes. */
static int
outlook_cluster_ends(const char* arg, int* span) {
    *span = 1;
    for (const char* letter = arg + 1; *letter != '\0'; letter++) {
        if (dsd_cli_short_option_takes_value(*letter)) {
            *span = letter[1] == '\0' ? 2 : 1;
            return 0;
        }
        if (*letter == 'h' || *letter == 'O') {
            return 1;
        }
    }
    return 0;
}

/* The same for the long option @p arg, without a value that is attached. */
static int
outlook_long_ends(const char* arg) {
    static const char* const k_ends[] = {"--rtl-list", "--airspy-list", "--iq-info", "--calc-lcn"};
    const size_t len = strcspn(arg, "=");
    for (size_t k = 0; k < sizeof k_ends / sizeof k_ends[0]; k++) {
        if (strlen(k_ends[k]) == len && strncmp(arg, k_ends[k], len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Whether an option of the parser's in @p argv, which is sound, prints or works something out and ends. */
static int
outlook_option_ends(int argc, char** argv) {
    for (int i = 1; i < argc && strcmp(argv[i], "--") != 0;) {
        const char* arg = argv[i];
        int span = 1;
        if (arg[0] == '-' && arg[1] == '-') {
            if (outlook_long_ends(arg)) {
                return 1;
            }
            span = dsd_cli_long_option_span(argc, argv, i);
        } else if (arg[0] == '-' && outlook_cluster_ends(arg, &span)) {
            return 1;
        }
        i += span > 0 ? span : 1;
    }
    return 0;
}

int
dsd_runtime_read_start(int argc, char** argv, dsd_start_outlook* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (dsd_runtime_check_start_argv(argc, argv, NULL, 0U) != 0) {
        return 1;
    }
    bootstrap_cli_args args;
    bootstrap_parse_cli_args(argc, argv, &args);
    char calc[2];
    const size_t calc_size = dsd_env_copy_below(DSD_ENV_LAYER_SESSION, "DSD_NEO_DMR_T3_CALC_CSV", calc, sizeof calc);
    out->ends_by_itself = outlook_option_ends(argc, argv) || calc_size > 1U || args.print_config_cli
                          || args.dump_template_cli || args.validate_config_cli || args.list_profiles_cli;
    out->asks_setup = args.force_bootstrap_cli;
    return 0;
}

/* The argv's structure and then its values first (issue #1037): a refused command line loads no config, prints no notice,
   opens no file and runs no one-shot. A lone .ini argument is the config's path, not an operand. 1 when refused (said, exit code 1). */
static int
bootstrap_refuse_malformed_argv(int argc, char** argv, const bootstrap_cli_args* args, int* out_exit_rc) {
    if (args->cfg_path_positional_ini) {
        char* config_argv[4];
        bootstrap_positional_ini_as_config(argv, config_argv);
        return dsd_cli_refuse_malformed_argv(3, config_argv, out_exit_rc);
    }
    return dsd_cli_refuse_malformed_argv(argc, argv, out_exit_rc);
}

/* Where a --profile reads its profile from (dsd_cli_check_profile_source(), issue #1043): a command line that loads no
   config, or validates another file than the profile's, or would load a DSD_NEO_CONFIG too long to hold, is refused,
   said, exit 1. @p config_env is DSD_NEO_CONFIG as this start read it once, with whether it is too long: the value the
   load reads. 1 when refused. */
static int
bootstrap_refuse_profile_source(int argc, char** argv, const bootstrap_cli_args* args, const char* config_env,
                                int config_env_too_long, int* out_exit_rc) {
    if (args->cfg_path_positional_ini) {
        return 0; /* a lone .ini argument: no --profile */
    }
    dsd_cli_argv_check chk;
    if (dsd_cli_check_profile_source(argc, argv, config_env, config_env_too_long, &chk) == DSD_CLI_ARGV_OK) {
        return 0;
    }
    char msg[256];
    (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
    LOG_ERROR("%s\n", msg);
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 1;
}

/* Config loading has been opt-in since --no-config stopped doing anything; it is still accepted, so a command line that
   passes it to keep a config out says it keeps nothing out. */
static void
bootstrap_note_no_config(const bootstrap_cli_args* args) {
    if (args->no_config_cli) {
        LOG_INFO(
            "NOTICE: --no-config has no effect: a config loads only with --config, a single .ini file argument, or "
            "DSD_NEO_CONFIG.\n");
    }
}

/* Every file the options name is loaded: the session's lease names those now, and no longer every managed file, which
   must not outlast a question to the user or a wait for a peer (<dsd-neo/core/managed_share.h>). An export written when
   the session ends goes over what is at its path now. 0, or -1 (said, exit code 1). */
static int
bootstrap_narrow_lease(const dsd_opts* opts, int* out_exit_rc) {
    dsd_managed_choose(opts->p25_bandplan_export_file);
    if (dsd_managed_session_narrow() == 0) {
        return 0;
    }
    LOG_ERROR("The start was stopped: the list of managed files in use is %s\n", dsd_managed_refusal());
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return -1;
}

/* The start's last steps: the banner, the warnings, the setup wizard when it runs. */
static int
bootstrap_finish_start(const bootstrap_cli_args* args, int argc, int user_cfg_loaded, dsd_opts* opts, dsd_state* state,
                       int* out_exit_rc) {
    bootstrap_log_startup_banner();
    bootstrap_warn_unreachable_names(opts, state);
    if (bootstrap_narrow_lease(opts, out_exit_rc) != 0) {
        return DSD_BOOTSTRAP_ERROR;
    }
    if (bootstrap_maybe_run_interactive(args, argc, user_cfg_loaded, opts, state, out_exit_rc) != 0) {
        return DSD_BOOTSTRAP_ERROR;
    }
    bootstrap_set_exit_rc(out_exit_rc, 0);
    return DSD_BOOTSTRAP_CONTINUE;
}

/* bootstrap_parse_runtime_args(), then the runtime config its options set, published, checked, and applied. */
static int
bootstrap_parse_and_apply(dsd_opts* opts, dsd_state* state, int argc, char** argv, int cfg_path_positional_ini,
                          const dsdneoUserConfig* user_cfg, int user_cfg_loaded, int* argc_effective,
                          int* out_exit_rc) {
    const int boot_rc = bootstrap_parse_runtime_args(opts, state, argc, argv, cfg_path_positional_ini, user_cfg,
                                                     user_cfg_loaded, argc_effective, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }
    return bootstrap_apply_runtime_config_after_cli(opts, state, out_exit_rc) == 0 ? DSD_BOOTSTRAP_CONTINUE
                                                                                   : DSD_BOOTSTRAP_ERROR;
}

/* The "C" numeric locale every number of the start is read and written in, made before anything parses, and the
   round-to-nearest mode they read back exactly in (issue #1037): 1, logged, when either is missing, and the start
   stops. */
static int
bootstrap_refuse_without_c_numeric(int* out_exit_rc) {
    const int numeric_rc = dsd_c_numeric_init();
    if (numeric_rc == 0) {
        return 0;
    }
    LOG_ERROR("%s\n", dsd_c_numeric_init_error(numeric_rc));
    bootstrap_set_exit_rc(out_exit_rc, 1);
    return 1;
}

/* 1 (exit 1) when the start cannot begin: no options, state or argv to work on. */
static int
bootstrap_refuse_start(int argc, char** argv, const dsd_opts* opts, const dsd_state* state, int* out_exit_rc) {
    if (!opts || !state || argc < 0 || !argv) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return 1;
    }
    return 0;
}

static int bootstrap_run(const dsd_start_policy* policy, int argc, char** argv, dsd_opts* opts, dsd_state* state,
                         int* out_argc_effective, int* out_exit_rc);

/* The Hytera OTA key is the session's own (dsd_key_set_dmr_ota()): cleared when a bootstrap starts, so a session never
   inherits the last one's, and again on every return that starts no session (an error or a one-shot exit), so none
   is left behind in a state no decoder runs. The capture request (-c) likewise: a later run on these options must not
   open a capture this session asked for and never ran (issue #1023). */
int
dsd_runtime_bootstrap_as(const dsd_start_policy* policy, int argc, char** argv, dsd_opts* opts, dsd_state* state,
                         int* out_argc_effective, int* out_exit_rc) {
    static const dsd_start_policy k_typed = {DSD_START_TYPED, NULL, NULL};
    if (state != NULL) {
        dsd_key_set_dmr_ota(state, NULL);
    }
    if (opts != NULL) {
        bootstrap_reset_output_requests(opts);
        bootstrap_reset_front_end(opts);
    }
    /* A start that began one for what it prepared goes on with it, on this thread. Without one nothing was read from
       the shared lists, and each file is protected as it is opened. */
    (void)dsd_managed_session_begin();
    const int rc =
        bootstrap_run(policy != NULL ? policy : &k_typed, argc, argv, opts, state, out_argc_effective, out_exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        dsd_managed_session_end();
        if (state != NULL) {
            dsd_key_set_dmr_ota(state, NULL);
        }
        if (opts != NULL) {
            opts->symbol_out_open_at_start = 0;
        }
    }
    return rc;
}

int
dsd_runtime_bootstrap(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_argc_effective,
                      int* out_exit_rc) {
    return dsd_runtime_bootstrap_as(NULL, argc, argv, opts, state, out_argc_effective, out_exit_rc);
}

/* The bootstrap's own options in @p argv, for a start that @p policy says. 0, or 1 when the start is refused for them
   or for the form of the arguments (said, exit code 1). */
static int
bootstrap_read_args(const dsd_start_policy* policy, int argc, char** argv, bootstrap_cli_args* args, int* out_exit_rc) {
    bootstrap_parse_cli_args(argc, argv, args);
    args->policy = *policy;
    bootstrap_apply_positional_ini_shortcut(argc, argv, args);
    return bootstrap_refuse_malformed_argv(argc, argv, args, out_exit_rc)
           || bootstrap_refuse_own_options(args, out_exit_rc);
}

static int
bootstrap_profile_selected(const bootstrap_cli_args* args) {
    return args->profile_cli != NULL && args->profile_cli[0] != '\0';
}

/* Whether the options beside the config leave its trunking and its scan on: a profile or a file that was chosen. */
static int
bootstrap_config_keeps_tuning(const bootstrap_cli_args* args) {
    return bootstrap_profile_selected(args) || args->policy.kind == DSD_START_LISTED_CONFIG;
}

static int
bootstrap_run(const dsd_start_policy* policy, int argc, char** argv, dsd_opts* opts, dsd_state* state,
              int* out_argc_effective, int* out_exit_rc) {
    /* A session starts from the process environment and the host's overrides: an embedding host bootstraps one
       session after another in one process, and none may inherit the options, INI keys or toggles of the last
       (#782). */
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    if (bootstrap_refuse_start(argc, argv, opts, state, out_exit_rc)) {
        return DSD_BOOTSTRAP_ERROR;
    }
    /* A new session, refused or not, starts with none of the last one's autosave, retained input or ending. */
    dsd_input_failure_clear();
    bootstrap_reset_session(state, policy->kind);
    if (bootstrap_refuse_without_c_numeric(out_exit_rc)) { /* before anything reads a number (issue #1037) */
        return DSD_BOOTSTRAP_ERROR;
    }

    int argc_effective = argc;
    bootstrap_cli_args args;
    if (bootstrap_read_args(policy, argc, argv, &args, out_exit_rc)) {
        return DSD_BOOTSTRAP_ERROR;
    }
    /* The runtime config published (its failure is said first), then where a --profile reads from (issue #1043),
       before any notice, load or one-shot. */
    static bootstrap_config_env env; /* the decoder thread's; a session bootstraps on one thread at a time */
    if (bootstrap_get_config_env_path(policy->kind, &env, out_exit_rc) != 0) {
        return DSD_BOOTSTRAP_ERROR;
    }
    const char* config_env = env.path;
    const int config_env_too_long = env.too_long;
    if (bootstrap_refuse_profile_source(argc, argv, &args, config_env, config_env_too_long, out_exit_rc)) {
        return DSD_BOOTSTRAP_ERROR;
    }
    bootstrap_note_no_config(&args);

    const int explicit_profile_selected = bootstrap_profile_selected(&args);
    const int keeps_tuning = bootstrap_config_keeps_tuning(&args);
    int user_cfg_loaded = 0;
    dsdneoUserConfig user_cfg;
    DSD_MEMSET(&user_cfg, 0, sizeof user_cfg);

    int boot_rc = bootstrap_load_start_config(opts, state, &args, &env, explicit_profile_selected, &user_cfg,
                                              &user_cfg_loaded, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }

    bootstrap_apply_trunk_scan_pre_cli_gating(opts, argc, argv, args.cfg_path_positional_ini, user_cfg_loaded,
                                              keeps_tuning);
    boot_rc = bootstrap_parse_and_apply(opts, state, argc, argv, args.cfg_path_positional_ini, &user_cfg,
                                        user_cfg_loaded, &argc_effective, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }
    bootstrap_apply_trunk_cli_gating(opts, argc_effective, argv, user_cfg_loaded, keeps_tuning);
    boot_rc = bootstrap_record_effective_cli_args(state, argv, argc_effective,
                                                  opts->playfiles ? state->optind : argc_effective, out_argc_effective);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        bootstrap_set_exit_rc(out_exit_rc, 1);
        return boot_rc;
    }
    const dsdneoUserConfig* loaded_cfg = user_cfg_loaded ? &user_cfg : NULL;
    boot_rc = bootstrap_handle_post_parse_actions(&args, opts, state, loaded_cfg, config_env, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }
    boot_rc = bootstrap_refuse_config_on_fixed_stream(opts, loaded_cfg, out_exit_rc);
    if (boot_rc != DSD_BOOTSTRAP_CONTINUE) {
        return boot_rc;
    }

    return bootstrap_finish_start(&args, argc, user_cfg_loaded, opts, state, out_exit_rc);
}
