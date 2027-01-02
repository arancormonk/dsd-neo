// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/config_entries.h>

#include <algorithm>
#include <cstddef>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <memory>
#include <string>
#include <vector>

#include "dsd-neo/core/state_fwd.h"

namespace dsd_session {

namespace {

/* The most bytes of a profile's name with its end, as every list of them counts. */
constexpr std::size_t kNameBytes = 56;
/* How often a file may have more profiles than at the look before. */
constexpr int kLooks = 8;

/* A config holds keys. */
struct WipeConfig {
    void
    operator()(dsdneoUserConfig* config) const {
        DSD_SECURE_ZERO(config, sizeof *config);
        delete config;
    }
};

/* The names of the profiles in @p path; false when the file cannot be read, or grows at each look. */
bool
profile_names(const std::string& path, std::vector<std::string>* out) {
    std::size_t room = 32;
    for (int look = 0; look < kLooks; ++look) {
        std::vector<const char*> names(room);
        std::vector<char> text(room * kNameBytes);
        int omitted = 0;
        const int count = dsd_user_config_list_profiles(path.c_str(), names.data(), text.data(), text.size(),
                                                        static_cast<int>(room), &omitted);
        if (count < 0) {
            return false;
        }
        if (omitted == 0) {
            out->assign(names.begin(), names.begin() + count);
            return true;
        }
        room += static_cast<std::size_t>(omitted);
    }
    return false;
}

/* The start of @p path with @p profile, in @p entry. @return As dsd_user_config_load_whole(), and not 0 for a path that
   is too long, which a start refuses before it reads the file. */
int
read_entry(const std::string& path, const std::string& profile, ConfigEntry* entry) {
    const std::unique_ptr<dsdneoUserConfig, WipeConfig> config(new dsdneoUserConfig());
    entry->path = path;
    entry->profile = profile;
    if (path.size() >= sizeof(dsd_state::config_autosave_path)) {
        entry->refusal = "its path is too long"; /* the session has no room for it */
        return DSD_USER_CONFIG_OPEN_FAILED;
    }
    const int rc = dsd_user_config_load_whole(path.c_str(), profile.c_str(), config.get());
    if (rc != 0) {
        entry->refusal = dsd_user_config_load_failure(rc);
    } else {
        entry->source =
            dsd_user_config_input_sets_device(config.get()) != 0 ? config->input_source : DSDCFG_INPUT_UNSET;
        entry->mode = config->has_mode != 0 ? config->decode_mode : DSDCFG_MODE_UNSET;
        entry->silent = config->has_output != 0 && config->output_backend == DSDCFG_OUTPUT_NULL;
    }
    return rc;
}

/* Whether @p entry has something to start, or to say. */
bool
is_shown(const ConfigEntry& entry) {
    return !entry.refusal.empty() || entry.source != DSDCFG_INPUT_UNSET || entry.mode != DSDCFG_MODE_UNSET;
}

/* DSD_NEO_CONFIG as the next session reads it: what this one set for itself is not that one's. Empty for none. */
std::string
named_file() {
    std::vector<char> text(DSD_ENV_PATH_MAX);
    const std::size_t need = dsd_env_copy_below(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", text.data(), text.size());
    if (need > text.size()) { /* never a part of it, which can be another file */
        text.resize(need);
        (void)dsd_env_copy_below(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", text.data(), text.size());
    }
    return text.data();
}

/* While it lives this thread expands paths as the next start does, without what this session has set. */
struct NextStartPaths {
    const int before = dsd_config_expand_set_session_free(1);

    NextStartPaths() = default;

    ~NextStartPaths() { (void)dsd_config_expand_set_session_free(before); }

    NextStartPaths(const NextStartPaths&) = delete;
    NextStartPaths& operator=(const NextStartPaths&) = delete;
};

/* While it lives a complaint about the file, which is read for each of its profiles, is logged once. */
struct EachOnce {
    EachOnce() { dsd_neo_log_once(1); }

    ~EachOnce() { dsd_neo_log_once(0); }

    EachOnce(const EachOnce&) = delete;
    EachOnce& operator=(const EachOnce&) = delete;
};

} // namespace

std::vector<ConfigEntry>
config_entries() {
    const NextStartPaths paths;
    const EachOnce complaints;
    std::vector<ConfigEntry> all;
    const std::string named = named_file();
    const char* const usual = dsd_user_config_default_path();
    const std::string path = named.empty() && usual != nullptr ? usual : named;
    ConfigEntry first;
    const int rc = path.empty() ? DSD_USER_CONFIG_NOT_FOUND : read_entry(path, std::string(), &first);
    if (rc == DSD_USER_CONFIG_NOT_FOUND && named.empty()) {
        return all;
    }
    std::vector<std::string> profiles;
    if (first.refusal.empty() && !profile_names(path, &profiles)) {
        first.refusal = dsd_user_config_load_failure(DSD_USER_CONFIG_READ_ERROR);
    }
    all.push_back(first);
    for (const std::string& profile : profiles) {
        all.emplace_back();
        (void)read_entry(path, profile, &all.back());
    }
    all.erase(std::remove_if(all.begin(), all.end(), [](const ConfigEntry& entry) { return !is_shown(entry); }),
              all.end());
    return all;
}

} // namespace dsd_session
