// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "window_lists.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/path_policy.h>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "backup_content.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_losses.h"
#include "library_merge.h"
#include "library_references.h"
#include "library_whole.h"
#include "stored_json.h"
#include "terminal_systems.h"
#include "window_index.h"

namespace dsd_library {

namespace {

/* One change of the imports takes no more (<dsd-neo/app_control/import_change.h>). */
constexpr std::size_t kMostImports = 4096;

/* The path @p stored of a record as this program opens it, with '/' alone and without "." in it, by its text; "" for one
   that is left as it is: `~`, `$` or a damaged letter makes it another one or none, and "..", behind a link, too. */
std::string
plain_path(const Text& stored) {
    const std::string path = dsd_session::c_text(stored);
    char opened[4096] = "";
    if (dsd_session::has_lone_surrogate(stored) || dsd_path_expand_user(path.c_str(), opened, sizeof opened) != 0
        || path != opened) { /* a NUL too */
        return std::string();
    }
    const std::size_t root = std::min(path.find_first_not_of(kSeparators), std::size_t{2}); /* a server has two */
    std::string out(root, '/');
    for (std::size_t from = 0; from < path.size();) {
        const std::size_t end = std::min(path.find_first_of(kSeparators, from), path.size());
        const std::string step = path.substr(from, end - from);
        if (step == "..") {
            return std::string();
        }
        if (!step.empty() && step != ".") {
            out.append(out.size() == root ? "" : "/").append(step);
        }
        from = end + 1;
    }
    return out;
}

bool
begins_with(const std::string& text, const std::string& beginning) {
    return text.compare(0, beginning.size(), beginning) == 0;
}

/* Whether the window has @p row from RadioReference. */
bool
is_from_radioreference(const Fields& row) {
    int sid = 0;
    return text_of(value_in(row, u"origin")) == u"radioreference" || (int_of(value_in(row, u"rrSid"), &sid) && sid > 0);
}

/* Why no library can be made of the lists. */
struct Refused : std::exception {
    explicit Refused(Obstacle o) : why(std::move(o)) {}

    Obstacle why;
};

[[noreturn]] void
refuse(dsd_app_lists_reason reason, const std::string& name) {
    throw Refused({reason, name});
}

[[noreturn]] void
refuse_for_now(const std::string& path) {
    throw Refused(untold(errno, path).what);
}

/* Whether something is at @p path, a link too. What is behind a link to nowhere may be there another time; and what can
   be no name here is one that stays as it is. */
bool
is_there(const std::string& path) {
    const int there = dsd_path_exists_nofollow(path.c_str());
    if (there < 0 ? dsd_path_may_open_later(path.c_str()) != 0 : there == 0 && is_out_of_reach(path)) {
        refuse_for_now(path);
    }
    return there != 0;
}

/* The same for the store or folder @p path, which can be a link: one to nowhere may lead somewhere another time. */
bool
leads_somewhere(const std::string& path) {
    const NamedPlace::There there = place_named(path, false).there;
    if (there == NamedPlace::There::Unknown || (there == NamedPlace::There::No && is_out_of_reach(path))) {
        refuse_for_now(path);
    }
    return there == NamedPlace::There::Yes;
}

/* Whether the imported file @p path can be copied, for which it is opened. */
bool
can_be_copied(const std::string& path) {
    dsd_file_mark_t mark = {};
    std::FILE* const fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    if (fp == nullptr) {
        const int error = errno;
        if (dsd_path_may_open_later(path.c_str()) != 0) {
            errno = error;
            refuse_for_now(path);
        }
        return false;
    }
    const bool looked = dsd_file_stream_mark(fp, &mark) == 0;
    const int error = errno;
    (void)std::fclose(fp);
    if (!looked) {
        errno = error;
        refuse_for_now(path);
    }
    return mark.identity.size <= kMostImportBytes;
}

/* Reads the lists into @p out. */
class WindowReader {
  public:
    WindowReader(const std::string& data_dir, WindowLists* out)
        : m_dir(data_dir), m_imports(data_dir + "/imports/"), m_out(out) {}

    void
    run() {
        (void)leads_somewhere(m_dir + "/imports");
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            read_store(store);
        }
        const std::vector<Json> ranges = read_list(kWindowRanges);
        if (!ranges.empty()) {
            m_out->settings[u"search/ranges"] = list_json(ranges);
        }
        for (const Json& row : read_list(kWindowIndex)) {
            read_import(members_of(row));
        }
        if (m_out->holding.imports.size() > kMostImports) {
            refuse(DSD_APP_LISTS_TOO_MANY, "");
        }
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            for (Row& row : m_out->holding.of(store)) {
                place_files(store, &row.fields);
            }
        }
        m_out->staying.assign(m_staying.begin(), m_staying.end());
        note_lost();
    }

