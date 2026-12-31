// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A staged backup read into records and imported files (read_backup()). */

#include <dsd-neo/app_control/library_backup.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "backup_content.h"
#include "backup_plan.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_references.h"
#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr const char* kIndex = "imported_files.json";
constexpr const char* kRanges = "signal-search-ranges.json";
constexpr const char* kFiles = "/files/";

/* ---- A row of the index ---- */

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

/* @p record as that of a file of the user's own. */
dsd_import_record
own_record(const dsd_import_record& record) {
    dsd_import_record out = record;
    out.rr = dsd_rr_provenance();
    DSD_MEMCPY(out.rr.kind, record.rr.kind, sizeof out.rr.kind);
    out.rr.partial_enc_as_de = record.rr.partial_enc_as_de;
    out.rr.imported_at = record.rr.imported_at;
    return out;
}

/* The record of the file in @p row. One that could not be written as RadioReference's, for it has a bundle or too many
   sites to make its channel map again, is the user's own, which nothing refreshes; and so is one whose sites or kind the
   phone would not refresh: a NUL among the sites would cut them off, a channel map needs all of them, and the kind has to
   be that of the type. False for a type that is not known. */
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

/* ---- What a list names ---- */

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

/* What becomes of a name in a list that comes in with its companions, somewhere else than it was; from good to bad. */
enum class Names {
    /* It leads down to a companion, or is a whole path. */
    Kept,
    /* It leads to nothing in the backup, or nobody can tell what it is: it was no better where it came from. */
    Open,
    /* It leads to another import of the backup by its place there, or up on its way, where nothing comes along. */
    Lost
};

/* @p name in a list of @p copy. @p inside: the folder of all files of the backup. */
Names
name_in(const Named& name, const ImportCopy& copy, const std::string& inside) {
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
    const bool is_own = steps.find("/../") == std::string::npos
                        && std::any_of(copy.companions.begin(), copy.companions.end(),
                                       [&file](const Companion& own) { return canonical(own.file) == file; });
    return is_own ? Names::Kept : Names::Lost;
}

/* The worst of the names in @p copy, and in the channel maps that it brings. */
Names
names_in(const ImportCopy& copy, const std::string& inside) {
    const std::string kind = copy.record.rr.kind;
    Names out = Names::Kept;
    std::vector<Named> lists;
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
            const Names one = name_in(name, copy, inside);
            out = std::max(out, one);
            if (one == Names::Kept && name.channel_map && !list.channel_map) { /* a map names none itself */
                lists.push_back(name);
            }
        }
    }
    return out;
}

/* ---- The backup ---- */

class Reader {
  public:
    Reader(const std::string& folder, const std::string& root) : m_folder(folder), m_root(root + "/") {}

    /* False when it cannot be used, with why in the log. */
    bool
    run(Holding* out) {
        m_out = out;
        if (!list_files(m_folder + kFiles + "imports", &m_files) && errno != ENOENT) {
            return refuse("its files cannot be listed");
        }
        for (std::string& file : m_files) {
            file.insert(0, "imports/");
        }
        if (!read_store(Store::Systems) || !read_store(Store::ScanLists) || !read_store(Store::Profiles)
            || !read_index() || !place_all()) {
            return false;
        }
        const std::string inside = canonical(m_folder + kFiles);
        for (ImportCopy& copy : out->imports) {
            const Names names = names_in(copy, inside);
            copy.cut_off = names == Names::Lost;
            if (names != Names::Kept) {
                /* RadioReference's files name nothing, and lie beside files that this could name. */
                copy.record = own_record(copy.record);
            }
        }
        return true;
    }

    /* Its settings that the programs share, and the ranges of a Signal search, which a backup has as a store. */
    bool
    read_settings(Backup* backup) const {
        Fields* const out = &backup->settings;
        const FileText file = read_file(m_folder + "/prefs.json");
        Json ranges;
        if (file.state == FileText::State::Unreadable || !read_text(kRanges, &ranges)) {
            return refuse("its settings cannot be read");
        }
        backup->has_settings = file.state == FileText::State::Read;
        const StoredRows read = split_rows(Store::Settings, file.text.data(), file.text.size(), std::string());
        if (backup->has_settings && read.state != StoredRows::State::Whole) {
            return refuse("its settings are damaged");
        }
        for (const auto& field : read.rows.empty() ? Fields() : read.rows.front().fields) {
            if (find_row(settings_table(), field.first) != nullptr) {
                out->insert(field);
            }
        }
        std::vector<Json> all;
        if (!ranges.empty() && !parse_list(ranges.data(), ranges.size(), &all)) {
            return refuse("its search ranges are damaged");
        }
        if (!all.empty()) {
            (*out)[u"search/ranges"] = list_json(all);
        }
        return true;
    }

  private:
    static bool
    refuse(const char* why) {
        LOG_ERROR("Library: the staged backup is not used: %s\n", why);
        return false;
    }

