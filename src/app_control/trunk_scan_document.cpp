// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef DSD_NEO_TEST_HOOKS
#include <atomic>
#include "trunk_scan_document_internal.h"
#endif

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/scan_options.h>
#include <iterator>
#include <memory>
#include <set>
#include <stdint.h>
#include <string>
#include <utility>
#include <vector>

namespace {
#ifdef DSD_NEO_TEST_HOOKS
/* Test probes (trunk_scan_document_internal.h): counts only, and only in test builds. */
std::atomic<unsigned> g_channel_inspections{0};
std::atomic<unsigned> g_file_validations{0};
#endif

struct Bytes {
    Bytes() = default;
    Bytes(const Bytes&) = delete;
    Bytes& operator=(const Bytes&) = delete;
    std::vector<char> data;

    ~Bytes() {
        if (!data.empty()) {
            DSD_SECURE_ZERO(data.data(), data.size());
        }
    }
};

struct Targets {
    Targets() = default;
    Targets(const Targets&) = delete;
    Targets& operator=(const Targets&) = delete;
    dsd_trunk_scan_target_list list{};

    ~Targets() { dsd_trunk_scan_target_list_reset(&list); }
};

struct Reference {
    size_t offset = 0, length = 0;
    unsigned int row = 0;
    dsd_app_scan_file_kind kind = DSD_APP_SCAN_FILE_CHANNEL;
    std::string field, path, resolved, prefix;
    size_t capacity = 0;
};

struct Document {
    Bytes bytes;
    Targets targets;
    std::vector<Reference> refs;
};

int
fail(char* err, size_t size, const char* reason) {
    if (err && size) {
        DSD_SNPRINTF(err, size, "%s", reason);
    }
    return -1;
}

bool
space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

char*
trim(char* p, bool unquote) {
    while (space(*p)) {
        ++p;
    }
    size_t n = std::strlen(p);
    while (n && space(p[n - 1])) {
        p[--n] = 0;
    }
    if (unquote && n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        p[n - 1] = 0;
        ++p;
    }
    return p;
}

std::string
lower(const char* p) {
    std::string result(p);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; });
    return result;
}

/* Reads @p path whole into @p bytes; @p opened takes the path as expanded and opened (`~` and `${NAME}` expanded), the
   base the engine resolves a document's relative companions against. */
int
readBytes(const char* path, Bytes& bytes, std::string& opened, char* err, size_t size) {
    char resolved[2048];
    FILE* fp = path ? dsd_path_fopen_user_read_file(path, resolved, sizeof resolved) : nullptr;
    if (!fp) {
        return fail(err, size, "Cannot open CSV. Select an existing imported file.");
    }
    const auto closeFile = [](FILE* f) { std::fclose(f); };
    std::unique_ptr<FILE, decltype(closeFile)> file(fp, closeFile);
    opened = resolved; // may throw: the guard above closes the file
    if (std::fseek(fp, 0, SEEK_END)) {
        return fail(err, size, "Cannot read CSV.");
    }
    const long length = std::ftell(fp);
    if (length < 0 || length > 64L * 1024 * 1024 || std::fseek(fp, 0, SEEK_SET)) {
        return fail(err, size, "CSV exceeds the 64 MiB import limit or cannot be read.");
    }
    bytes.data.resize(static_cast<size_t>(length) + 1);
    if (std::fread(bytes.data.data(), 1, static_cast<size_t>(length), fp) != static_cast<size_t>(length)
        || std::memchr(bytes.data.data(), 0, static_cast<size_t>(length))) {
        return fail(err, size, "CSV contains a NUL byte or could not be read completely.");
    }
    return 0;
}

/* The size of the loader's field a reference of @p kind is held in (dsd_app_scan_csv_reference::path_capacity): a target
   row's own files and its -K/-k land in the target's fields, a channel map's key files in the options' (or, without
   options, a buffer of the same size), -G and the DMR key map in the options' fields everywhere. */