  private:
    /* What may be missing. Of the imported files nobody else says whose they were; the ranges of a Signal search own
       nothing. */
    void
    note_lost() {
        const auto look = [this](const char* name, Store store) {
            const std::vector<std::string>& damaged = m_out->damaged;
            if (std::find(damaged.begin(), damaged.end(), name) != damaged.end()) {
                add_loss(store, Damage::Why::OldStore, name, &m_out->lost);
            }
            for (const std::string& kept : kept_copies(m_dir, name)) {
                add_loss(store, Damage::Why::KeptBefore, kept, &m_out->lost);
            }
        };
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            look(name_of(store), store);
        }
        look(kWindowIndex, Store::Systems);
    }

    /* The text of the store @p name, empty when there is none or when something that is no file is in its place. */
    Json
    read_text(const char* name) {
        const std::string path = m_dir + "/" + name;
        if (!leads_somewhere(path)) {
            return Json();
        }
        const std::string file = canonical(path);
        dsd_path_type type = DSD_PATH_TYPE_FILE;
        FileText read;
        if (dsd_path_type_nofollow(file.c_str(), &type) != 1 || type == DSD_PATH_TYPE_FILE
            || type == DSD_PATH_TYPE_LINK) { /* a link still: Windows does not say where it leads */
            read = read_file(file);
            if (read.look.mark.identity.size > kMostStoreBytes) {
                refuse(DSD_APP_LISTS_TOO_LARGE, name);
            }
            if (read.state != FileText::State::Read) {
                refuse(DSD_APP_LISTS_UNREADABLE, path);
            }
        }
        if (read.text.empty()) {
            m_out->damaged.emplace_back(name);
        }
        return std::move(read.text);
    }

    void
    read_store(Store store) {
        const Json text = read_text(name_of(store));
        StoredRows read;
        if (!text.empty()) {
            read = split_rows(store, text.data(), text.size(), std::string());
        }
        if (read.state == StoredRows::State::CannotRead) {
            refuse(DSD_APP_LISTS_TOO_LARGE, name_of(store));
        }
        if (read.state == StoredRows::State::Damaged) {
            m_out->damaged.emplace_back(name_of(store));
        }
        m_out->holding.of(store) = std::move(read.rows);
    }

    /* The elements of the list in the store @p name that are records. */
    std::vector<Json>
    read_list(const char* name) {
        const Json text = read_text(name);
        std::vector<Json> out;
        const bool is_list = text.empty() || parse_list(text.data(), text.size(), &out);
        const auto others = std::remove_if(out.begin(), out.end(),
                                           [](const Json& json) { return value_of(json).kind != Kind::Object; });
        if (!is_list || others != out.end()) {
            m_out->damaged.emplace_back(name);
        }
        out.erase(others, out.end());
        return out;
    }

    void
    read_import(const Fields& row) {
        const Text named = text_of(value_in(row, u"path"));
        const std::string path = plain_path(named);
        const auto known = m_places.find(path);
        if (named.empty() || m_staying.count(path) != 0
            || (known != m_places.end() && known->second.companion.empty())) {
            return; /* none, or a second row of the same file */
        }
        if (!begins_with(path, m_imports)) { /* also one that is left as it is */
            m_staying.insert(dsd_session::c_text(named));
        } else if (!is_there(path)) {
            m_gone.insert({path, is_from_radioreference(row)});
        } else if (!add(row, path)) {
            m_staying.insert(path);
        }
    }

    /* Gets the files of the bundle of @p row besides @p path, by their names from the folder of that; false when they
       cannot all be copied. */
    bool
    read_bundle(const Fields& row, const std::string& path, std::vector<Companion>* out) const {
        const Text named = text_of(value_in(row, u"bundleRoot"));
        const std::string root = plain_path(named);
        const std::string bundles = m_imports + "bundles/";
        const std::string folder = path.substr(0, path.rfind('/') + 1);
        std::vector<std::string> names;
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        if (named.empty()) {
            return true;
        }
        if (!begins_with(root, bundles) || root.find('/', bundles.size()) != std::string::npos || !is_there(root)
            || dsd_path_type_nofollow(root.c_str(), &type) != 1 || type != DSD_PATH_TYPE_DIR) {
            return false;
        }
        if (!list_files(root, &names)) {
            if (errno != EINVAL && errno != ENAMETOOLONG) { /* a link in it, or what is no file */
                refuse_for_now(root);
            }
            return false;
        }
        for (const std::string& name : names) {
            std::string file = root;
            file.append("/").append(name);
            if (file == path) {
                continue;
            }
            if (!begins_with(file, folder) || !can_be_copied(file)) {
                return false;
            }
            out->push_back({file.substr(folder.size()), file});
        }
        return true;
    }

    /* Adds the file @p path as @p row has it; false when it stays where it is. */
    bool
    add(const Fields& row, const std::string& path) {
        std::vector<Companion> companions;
        dsd_import_record record = {};
        if (!can_be_copied(path) || !read_bundle(row, path, &companions)
            || !read_index_row(row, !companions.empty(), &record)) {
            return false;
        }
        const std::string shown = dsd_session::c_text(text_of(value_in(row, u"name")));
        ImportCopy copy = import_copy(record, shown.empty() ? path.substr(path.rfind('/') + 1) : shown);
        copy.file = path;
        copy.companions = std::move(companions);
        std::set<std::string> maps;
        if (names_in(copy, std::string(), &maps) != Names::Kept) { /* no worse where it is, and perhaps better */
            return false;
        }
        for (Companion& companion : copy.companions) {
            companion.is_map = maps.count(canonical(companion.file)) != 0;
        }
        const std::size_t at = m_out->holding.imports.size();
        std::transform(copy.companions.begin(), copy.companions.end(), std::inserter(m_places, m_places.end()),
                       [at](const Companion& companion) {
                           return std::make_pair(companion.file, ImportPlace{at, companion.name});
                       });
        m_places[path] = {at, std::string()};
        m_out->holding.imports.push_back(std::move(copy));
        return true;
    }

    /* Finds the files that @p fields, a record of @p store, names, and takes out of a system or a scan list what is
       certainly gone. */
    void
    place_files(Store store, Fields* fields) {
        std::vector<Text> gone;
        bool ends_site = false;
        for (const NamedFile& file : files_of(store, *fields)) {
            const std::string path = plain_path(file.path);
            const auto known = m_places.find(path);
            if (!begins_with(path, m_imports) || m_staying.count(path) != 0) {
                continue;
            }
            if (known != m_places.end()) {
                m_out->holding.places[file.path] = known->second;
            } else if (is_there(path)) {
                m_staying.insert(path);
            } else if (store != Store::Profiles) {
                const auto was = m_gone.find(path);
                gone.push_back(file.key);
                ends_site = ends_site || file.key != u"groupCsvPath" || was == m_gone.end() || was->second;
            }
        }
        clear_files(store, gone, store == Store::Systems && ends_site, fields);
    }

    std::string m_dir;
    /* The folder of imported files, with '/' at its end. */
    std::string m_imports;
    WindowLists* m_out;
    /* What is copied. */
    std::map<std::string, ImportPlace> m_places;
    /* What is in the list and gone, and whether it was RadioReference's. */
    std::map<std::string, bool> m_gone;
    std::set<std::string> m_staying;
};

