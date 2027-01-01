// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/path_policy.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"

namespace dsd_library {

namespace {

using dsd_session::c_text;
using dsd_session::from_c_text;
using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::ScanProtocol;

/* ---- Paths ---- */

/* An absolute path by its text: where ".." ends, and the parts below, "." and ".." resolved. */
struct PathParts {
    /* Empty for "/". On Windows also a drive ("C:") or a share ("//server/share"). */
    std::string root;
    std::vector<std::string> below;
};

#ifdef _WIN32
/* @p path with "/" alone. */
std::string
with_slashes(const std::string& path) {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

/* How many characters of @p path, which has "/" alone, are its root. */
std::size_t
root_size(const std::string& path) {
    if (path.size() >= 2 && path[1] == ':') {
        return 2;
    }
    if (path.compare(0, 2, "//") != 0) {
        return 0;
    }
    const std::size_t share = path.find('/', 2);
    return share == std::string::npos ? path.size() : std::min(path.find('/', share + 1), path.size());
}
#else
std::string
with_slashes(const std::string& path) {
    return std::string(path);
}
#endif

PathParts
parts_of(const std::string& path) {
    PathParts out;
    std::string rest = with_slashes(path);
#ifdef _WIN32
    out.root = rest.substr(0, root_size(rest));
    rest.erase(0, out.root.size());
#endif
    rest += '/';
    std::string part;
    for (const char c : rest) {
        if (c != '/') {
            part += c;
            continue;
        }
        if (part == ".." && !out.below.empty()) {
            out.below.pop_back();
        } else if (!part.empty() && part != "." && part != "..") {
            out.below.push_back(part);
        }
        part.clear();
    }
    return out;
}

bool
is_same_part(const std::string& one, const std::string& two) {
#ifdef _WIN32
    return dsd_session::upper_ascii(from_c_text(one)) == dsd_session::upper_ascii(from_c_text(two));
#else
    return one == two;
#endif
}

/* ---- Target files ---- */

void
keep_target(const dsd_app_scan_csv_target* target, void* context) {
    auto* const out = static_cast<ScanFileTargets*>(context);
    out->hz.push_back(target->frequency_hz);
    const ScanProtocol* const protocol = dsd_session::scan_protocol_for_type(from_c_text(target->type));
    if (protocol == nullptr) {
        return;
    }
    out->tetra |= protocol == dsd_session::scan_protocol_by_id(u"tetra_dmo");
    if (protocol->analog_kind >= 0) {
        out->analog.push_back(
            {u"Target " + from_c_text(target->id), protocol->analog_kind, std::max(target->bandwidth_hz, 0)});
    }
}

/* One file that a target file names: its number there, and the path it leads to. */
using NamedFile = std::pair<std::size_t, std::string>;

void
keep_reference(const dsd_app_scan_csv_reference* reference, void* context) {
    static_cast<std::vector<NamedFile>*>(context)->emplace_back(reference->index, reference->resolved_path);
}

/* Whether the target file @p copy, as the decoder reads it, names the very files of @p wanted. What a path leads to is
   asked of the system: a link on the way makes ".." another folder than the text says. */
bool
names_same_files(const std::string& copy, const std::vector<NamedFile>& wanted) {
    std::vector<NamedFile> named;
    const dsd_app_scan_csv_callbacks callbacks = {nullptr, keep_reference, &named, nullptr};
    return dsd_app_scan_csv_inspect(copy.c_str(), nullptr, 0, &callbacks, nullptr, 0) == 0
           && std::equal(named.begin(), named.end(), wanted.begin(), wanted.end(),
                         [](const NamedFile& one, const NamedFile& two) {
                             int same = 0;
                             return one.first == two.first
                                    && dsd_path_same_file(one.second.c_str(), two.second.c_str(), &same) == 0
                                    && same != 0;
                         });
}

std::string
or_else(const char* detail, const char* otherwise) {
    return detail[0] != '\0' ? detail : otherwise;
}

} // namespace

std::string
path_seen_from(const std::string& folder, const std::string& file) {
    const PathParts start = parts_of(folder);
    const PathParts end = parts_of(file);
    if (!is_same_part(start.root, end.root)) {
        return with_slashes(file);
    }
    const std::vector<std::string>& from = start.below;
    const std::vector<std::string>& to = end.below;
    std::size_t shared = 0;
    while (shared < from.size() && shared < to.size() && is_same_part(from[shared], to[shared])) {
        ++shared;
    }
    std::string out;
    for (std::size_t i = shared; i < from.size(); ++i) {
        out += "../";
    }
    for (std::size_t i = shared; i < to.size(); ++i) {
        out += to[i] + "/";
    }
    return out.empty() ? "." : out.substr(0, out.size() - 1);
}

std::string
absolute_path(const std::string& path) {
    PathParts parts = parts_of(path);
    if (dsd_path_is_absolute(path.c_str()) == 0) {
        char here[4096];
        if (dsd_path_canonical(".", here, sizeof here) != 0) {
            return path;
        }
        parts = parts_of(std::string(here) + "/" + path);
    }
    std::string out = parts.root;
    for (const std::string& part : parts.below) {
        out += "/" + part;
    }
    return parts.below.empty() ? out + "/" : out;
}

std::string
copy_scan_file(const Text& source, const Text& destination) {
    const std::string from = c_text(source);
    const std::string to = c_text(destination);
    const std::string folder = to.substr(0, to.find_last_of("/\\"));
    std::vector<NamedFile> named;
    const dsd_app_scan_csv_callbacks callbacks = {nullptr, keep_reference, &named, nullptr};
    char detail[512] = {};
    if (dsd_app_scan_csv_inspect(from.c_str(), nullptr, 0, &callbacks, detail, sizeof detail) != 0) {
        return or_else(detail, "it cannot be read");
    }
    std::vector<NamedFile> seen = named;
    for (NamedFile& file : seen) {
        file.second = path_seen_from(folder, file.second);
    }
    std::vector<dsd_app_scan_csv_replacement> replacements;
    std::transform(seen.begin(), seen.end(), std::back_inserter(replacements),
                   [](const NamedFile& file) { return dsd_app_scan_csv_replacement{file.first, file.second.c_str()}; });
    if (dsd_app_scan_csv_rewrite(from.c_str(), nullptr, 0, to.c_str(), replacements.data(), replacements.size(), detail,
                                 sizeof detail)
            != 0
        || dsd_app_trunk_scan_validate_bundle(to.c_str(), nullptr, nullptr, detail, sizeof detail) != 0) {
        return or_else(detail, "it cannot be written");
    }
    return names_same_files(to, named) ? std::string() : "a file that it names is another one seen from there";
}

Message
read_scan_file(const Text& path, ScanFileTargets* out) {
    *out = ScanFileTargets();
    const dsd_app_scan_csv_callbacks callbacks = {keep_target, nullptr, out, nullptr};
    char detail[512] = {};
    if (dsd_app_scan_csv_inspect(c_text(path).c_str(), nullptr, 0, &callbacks, detail, sizeof detail) == 0) {
        return {};
    }
    return detail[0] != '\0' ? Message{MessageId::ReaderSaid, {from_c_text(detail)}}
                             : Message{MessageId::ScanFileGone, {}};
}

Message
scan_side_files_error(const std::vector<Text>& paths) {
    return std::all_of(paths.begin(), paths.end(), is_readable_file) ? Message() : Message{MessageId::ScanSideFile, {}};
}

Message
scan_fallback_error(const Text& group_csv, const Text& source_csv) {
    dsd_csv_validation stats = {};
    const bool loads = (group_csv.empty() || dsd_csv_validate_group_file(c_text(group_csv).c_str(), &stats) == 0)
                       && (source_csv.empty() || dsd_csv_validate_src_file(c_text(source_csv).c_str(), &stats) == 0);
    return loads ? Message() : Message{MessageId::ScanFallbackFiles, {}};
}

} // namespace dsd_library