size_t
fieldCapacity(dsd_app_scan_file_kind kind, bool channel) {
    switch (kind) {
        case DSD_APP_SCAN_FILE_CHANNEL: return sizeof(dsd_trunk_scan_target::chan_csv);
        case DSD_APP_SCAN_FILE_BANDPLAN: return sizeof(dsd_trunk_scan_target::p25_bandplan_csv);
        case DSD_APP_SCAN_FILE_KEYS_HEX:
            return channel ? sizeof(dsd_scan_options::hex_file) : sizeof(dsd_trunk_scan_target::keys_hex_csv);
        case DSD_APP_SCAN_FILE_KEYS_DEC:
            return channel ? sizeof(dsd_scan_options::dec_file) : sizeof(dsd_trunk_scan_target::keys_dec_csv);
        case DSD_APP_SCAN_FILE_GROUP: return sizeof(dsd_scan_option_values::group_file);
        case DSD_APP_SCAN_FILE_DMR_MAP: return sizeof(dsd_scan_option_values::dmr_map_file);
    }
    return 0;
}

int
addRef(Document& doc, const char* base, unsigned int row, const char* field, const char* path,
       dsd_app_scan_file_kind kind, size_t offset, size_t length, bool channel, const std::string& prefix = {}) {
    if (!*path) {
        return 0;
    }
    char resolved[2048];
    if (dsd_path_resolve_relative_to_file(base, path, resolved, sizeof resolved)) {
        return -1;
    }
    doc.refs.push_back({offset, length, row, kind, field, path, resolved, prefix, fieldCapacity(kind, channel)});
    return 0;
}

struct OptionsContext {
    Document* doc;
    const char* base;
    unsigned int row;
    size_t offset;
    bool channel;
};

int
optionRef(void* ptr, const char* option, const char* path, size_t offset, size_t length, int whole) {
    auto& ctx = *static_cast<OptionsContext*>(ptr);

    static const struct {
        const char* name;
        dsd_app_scan_file_kind kind;
    } options[] = {{"-K", DSD_APP_SCAN_FILE_KEYS_HEX},
                   {"-k", DSD_APP_SCAN_FILE_KEYS_DEC},
                   {"-G", DSD_APP_SCAN_FILE_GROUP},
                   {"--dmr-tg-key-csv", DSD_APP_SCAN_FILE_DMR_MAP}};

    const auto found = std::find_if(std::begin(options), std::end(options), [option](const auto& candidate) {
        return std::strcmp(option, candidate.name) == 0;
    });
    if (found == std::end(options)) {
        return -1;
    }
    return addRef(*ctx.doc, ctx.base, ctx.row, option, path, found->kind, ctx.offset + offset, length, ctx.channel,
                  whole ? std::string(option) + "=" : std::string());
}

struct Columns {
    bool channel = false;
    std::vector<std::string> names;
    int paths[3] = {-1, -1, -1};
};

int
splitFields(char* raw, bool channel, std::vector<char*>& fields) {
    if (!channel) {
        char* cells[32];
        size_t count = 0;
        if (dsd_trunk_scan_split_csv_fields(raw, cells, 32, &count)) {
            return -1;
        }
        fields.assign(cells, cells + count);
        return 0;
    }
    char* cell = raw;
    do {
        fields.push_back(cell);
        char* next = std::strchr(cell, ',');
        if (!next) {
            break;
        }
        *next = 0;
        cell = next + 1;
    } while (true);
    return 0;
}

std::string
fieldName(const Columns& columns, size_t index) {
    if (!columns.channel) {
        // chan_csv is positional, not a recognized optional header. An extra
        // column with that name is opaque user data to the engine.
        if (index != 3 && index < columns.names.size() && columns.names[index] == "chan_csv") {
            return {};
        }
        return index < columns.names.size() ? columns.names[index] : std::string();
    }
    const char* names[] = {"keys_hex_csv", "keys_dec_csv", "options"};
    for (size_t i = 0; i < 3; ++i) {
        if (columns.paths[i] >= 0 && static_cast<size_t>(columns.paths[i]) == index) {
            return names[i];
        }
    }
    return {};
}

/* A row's options cell, the trimmed @p cell at @p offset, read as its loader reads it (dsd_scan_options_parse_cell()).
   A target row's loader has always parsed it without one pair of outer quotes, a channel map's as it is. */