/* Whether @p file in @p fields, a record of @p store, is the copy's from now on. Not when the record takes it for another
   kind of file than the list of imported files says, or a companion for a map or a list and it was not looked into as one:
   nobody knows what that needs beside it. */
bool
is_led(const WindowLists& window, Store store, const Fields& fields, const NamedFile& file) {
    const auto place = window.holding.places.find(file.path);
    if (place == window.holding.places.end() || file.key == u"compiled") {
        return place != window.holding.places.end();
    }
    const ImportCopy& copy = window.holding.imports[place->second.import];
    const std::string kind = record_by_field(store, fields, file.key).rr.kind;
    const std::string& name = place->second.companion;
    if (name.empty()) {
        return kind == copy.record.rr.kind;
    }
    return kind == "chan" ? std::any_of(copy.companions.begin(), copy.companions.end(),
                                        [&name](const Companion& one) { return one.name == name && one.is_map; })
                          : kind != "targets";
}

/* Takes out of the system @p fields what no start on its receiver reads. The window's form saves all of it: a host for a
   receiver on USB too, the one that the form proposes. */
void
leave_out_other_receivers(Fields* fields) {
    struct OnlyFor {
        const char16_t* key = nullptr;
        std::vector<Text> kinds;
    };

    static const std::array<OnlyFor, 5> kFields = {{{u"airspy", {u"airspy"}},
                                                    {u"filePath", {u"file"}},
                                                    {u"host", {u"rtltcp", u"tcp"}},
                                                    {u"port", {u"rtltcp", u"tcp", u"udp"}},
                                                    {u"rtlSerial", {u"usb"}}}};
    const Text kind = text_of(value_in(*fields, u"sourceType"));
    for (const OnlyFor& one : kFields) {
        if (std::find(one.kinds.begin(), one.kinds.end(), kind) == one.kinds.end()) {
            fields->erase(one.key);
        }
    }
}

/* A system as it is compared: with its files by one spelling, and without what no start reads. */
Fields
compared(Fields fields) {
    rename_files(
        Store::Systems,
        [](const NamedFile& file) {
            const std::string plain = plain_path(file.path);
            return plain.empty() ? file.path : dsd_session::from_c_text(plain);
        },
        &fields);
    leave_out_other_receivers(&fields);
    return fields;
}