    /* The text of the store @p name, nothing for one that the backup does not have. */
    bool
    read_text(const char* name, Json* out) const {
        FileText file = read_file(m_folder + "/stores/" + name);
        *out = std::move(file.text);
        return file.state != FileText::State::Unreadable || refuse("a store cannot be read");
    }

    bool
    read_store(Store store) {
        Json text;
        if (!read_text(name_of(store), &text)) {
            return false;
        }
        if (text.empty()) {
            return true;
        }
        StoredRows read = split_rows(store, text.data(), text.size(), std::string());
        std::set<Text> ids;
        const bool named = std::all_of(read.rows.begin(), read.rows.end(), [&ids](const Row& row) {
            return !row.uid.empty() && ids.insert(row.uid).second;
        });
        if (read.state != StoredRows::State::Whole || !named) {
            return refuse("a store is damaged");
        }
        m_out->of(store) = std::move(read.rows);
        return true;
    }

    /* The path of @p path below the root; empty when it is not there. */
    std::string
    below(const Text& path) const {
        const std::string text = dsd_session::c_text(path);
        const bool inside = text.compare(0, m_root.size(), m_root) == 0;
        return inside ? text.substr(m_root.size()) : std::string();
    }

    std::string
    staged(const std::string& name) const {
        return m_folder + kFiles + name;
    }

    bool
    has(const std::string& name) const {
        return std::binary_search(m_files.begin(), m_files.end(), name);
    }

    bool
    read_index() {
        Json text;
        std::vector<Json> rows;
        if (!read_text(kIndex, &text)) {
            return false;
        }
        if (!text.empty() && !parse_list(text.data(), text.size(), &rows)) {
            return refuse("its list of imported files is damaged");
        }
        std::size_t added = 0;
        while (added < rows.size() && add_row(members_of(rows[added]))) {
            ++added;
        }
        return added == rows.size();
    }

    bool
    add_row(const Fields& row) {
        const std::string name = below(text_of(value_in(row, u"path")));
        const std::string bundle = below(text_of(value_in(row, u"bundleRoot")));
        std::vector<std::string> inside;
        std::copy_if(m_files.begin(), m_files.end(), std::back_inserter(inside), [&](const std::string& file) {
            return !bundle.empty() && file != name && file.compare(0, bundle.size() + 1, bundle + "/") == 0;
        });
        dsd_import_record record = {};
        if (!has(name) || m_places.count(name) != 0 || !read_index_row(row, !inside.empty(), &record)) {
            return refuse("an imported file is not in it, is there twice, or is of no known kind");
        }
        const std::string folder = name.substr(0, name.rfind('/') + 1);
        std::string shown = dsd_session::c_text(text_of(value_in(row, u"name")));
        ImportCopy copy = import_copy(record, shown.empty() ? name.substr(folder.size()) : shown);
        copy.file = staged(name);
        const std::size_t at = m_out->imports.size();
        m_places[name] = {at, std::string()};
        for (const std::string& file : inside) {
            if (file.compare(0, folder.size(), folder) != 0) {
                return refuse("a file of a bundle is not where its import finds it");
            }
            const std::string from = file.substr(folder.size());
            m_places[file] = {at, from};
            copy.companions.push_back({from, staged(file)});
        }
        m_out->imports.push_back(std::move(copy));
        return true;
    }

    /* What the record @p fields names, the target list of a scan list with entries too, which does not count now. */
    static std::vector<NamedFile>
    all_files_of(Store store, Fields fields) {
        if (store == Store::ScanLists) {
            fields[u"targetSource"] = text_json(u"csv");
        }
        return files_of(store, fields);
    }

    /* Finds what the records name. A file that is not in the index is an import all the same: of the kind of the field
       that names it, and called as it is. */
    bool
    place_all() {
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            for (const Row& row : m_out->of(store)) {
                for (const NamedFile& file : all_files_of(store, row.fields)) {
                    const std::string name = below(file.path);
                    if (!has(name)) {
                        return refuse("a record names a file that is not in it");
                    }
                    if (m_places.count(name) == 0) {
                        ImportCopy copy =
                            import_copy(record_by_field(store, row.fields, file.key), name.substr(name.rfind('/') + 1));
                        copy.file = staged(name);
                        m_places[name] = {m_out->imports.size(), std::string()};
                        m_out->imports.push_back(std::move(copy));
                    }
                    m_out->places[file.path] = m_places[name];
                }
            }
        }
        return true;
    }

    std::string m_folder;
    std::string m_root;
    Holding* m_out = nullptr;
    /* What is staged, by its path below the root, in order. */
    std::vector<std::string> m_files;
    std::map<std::string, ImportPlace> m_places;
};

} // namespace

std::shared_ptr<const Backup>
read_backup(const std::string& folder, const std::string& root) {
    try {
        const std::shared_ptr<Backup> out = std::make_shared<Backup>();
        Reader reader(folder, root);
        return reader.run(&out->holding) && reader.read_settings(out.get()) ? out : nullptr;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: the staged backup cannot be read now: %s\n", error.what());
    }
    return nullptr;
}

} // namespace dsd_library