int
inspectOptions(Document& doc, const char* base, unsigned int row, char* cell, size_t offset, bool channel) {
    const size_t length = std::strlen(cell);
    const bool wrapped = length >= 2 && cell[0] == '"' && cell[length - 1] == '"';
    const char* content = wrapped ? cell + 1 : nullptr;
    const size_t content_length = wrapped ? length - 2 : 0;
    const char* value = cell;
    if (wrapped && !channel) {
        cell[length - 1] = 0;
        value = cell + 1;
    }
    /* Offsets are into the content of a spreadsheet-quoted cell, else into the legacy text. */
    const char* origin = dsd_scan_options_cell_csv_quoted(value, content, content_length) ? content : value;
    OptionsContext ctx{&doc, base, row, offset + static_cast<size_t>(origin - cell), channel};
    return dsd_scan_options_visit_cell_files(value, content, content_length, &ctx, optionRef, nullptr);
}

int
inspectField(Document& doc, const char* base, unsigned int row, const std::string& field, const char* value,
             size_t offset, bool channel) {
    if (!*value) {
        return 0;
    }

    static const struct {
        const char* name;
        dsd_app_scan_file_kind kind;
    } paths[] = {{"chan_csv", DSD_APP_SCAN_FILE_CHANNEL},
                 {"p25_bandplan_csv", DSD_APP_SCAN_FILE_BANDPLAN},
                 {"keys_hex_csv", DSD_APP_SCAN_FILE_KEYS_HEX},
                 {"keys_dec_csv", DSD_APP_SCAN_FILE_KEYS_DEC}};

    const auto found =
        std::find_if(std::begin(paths), std::end(paths), [&field](const auto& p) { return field == p.name; });
    return found == std::end(paths)
               ? 0
               : addRef(doc, base, row, found->name, value, found->kind, offset, std::strlen(value), channel);
}

bool
inactiveChannelKeys(const Columns& columns, const std::vector<char*>& fields) {
    if (!columns.channel || dsd_csv_channel_has_slot(fields.front())) {
        return false;
    }
    const int options = columns.paths[2];
    return options < 0 || static_cast<size_t>(options) >= fields.size()
           || !*trim(fields[static_cast<size_t>(options)], false);
}

bool
optionsField(const std::string& field) {
    return field == "options" || field == "relevant_cli_switches";
}

/* Whether a target row's @p cell holds text once trimmed and stripped of one pair of outer quotes, as the target loader
   reads it (scan_unquote()); the cell is left as it is. */
bool
targetCellPresent(const char* cell) {
    while (space(*cell)) {
        ++cell;
    }
    size_t n = std::strlen(cell);
    while (n && space(cell[n - 1])) {
        --n;
    }
    if (n >= 2 && cell[0] == '"' && cell[n - 1] == '"') {
        n -= 2;
    }
    return n > 0;
}

/* Whether a target row has an options cell: its key cells then go through the options merge, where a cell of white
   space names no key file (profile_text_present()). */
bool
targetRowHasOptions(const Columns& columns, const std::vector<char*>& fields) {
    for (size_t col = 0; !columns.channel && col < fields.size(); ++col) {
        if (optionsField(fieldName(columns, col)) && targetCellPresent(fields[col])) {
            return true;
        }
    }
    return false;
}

/* A key cell of white space beside a target row's options: the loader reads no file there (issue #1111). */
bool
blankKeyBesideOptions(const std::string& field, const char* value, bool withOptions) {
    if (!withOptions || (field != "keys_hex_csv" && field != "keys_dec_csv")) {
        return false;
    }
    while (space(*value)) {
        ++value;
    }
    return *value == '\0';
}