/* What two systems have in common that are one: the files of the site, and what is tuned on what. Few others have it in
   common, so only those are compared in full. @p fields: as compared(). */
Text
key_of(const Fields& fields) {
    const StoredSystem system = read_system(fields);
    Text out = system.source + u'\n' + system.freq_mhz;
    for (const Text* const part : {&system.channel_csv, &system.group_csv, &system.host, &system.file_path}) {
        out += u'\n' + *part;
    }
    return out;
}

/* Whether the systems @p a and @p b, as compared(), are one, which is there twice: they differ in nothing but what they are
   called, their ids, where the site is, which the window alone knows, who made them and when they were heard, and so
   start the same. Two that name one file need not be the same: two sites can share a list of radio IDs. */
bool
is_same_system(const Fields& a, const Fields& b) {
    static const Text kNoDifference[] = {u"addedBy",  u"hasSitePos",    u"lastHeard", u"name",    u"place",   u"rrSid",
                                         u"rrSiteId", u"rrSiteFreqsHz", u"siteLat",   u"siteLon", u"siteName"};
    const std::vector<Text> others = differing_fields(Store::Systems, a, b);
    return std::all_of(others.begin(), others.end(), [](const Text& key) {
        return std::find(std::begin(kNoDifference), std::end(kNoDifference), key) != std::end(kNoDifference);
    });
}

/* The system @p row of config.ini's receiver, with the power on its antenna input that it had in the terminal, and never
   more. The window's @p settings are for all systems, and it was never started with them: of an RTL-SDR config.ini says
   nothing, so it had none, and has none where they turn it on; and where their extra options choose the receiver, the
   power that config.ini gives its Airspy would be on in another one. */
Row
with_its_own_power(Row row, const StoredSettings& settings) {
    const StoredSystem system = read_system(row.fields);
    if (system.source != u"airspy") {
        if (settings.bias_tee) {
            row.fields[u"biasTee"] = whole_json(0);
        }
    } else if (dsd_session::receiver_option_conflict(system_input(system), system.source, settings.extra_args)
               != dsd_session::MessageId::None) {
        Fields airspy = members_of(row.fields.at(u"airspy"));
        airspy[u"bias_tee"] = text_json(u"0");
        row.fields[u"airspy"] = object_json(airspy);
    }
    return row;
}

/* Adds the systems @p terminals to the window's @p rows, but for one that the window has too, whatever it calls it: as
   config.ini has it, or as it would be added. */
void
add_terminals(const std::vector<Row>& terminals, const StoredSettings& settings, std::vector<Row>* rows) {
    std::multimap<Text, Fields> windows;
    for (const Row& row : *rows) {
        Fields fields = compared(row.fields);
        Text key = key_of(fields);
        windows.emplace(std::move(key), std::move(fields));
    }
    for (const Row& row : terminals) {
        Row added = with_its_own_power(row, settings);
        const Fields before = compared(row.fields);
        const Fields after = compared(added.fields);
        const auto alike = windows.equal_range(key_of(before));
        if (std::none_of(alike.first, alike.second, [&before, &after](const auto& other) {
                return is_same_system(before, other.second) || is_same_system(after, other.second);
            })) {
            rows->push_back(std::move(added));
        }
    }
}

} // namespace

WindowLists
window_lists(const std::string& data_dir, Fields settings) {
    try {
        WindowLists out;
        out.settings = std::move(settings);
        if (!data_dir.empty()) {
            WindowReader(data_dir, &out).run();
        }
        return out;
    } catch (Refused& refused) {
        WindowLists none;
        none.obstacle = std::move(refused.why);
        return none;
    }
}

std::vector<Change::Write>
first_stores(const WindowLists& window, const TerminalSystems& terminal, std::vector<Damage::One>* lost,
             const std::function<Text(const ImportPlace& place)>& path_of) {
    std::vector<Change::Write> out;
    Row settings;
    settings.fields = window.settings;
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        std::vector<Row> rows = window.holding.of(store);
        for (Row& row : rows) {
            const Fields before = row.fields;
            rename_files(
                store,
                [&](const NamedFile& file) {
                    return is_led(window, store, before, file) ? path_of(window.holding.places.at(file.path))
                                                               : file.path;
                },
                &row.fields);
        }
        if (store == Store::Systems) {
            add_terminals(terminal.systems, read_settings(window.settings), &rows);
        }
        if (give_ids(store, &rows, rows.size()).lost) {
            add_loss(store, Damage::Why::OtherId, std::string(), lost);
        }
        out.push_back({store, std::move(rows)});
    }
    for (const auto& field : terminal.settings) {
        Json& here = settings.fields[field.first];
        if (here.empty() || here == text_json(Text())) {
            here = field.second;
        }
    }
    out.push_back({Store::Settings, {settings}});
    return out;
}

} // namespace dsd_library
