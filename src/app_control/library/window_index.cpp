// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "window_index.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "backup_content.h"
#include "library_files.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

/* The kind of a record for the type that the window's index has; null for one that is not known. */
const char*
kind_of(const Text& type) {
    static const std::map<Text, const char*> kKinds = {
        {u"group", "group"},       {u"chan", "chan"},        {u"p25Bandplan", "iden"},
        {u"src", "src"},           {u"keysDec", "keysDec"},  {u"keysHex", "keysHex"},
        {u"vertexKeys", "vertex"}, {u"dmrTgKeys", "tgkeys"}, {u"trunkTargets", "targets"}};
    const auto kind = kKinds.find(type);
    return kind != kKinds.end() ? kind->second : nullptr;
}

template <std::size_t N>
void
copy_text(const Fields& fields, const char16_t* key, char (&out)[N]) {
    (void)DSD_SNPRINTF(out, N, "%s", dsd_session::c_text(text_of(value_in(fields, key))).c_str());
}

int
number_in(const Fields& fields, const char16_t* key, int missing) {
    int out = missing;
    (void)int_of(value_in(fields, key), &out);
    return out;
}

/* How the terminal starts the system of a file, with the names that go with it; the same as in its record. */
void
read_recipe(const Json& stored, dsd_rr_provenance* rr) {
    const Fields recipe = members_of(stored);
    std::int64_t hz = 0;
    const dsd_rr_protocol protocol =
        dsd_rr_protocol_from_token(dsd_session::c_text(text_of(value_in(recipe, u"protocol"))).c_str());
    copy_text(recipe, u"systemName", rr->system_name);
    copy_text(recipe, u"siteLabel", rr->site_label);
    if (protocol == DSD_RR_PROTO_UNSUPPORTED || !int64_of(value_in(recipe, u"tuneHz"), &hz) || hz < 1) {
        return;
    }
    rr->recipe.present = 1;
    rr->recipe.protocol = protocol;
    rr->recipe.tune_hz = hz;
    rr->recipe.trunking = flag_of(value_in(recipe, u"trunking")) ? 1 : 0;
    rr->recipe.scan_list = flag_of(value_in(recipe, u"scanList")) ? 1 : 0;
    rr->recipe.simulcast = flag_of(value_in(recipe, u"simulcast")) ? 1 : 0;
    rr->recipe.esk = flag_of(value_in(recipe, u"esk")) ? 1 : 0;
}

/* The record of the file in @p row as one of the user's own. */
dsd_import_record
read_own(const Fields& row, const char* kind) {
    dsd_import_record out = {};
    (void)DSD_SNPRINTF(out.rr.kind, sizeof out.rr.kind, "%s", kind);
    const bool partial = row.count(u"rrPartialEnc") == 0 || flag_of(value_in(row, u"rrPartialEnc"));
    out.policy = number_in(row, u"rrEncryptionPolicy", 0);
    if (out.policy < 1) {
        out.policy = partial ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL : DSD_RR_TG_EXCLUDE_FULL;
    }
    out.rr.partial_enc_as_de = partial ? 1 : 0;
    out.usable = number_in(row, u"accepted", 0);
    out.malformed = number_in(row, u"skipped", 0);
    out.counted = row.count(u"accepted") != 0 && out.usable >= 0 && out.malformed >= 0 ? 1 : 0;
    std::int64_t imported = 0;
    out.rr.imported_at = int64_of(value_in(row, u"importedAt"), &imported) && imported > 0 ? imported : 0;
    return out;
}

struct Named {
    std::string path;
    std::string leads_to;
    bool channel_map = false;
};

void
note_named(const dsd_app_scan_csv_reference* reference, void* all) {
    static_cast<std::vector<Named>*>(all)->push_back(
        {reference->path, reference->resolved_path, reference->kind == DSD_APP_SCAN_FILE_CHANNEL});
}

/* Whether something on the way of @p path below the folder of @p list is a link: then the same name leads elsewhere once
   both have been copied. */
