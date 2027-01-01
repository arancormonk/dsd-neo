// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A staged backup read into records and imported files (read_backup()). */

#include <dsd-neo/app_control/library_backup.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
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
#include "window_index.h"

namespace dsd_library {

namespace {

constexpr const char* kFiles = "/files/";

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
        if (file.state == FileText::State::Unreadable || !read_text(kWindowRanges, &ranges)) {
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
        if (!read_text(kWindowIndex, &text)) {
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