int
inspectLine(Document& doc, const char* base, Columns& columns, char* raw, unsigned int row, size_t offset, char* err,
            size_t size) {
    if (row == 1 && columns.channel) {
        return dsd_csv_channel_path_columns(raw, columns.paths) ? fail(err, size, "Invalid channel-map header.") : 0;
    }
    std::vector<char*> fields;
    if (splitFields(raw, columns.channel, fields)) {
        return fail(err, size, "Too many target fields.");
    }
    if (row == 1) {
        std::transform(fields.begin(), fields.end(), std::back_inserter(columns.names),
                       [](char* cell) { return lower(trim(cell, true)); });
        return 0;
    }
    const bool inactive = inactiveChannelKeys(columns, fields);
    const bool withOptions = targetRowHasOptions(columns, fields);
    for (size_t col = 0; col < fields.size(); ++col) {
        const auto field = fieldName(columns, col);
        if (inactive && field != "options") {
            continue;
        }
        int rc = 0;
        if (optionsField(field)) {
            char* cell = trim(fields[col], false);
            const size_t cell_offset = offset + static_cast<size_t>(cell - raw);
            rc = *cell ? inspectOptions(doc, base, row, cell, cell_offset, columns.channel) : 0;
        } else {
            const char* value = trim(fields[col], !columns.channel);
            if (!blankKeyBesideOptions(field, value, withOptions)) {
                rc = inspectField(doc, base, row, field, value, offset + static_cast<size_t>(value - raw),
                                  columns.channel);
            }
        }
        if (rc) {
            if (err && size) {
                DSD_SNPRINTF(err, size, "row %u: %s has an invalid path or option operand", row, field.c_str());
            }
            return -1;
        }
    }
    return 0;
}

int
inspectDocument(const char* path, const char* base, bool channel, Document& doc, char* err, size_t size) {
    if (err && size) {
        err[0] = 0;
    }
    std::string opened;
    if (readBytes(path, doc.bytes, opened, err, size)) {
        return -1;
    }
    if (!base) {
        base = opened.c_str(); // as the engine resolves: against the expanded path, never the text as given
    }
    if (!channel && dsd_trunk_scan_load_targets_csv(path, nullptr, &doc.targets.list, err, size)) {
        return -1;
    }
    const size_t length = doc.bytes.data.size() - 1;
    Columns columns;
    columns.channel = channel;
    unsigned int row = 0;
    for (size_t begin = 0; begin < length;) {
        size_t end = begin;
        while (end < length && doc.bytes.data[end] != '\n') {
            ++end;
        }
        Bytes line;
        // end <= length, so end + 1 stays within the buffer readBytes() sized with its terminator: the row and one
        // byte past it come over in a single allocation (Bytes wipes it), and that byte becomes the terminator.
        const char* bytes = doc.bytes.data.data();
        line.data.assign(bytes + begin, bytes + end + 1);
        line.data.back() = '\0';
        if (!channel) {
            // A target row is what the loader reads of the line: an embedded CR ends it there.
            dsd_trunk_scan_csv_line_end(line.data.data());
        }
        if (inspectLine(doc, base, columns, line.data.data(), ++row, begin, err, size)) {
            return -1;
        }
        begin = end + 1;
    }
    return 0;
}

const char*
targetTypeName(dsd_trunk_scan_target_type type) {
    /* The parser's own spellings, so a type added there is named here too (issue #890). */
    return dsd_trunk_scan_target_type_name(type);
}