bool
passes_link(const std::string& list, const std::string& path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    std::size_t at = list.find_last_of("/\\");
    while (at < path.size()) {
        at = std::min(path.find_first_of("/\\", at + 1), path.size());
        if (dsd_path_type_nofollow(path.substr(0, at).c_str(), &type) == 1 && type == DSD_PATH_TYPE_LINK) {
            return true;
        }
    }
    return false;
}

/* @p name in the list @p list of @p copy. @p inside: the folder of all files of the other side. */
Names
name_in(const Named& name, const std::string& list, const ImportCopy& copy, const std::string& inside) {
    char opened[4096] = "";
    if (dsd_path_expand_user(name.path.c_str(), opened, sizeof opened) == 0 && dsd_path_is_absolute(opened) != 0) {
        return Names::Kept;
    }
    const std::string file = canonical(name.leads_to);
    if (file.empty() || file.compare(0, inside.size(), inside) != 0 || file == canonical(copy.file)) {
        return Names::Open;
    }
    std::string steps = "/" + name.path + "/";
    std::replace(steps.begin(), steps.end(), '\\', '/');
    const bool is_own = steps.find("/../") == std::string::npos && !passes_link(list, name.leads_to)
                        && std::any_of(copy.companions.begin(), copy.companions.end(),
                                       [&file](const Companion& own) { return canonical(own.file) == file; });
    return is_own ? Names::Kept : Names::Lost;
}

} // namespace

dsd_import_record
own_record(const dsd_import_record& record) {
    dsd_import_record out = record;
    out.rr = dsd_rr_provenance();
    DSD_MEMCPY(out.rr.kind, record.rr.kind, sizeof out.rr.kind);
    out.rr.partial_enc_as_de = record.rr.partial_enc_as_de;
    out.rr.imported_at = record.rr.imported_at;
    return out;
}

bool
read_index_row(const Fields& row, bool has_bundle, dsd_import_record* out) {
    const char* const kind = kind_of(text_of(value_in(row, u"type")));
    if (kind == nullptr) {
        return false;
    }
    *out = read_own(row, kind);
    dsd_import_record site = *out;
    char text[DSD_IMPORT_RECORD_TEXT_MAX];
    site.rr.sid = number_in(row, u"rrSid", 0);
    const auto recipe = row.find(u"rrRecipe");
    if (recipe != row.end()) {
        read_recipe(recipe->second, &site.rr);
    }
    const std::string sites = dsd_session::c_text(text_of(value_in(row, u"rrSiteIds")));
    const bool can_refresh =
        sites.find('\0') == std::string::npos && dsd_session::c_text(text_of(value_in(row, u"rrKind"))) == kind
        && (std::strcmp(kind, "chan") != 0 || dsd_rr_site_ids_complete(sites.c_str(), nullptr) == 1);
    if (!has_bundle && can_refresh && site.rr.sid > 0 && dsd_import_record_set_sites(&site, sites.c_str()) == 0
        && dsd_import_record_text(&site, text, sizeof text) == 0) {
        *out = site;
    }
    return true;
}

Names
names_in(const ImportCopy& copy, const std::string& inside, std::set<std::string>* maps) {
    const std::string kind = copy.record.rr.kind;
    Names out = Names::Kept;
    std::vector<Named> lists;
    std::set<std::string> seen;
    if (kind == "chan" || kind == "targets") {
        lists.push_back({copy.file, copy.file, kind == "chan"});
    }
    while (!lists.empty()) {
        const Named list = lists.back();
        std::vector<Named> named;
        const dsd_app_scan_csv_callbacks callbacks = {nullptr, note_named, &named, nullptr};
        lists.pop_back();
        if (dsd_app_scan_csv_inspect(list.leads_to.c_str(), nullptr, list.channel_map ? 1 : 0, &callbacks, nullptr, 0)
            != 0) {
            out = std::max(out, Names::Open);
        }
        for (const Named& name : named) {
            const Names one = name_in(name, list.leads_to, copy, inside);
            out = std::max(out, one);
            /* A map names none itself, and is looked into once, however many targets have it. */
            if (one == Names::Kept && name.channel_map && !list.channel_map && seen.insert(name.leads_to).second) {
                lists.push_back(name);
                if (maps != nullptr) {
                    maps->insert(canonical(name.leads_to));
                }
            }
        }
    }
    return out;
}

} // namespace dsd_library