dsd_app_scan_csv_target
describe(const dsd_trunk_scan_target& t, const dsd_scan_option_baseline* baseline) {
    dsd_app_scan_csv_target result{};
    DSD_SNPRINTF(result.id, sizeof result.id, "%s", t.id);
    DSD_SNPRINTF(result.type, sizeof result.type, "%s", targetTypeName(t.type));
    const char* modulation = "";
    switch (t.modulation) {
        case DSD_TRUNK_SCAN_MODULATION_AUTO: modulation = "auto"; break;
        case DSD_TRUNK_SCAN_MODULATION_C4FM: modulation = "c4fm"; break;
        case DSD_TRUNK_SCAN_MODULATION_CQPSK: modulation = "cqpsk"; break;
        case DSD_TRUNK_SCAN_MODULATION_GFSK: modulation = "gfsk"; break;
        default: break;
    }
    DSD_SNPRINTF(result.modulation, sizeof result.modulation, "%s", modulation);
    result.frequency_hz = t.frequency_hz;
    result.row = t.csv_row;
    result.dwell_ms = t.dwell_is_set ? t.dwell_ms : -1;
    result.hold_ms = t.activity_hold_is_set ? t.activity_hold_ms : -1;
    result.gain_db = t.rtl_gain_is_set ? t.rtl_gain_db : -1;
    result.squelch_db_set = (t.row_options.present & DSD_SCAN_OPT_SQUELCH) ? 1 : 0;
    result.squelch_db = result.squelch_db_set ? t.row_options.squelch_db : 0;
    result.squelch_mode =
        result.squelch_db_set ? dsd_squelch_mode_or_level(t.row_options.squelch_mode) : DSD_SQUELCH_MODE_LEVEL;
    result.squelch_margin_db = dsd_squelch_mode_is_dynamic(result.squelch_mode) ? t.row_options.squelch_margin_db : 0;
    result.bandwidth_hz = (t.row_options.present & DSD_SCAN_OPT_BANDWIDTH) ? t.row_options.channel_bw_hz : -1;
    result.tone_filter = dsd_scan_option_tone_summary(&t.row_options, result.tone_list, sizeof result.tone_list);
    dsd_scan_option_receive_summary_against(&t.row_options, baseline, result.receive_summary,
                                            sizeof result.receive_summary);
    return result;
}

bool
safeReplacement(const char* path) {
    if (!path || !*path || *path == '-') {
        return false;
    }
    for (const char* p = path; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '/' || *p == '.'
              || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

int
validateReference(const Reference& ref) {
#ifdef DSD_NEO_TEST_HOOKS
    g_file_validations.fetch_add(1U, std::memory_order_relaxed);
#endif
    dsd_csv_validation stats{};
    switch (ref.kind) {
        case DSD_APP_SCAN_FILE_CHANNEL: return dsd_csv_validate_chan_file(ref.resolved.c_str(), &stats);
        case DSD_APP_SCAN_FILE_BANDPLAN:
            return dsd_csv_validate_p25_bandplan_file(ref.resolved.c_str(), &stats) || !stats.accepted ? -1 : 0;
        // A key file its loader refuses (issue #1037 S6) is not admitted.
        case DSD_APP_SCAN_FILE_KEYS_HEX: return dsd_csv_admit_key_file(ref.resolved.c_str(), 1, &stats);
        case DSD_APP_SCAN_FILE_KEYS_DEC: return dsd_csv_admit_key_file(ref.resolved.c_str(), 0, &stats);
        case DSD_APP_SCAN_FILE_GROUP: return dsd_csv_validate_group_file(ref.resolved.c_str(), &stats);
        case DSD_APP_SCAN_FILE_DMR_MAP: {
            dsd_dmr_key_map map{};
            return dsd_dmr_key_map_load(ref.resolved.c_str(), &map);
        }
    }
    return -1;
}

/**
 * The referenced files one validation call has found valid, by kind and resolved path, so a file many rows name is
 * checked once. Only passes are kept: the first failure ends the call, so its error is the one checking every row again
 * would report.
 */
struct Validated {
    std::set<std::pair<int, std::string>> files;    // validateReference() passed
    std::set<std::pair<int, std::string>> complete; // validateCompleteReference() passed
};

std::pair<int, std::string>
validationKey(const Reference& ref) {
    return {static_cast<int>(ref.kind), ref.resolved};
}

/** validateReference(), once per file a call meets. */
bool
validOnce(const Reference& ref, std::set<std::pair<int, std::string>>& valid) {
    const auto key = validationKey(ref);
    if (valid.count(key) != 0) {
        return true;
    }
    if (validateReference(ref) != 0) {
        return false;
    }
    valid.insert(key);
    return true;
}

int
validateCompleteReference(const Reference& ref, Validated& seen, char* err, size_t size) {
    const auto key = validationKey(ref);
    if (seen.complete.count(key) != 0) {
        return 0;
    }
    if (ref.kind == DSD_APP_SCAN_FILE_CHANNEL) {
        Document channel;
        char detail[256] = {};
#ifdef DSD_NEO_TEST_HOOKS
        g_channel_inspections.fetch_add(1U, std::memory_order_relaxed);
#endif
        if (inspectDocument(ref.resolved.c_str(), nullptr, true, channel, detail, sizeof detail)) {
            if (err && size) {
                DSD_SNPRINTF(err, size, "row %u chan_csv: %s", ref.row, detail);
            }
            return -1;
        }
        const auto invalid = std::find_if(channel.refs.begin(), channel.refs.end(),
                                          [&seen](const Reference& leaf) { return !validOnce(leaf, seen.files); });
        if (invalid != channel.refs.end()) {
            if (err && size) {
                DSD_SNPRINTF(err, size,
                             "row %u chan_csv: channel row %u %s companion is missing, unreadable or invalid", ref.row,
                             invalid->row, invalid->field.c_str());
            }
            return -1;
        }
    }
    if (!validOnce(ref, seen.files)) {
        if (err && size) {
            DSD_SNPRINTF(err, size, "row %u: %s companion is missing, unreadable or invalid", ref.row,
                         ref.field.c_str());
        }
        return -1;
    }
    seen.complete.insert(key);
    return 0;
}
} // namespace

extern "C" int
dsd_app_scan_csv_inspect(const char* path, const char* base_path, int channel_map,
                         const dsd_app_scan_csv_callbacks* callbacks, char* err, size_t err_sz) {
    try {
        Document doc;
        if (inspectDocument(path, base_path, channel_map != 0, doc, err, err_sz)) {
            return -1;
        }
        if (callbacks && callbacks->target) {
            for (size_t i = 0; i < doc.targets.list.count; ++i) {
                const auto target = describe(doc.targets.list.targets[i], callbacks->baseline);
                callbacks->target(&target, callbacks->context);
            }
        }
        if (callbacks && callbacks->reference) {
            for (size_t i = 0; i < doc.refs.size(); ++i) {
                const auto& r = doc.refs[i];
                const dsd_app_scan_csv_reference ref{
                    i, r.row, r.kind, r.field.c_str(), r.path.c_str(), r.resolved.c_str(), r.capacity};
                callbacks->reference(&ref, callbacks->context);
            }
        }
        return 0;
    } catch (...) {
        return fail(err, err_sz, "Cannot allocate CSV inspection storage.");
    }
}

namespace {
int
replacementPaths(const Document& doc, const dsd_app_scan_csv_replacement* replacements, size_t count,
                 std::vector<const char*>& paths, char* err, size_t size) {
    if (count != doc.refs.size() || (count && !replacements)) {
        return fail(err, size, "Select all companion files.");
    }
    const size_t length = doc.bytes.data.size() - 1;
    size_t end = 0;
    for (const auto& r : doc.refs) {
        if (r.offset < end || r.offset > length || r.length > length - r.offset) {
            return fail(err, size, "Invalid companion replacement.");
        }
        end = r.offset + r.length;
    }
    paths.resize(count, nullptr);
    for (size_t i = 0; i < count; ++i) {
        const auto& r = replacements[i];
        if (r.reference_index >= count || paths[r.reference_index] || !safeReplacement(r.relative_path)) {
            return fail(err, size, "Invalid companion replacement.");
        }
        paths[r.reference_index] = r.relative_path;
    }
    return 0;
}

struct Output {
    Output() = default;
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    FILE* file = nullptr;
    char path[2048] = {};

    ~Output() {
        if (file) {
            std::fclose(file);
        }
        if (path[0]) {
            (void)dsd_remove_file(path);
        }
    }
};

/* The references lie in order inside the document (replacementPaths() checked), so only a write can fail. */
bool
writeReplacements(FILE* fp, const Document& doc, const std::vector<const char*>& paths) {
    size_t copied = 0;
    const size_t size = doc.bytes.data.size() - 1;
    for (size_t i = 0; i < doc.refs.size(); ++i) {
        const auto& r = doc.refs[i];
        const auto replacement = r.prefix + paths[i];
        if (std::fwrite(doc.bytes.data.data() + copied, 1, r.offset - copied, fp) != r.offset - copied
            || std::fwrite(replacement.data(), 1, replacement.size(), fp) != replacement.size()) {
            return false;
        }
        copied = r.offset + r.length;
    }
    return std::fwrite(doc.bytes.data.data() + copied, 1, size - copied, fp) == size - copied;
}

/* A destination write's failure: DSD_APP_SCAN_CSV_WRITE_FAILED, with errno still saying why once @p output's temporary
   file is gone. */
int
writeFailure(Output& output, char* err, size_t size, const char* reason) {
    const int saved = errno;
    if (output.path[0]) {
        (void)dsd_remove_file(output.path);
        output.path[0] = 0;
    }
    (void)fail(err, size, reason);
    errno = saved;
    return DSD_APP_SCAN_CSV_WRITE_FAILED;
}

int
writeDocument(const Document& doc, const char* destination, const std::vector<const char*>& paths, char* err,
              size_t size) {
    Output output;
    output.file = dsd_fopen_private_temp_for_replace(destination, output.path, sizeof output.path, "wb");
    if (!output.file) {
        return writeFailure(output, err, size, "Cannot create private CSV staging file.");
    }
    bool ok = writeReplacements(output.file, doc, paths);
    if (std::fclose(output.file)) {
        ok = false;
    }
    output.file = nullptr;
    if (!ok || dsd_replace_file_with_temp(output.path, destination)) {
        return writeFailure(output, err, size, "Cannot write complete target CSV.");
    }
    output.path[0] = 0;
    return 0;
}
} // namespace

extern "C" int
dsd_app_scan_csv_rewrite(const char* path, const char* base_path, int channel_map, const char* destination,
                         const dsd_app_scan_csv_replacement* replacements, size_t count, char* err, size_t err_sz) {
    try {
        if (!destination || (path && !std::strcmp(path, destination))) {
            return fail(err, err_sz, "Invalid CSV staging destination.");
        }
        Document doc;
        if (inspectDocument(path, base_path, channel_map != 0, doc, err, err_sz)) {
            return -1;
        }
        std::vector<const char*> paths;
        if (replacementPaths(doc, replacements, count, paths, err, err_sz)) {
            return -1;
        }
        return writeDocument(doc, destination, paths, err, err_sz);
    } catch (...) {
        return fail(err, err_sz, "Cannot allocate CSV rewrite storage.");
    }
}

extern "C" int
dsd_app_trunk_scan_validate_bundle(const char* path, int* count, uint32_t* first_hz, char* err, size_t err_sz) {
    if (count) {
        *count = 0;
    }
    if (first_hz) {
        *first_hz = 0;
    }
    try {
        Document doc;
        if (inspectDocument(path, nullptr, false, doc, err, err_sz)) {
            return -1;
        }
        // Rows that name the same file share one check of it (a targets list may name one large channel map on every
        // row): same results, each file read once.
        Validated seen;
        const auto invalid = std::find_if(doc.refs.begin(), doc.refs.end(), [&seen, err, err_sz](const Reference& ref) {
            return validateCompleteReference(ref, seen, err, err_sz) != 0;
        });
        if (invalid != doc.refs.end()) {
            return -1;
        }
        if (doc.targets.list.count > INT_MAX) {
            return fail(err, err_sz, "Too many targets.");
        }
        if (count) {
            *count = static_cast<int>(doc.targets.list.count);
        }
        if (first_hz && doc.targets.list.count) {
            *first_hz = doc.targets.list.targets[0].frequency_hz;
        }
        return 0;
    } catch (...) {
        return fail(err, err_sz, "Cannot allocate CSV validation storage.");
    }
}

#ifdef DSD_NEO_TEST_HOOKS
extern "C" void
dsd_app_trunk_scan_test_reset_counts(void) {
    g_channel_inspections.store(0U, std::memory_order_relaxed);
    g_file_validations.store(0U, std::memory_order_relaxed);
}

extern "C" unsigned
dsd_app_trunk_scan_test_channel_inspections(void) {
    return g_channel_inspections.load(std::memory_order_relaxed);
}

extern "C" unsigned
dsd_app_trunk_scan_test_file_validations(void) {
    return g_file_validations.load(std::memory_order_relaxed);
}
#endif
