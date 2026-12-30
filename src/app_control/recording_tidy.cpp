// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* One pass of the storage limit over the recording folders (recording_tidy.h). What counts and what is looked at before
   a removal are the window's (src/ui/qt/recording_store.cpp); UI_QT_RECORDING_TIDY holds the two together. */

#include <dsd-neo/app_control/recording_tidy.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_limit.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "library/library_commit.h"
#include "library/library_files.h"
#include "library/stored_json.h"
#include "session/text_rules.h"

namespace dsd_library {

namespace {

constexpr std::size_t kMostMarkerBytes = std::size_t{64} * 1024;
/* No journal has a line like this. One that has names no recording. */
constexpr std::size_t kMostLineBytes = std::size_t{1024} * 1024;
constexpr std::uint64_t kWaitForLibraryNs = 250000000;
/* A count that is older is made again before the next removal: somebody can have removed recordings by hand. */
constexpr std::uint64_t kFreshNs = 2000000000;
constexpr int kMostCounts = 32;
constexpr unsigned kFilesBetweenStops = 64;

/* ---- What is said once ---- */

std::mutex g_said_mutex;
std::string g_said_unread;
std::string g_said_refused;

/* Says @p text, about the file @p path, unless it was the last thing said through @p said. */
void
say_once(std::string* said, const char* text, const std::string& path, int error) {
    const std::string now = path + ": " + std::strerror(error);
    const std::lock_guard<std::mutex> guard(g_said_mutex);
    if (*said != now) {
        *said = now;
        LOG_ERROR("Call recordings: %s: %s\n", text, now.c_str());
    }
}

/* ---- What lies in a folder ---- */

enum class Reading {
    Whole,
    /* Nothing is there, or it is certain that it is none of the program's files. */
    None,
    /* It is there, or may be, and cannot be read now: errno. */
    Failed,
    Stopped
};

struct CloseFile {
    void
    operator()(std::FILE* fp) const {
        (void)std::fclose(fp);
    }
};

using File = std::unique_ptr<std::FILE, CloseFile>;

/* Whether the folder at @p folder has an owner. */
Reading
read_marker(const std::string& folder) {
    const std::string path = folder + "/folder.json";
    const File file(dsd_fopen_existing_regular_file(path.c_str(), "rb"));
    if (!file) {
        const int error = errno;
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        const int there = dsd_path_type_nofollow(path.c_str(), &type);
        errno = error;
        return there == 0 || (there == 1 && type != DSD_PATH_TYPE_FILE) ? Reading::None : Reading::Failed;
    }
    std::vector<char> text(kMostMarkerBytes + 1);
    const std::size_t size = std::fread(text.data(), 1, text.size(), file.get());
    if (std::ferror(file.get()) != 0) {
        return Reading::Failed;
    }
    Fields fields;
    if (size > kMostMarkerBytes || !parse_object(text.data(), size, &fields)) {
        return Reading::None;
    }
    const Value uid = value_in(fields, u"uid");
    return uid.kind == Kind::String && !uid.text.empty() ? Reading::Whole : Reading::None;
}

/* A recording as its journal names it. */
struct Published {
    std::string id;
    /* Below the journal's folder, with '/'. */
    std::string file;
    std::int64_t start = 0;
};

/* A name that leads to nowhere but into the journal's folder. */
bool
stays_inside(const std::string& file) {
    if (file.find_first_of(std::string("\\:\0", 3)) != std::string::npos) {
        return false;
    }
    for (std::size_t begin = 0; begin <= file.size();) {
        const std::size_t end = std::min(file.find('/', begin), file.size());
        const std::string part = file.substr(begin, end - begin);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        begin = end + 1;
    }
    return true;
}

/* Whether @p line of a journal names a recording. */
bool
read_line(const std::string& line, Published* out) {
    Fields fields;
    if (!parse_object(line.data(), line.size(), &fields)) {
        return false;
    }
    const Value version = value_in(fields, u"v");
    const Value type = value_in(fields, u"type");
    const Value file = value_in(fields, u"file");
    if (version.kind != Kind::Whole || version.whole != 1 || type.kind != Kind::String || type.text != u"publish"
        || file.kind != Kind::String || dsd_session::has_lone_surrogate(file.text)) {
        return false;
    }
    const Value id = value_in(fields, u"id");
    const Value start = value_in(fields, u"start");
    out->id = id.kind == Kind::String ? dsd_session::c_text(id.text) : std::string();
    out->file = dsd_session::c_text(file.text);
    out->start = start.kind == Kind::Whole ? std::max<std::int64_t>(start.whole, 0) : 0;
    return stays_inside(out->file);
}

/* Gives each whole line of the journal at @p path to @p take, asking @p stop now and then. A line without an end is
   still being written, or was torn. */
template <typename Take, typename Stop>
Reading
read_journal(const std::string& path, const Take& take, const Stop& stop) {
    const File file(dsd_fopen_existing_regular_file(path.c_str(), "rb"));
    if (!file) {
        /* No journal only when its folder is there without one, which the second question asks as well. */
        dsd_file_identity_t none = {};
        return errno == ENOENT && dsd_path_file_identity(path.c_str(), &none) != 0 && errno == ENOENT ? Reading::None
                                                                                                      : Reading::Failed;
    }
    std::string line;
    std::array<char, 16384> part = {};
    std::size_t size = 0;
    while ((size = std::fread(part.data(), 1, part.size(), file.get())) > 0) {
        if (stop()) {
            return Reading::Stopped;
        }
        const char* at = part.data();
        const char* const end = at + size;
        for (const char* stop_at = std::find(at, end, '\n'); stop_at != end; stop_at = std::find(at, end, '\n')) {
            line.append(at, stop_at);
            if (line.size() <= kMostLineBytes) {
                take(line);
            }
            line.clear();
            at = stop_at + 1;
        }
        if (line.size() <= kMostLineBytes) {
            line.append(at, end);
        }
    }
    return std::ferror(file.get()) == 0 ? Reading::Whole : Reading::Failed;
}

/* Whose unfinished recording the file @p name is, by the 16 digits in "TEMP_<date>_<time>_<digits>_<number>", with
   ".wav" or not; empty when it is none. */
std::string
unfinished_token(std::string name) {
    static const std::string kShape = "TEMP_dddddddd_dddddd_xxxxxxxxxxxxxxxx_";
    constexpr std::size_t kToken = 21;
    const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wav") == 0) {
        name.resize(name.size() - 4);
    }
    const bool fits =
        name.size() > kShape.size() && std::equal(kShape.begin(), kShape.end(), name.begin(), [&](char shape, char c) {
            return shape == 'd' ? is_digit(c) : shape == 'x' ? is_digit(c) || (c >= 'A' && c <= 'F') : c == shape;
        });
    const auto number = name.begin() + static_cast<std::ptrdiff_t>(std::min(kShape.size(), name.size()));
    return fits && std::all_of(number, name.end(), is_digit) ? name.substr(kToken, 16) : std::string();
}

std::string
own_token() {
    char token[DSD_WAV_TEMP_TOKEN_TEXT_SIZE];
    return dsd_wav_temp_token_text(token, sizeof token) == 0 ? token : "";
}

/* Texts that a C function gives one by one. Nothing may be thrown through it. */
struct Texts {
    std::vector<std::string> all;
    bool memory = true;

    std::vector<std::string>
    get() {
        if (!memory) {
            throw std::bad_alloc();
        }
        return std::move(all);
    }
};

void
take_text(void* to, const char* text) {
    auto* const texts = static_cast<Texts*>(to);
    try {
        if (text != nullptr) {
            texts->all.emplace_back(text);
        }
    } catch (const std::bad_alloc&) {
        texts->memory = false;
    }
}

int
take_name(const char* name, void* user) {
    take_text(user, name);
    return static_cast<const Texts*>(user)->memory ? 0 : 1;
}

/* A folder looked at while no other program has it: held here for that, unless a session of this program holds it. */
class Look {
  public:
    explicit Look(const std::string& folder) {
        const dsd_app_recording_answer answer = dsd_app_recording_folder_hold(folder.c_str(), &m_hold);
        m_ours = answer == DSD_APP_RECORDING_LOCKED
                 || (answer == DSD_APP_RECORDING_BUSY && dsd_app_recording_folder_held_here(folder.c_str()) != 0);
    }

    ~Look() { dsd_app_recording_hold_release(&m_hold); }

    Look(const Look&) = delete;
    Look& operator=(const Look&) = delete;

    /* False: somebody else has it, or may have. */
    bool
    ours() const {
        return m_ours;
    }

  private:
    dsd_app_recording_hold* m_hold = nullptr;
    bool m_ours = false;
};

/* ---- What was counted ---- */

struct Recording {
    /* Its folder's place in Count::folders. */
    std::uint32_t folder = 0;
    bool unfinished = false;
    /* Another program may have its folder. */
    bool elsewhere = false;
    /* It is one this program writes, whatever the journal says. */
    bool ours = false;
    std::int64_t start = 0;
    /* Below the folder. Empty: it turned out to be none. */
    std::string file;
    dsd_file_mark_t mark = {};
};

struct Count {
    /* Each with a '/' behind it: they compare then as the whole paths do. */
    std::vector<std::string> folders;
    std::vector<Recording> recordings;
    /* The recordings that have an id, by that: one that comes again, in a copy of a folder, counts once. */
    std::unordered_map<std::string, std::size_t> ids;

    std::string
    name(const Recording& recording) const {
        return folders[recording.folder] + recording.file;
    }

    int
    compare(std::size_t a, std::size_t b) const {
        const Recording& one = recordings[a];
        const Recording& two = recordings[b];
        return one.folder == two.folder ? one.file.compare(two.file) : folders[one.folder].compare(folders[two.folder]);
    }
};

/* ---- What a saved system or a session plays ---- */

/* @p path as two spellings of one path compare. */
std::string
comparable(const std::string& path) {
#if DSD_PLATFORM_WIN_NATIVE
    std::string out = path;
    std::transform(out.begin(), out.end(), out.begin(), [](char c) {
        return c == '\\' ? '/' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    });
    return out;
#else
    return path;
#endif
}

std::string
canonical(const std::string& path) {
    std::array<char, 4096> out = {};
    return dsd_path_canonical(path.c_str(), out.data(), out.size()) == 0 ? out.data() : std::string();
}

/* The files that stay, by what they are on the disk, and by name for one that cannot be looked at. */
class Kept {
  public:
    Kept(const std::string& root, const std::vector<std::string>& played)
        : m_roots({comparable(root), comparable(canonical(root))}) {
        for (const std::string& path : played) {
            /* As it is written, and as a function that opens a file for the user takes it. */
            std::array<char, 4096> opened = {};
            std::set<std::string> forms = {path};
            if (dsd_path_expand_user(path.c_str(), opened.data(), opened.size()) == 0) {
                forms.insert(opened.data());
                forms.insert(canonical(opened.data()));
            }
            std::for_each(forms.begin(), forms.end(), [this](const std::string& form) { add(form); });
        }
    }

    bool
    has(const std::string& name, const dsd_file_mark_t& mark) const {
        return std::any_of(m_objects.begin(), m_objects.end(),
                           [&mark](const dsd_file_object_t& object) {
                               return dsd_file_object_same(&object, &mark.object) == 1;
                           })
               || (!m_names.empty() && m_names.count(comparable(name)) != 0);
    }

  private:
    void
    add(const std::string& path) {
        dsd_file_object_t object = {};
        if (!path.empty() && dsd_path_object(path.c_str(), &object) == 0) {
            m_objects.push_back(object);
        }
        const std::string name = comparable(path);
        for (const std::string& root : m_roots) {
            if (!root.empty() && name.compare(0, root.size() + 1, root + "/") == 0) {
                m_names.insert(name.substr(root.size() + 1));
            }
        }
    }

    std::array<std::string, 2> m_roots;
    std::vector<dsd_file_object_t> m_objects;
    /* Below the root. */
    std::set<std::string> m_names;
};

/* ---- The pass ---- */

/* How a step ended. */
enum class Step {
    Through,
    /* What was counted is not so any more. */
    Again,
    HeldBack,
    Stopped
};

class Pass {
  public:
    Pass(const dsd_app_tidy_request& request, std::string root)
        : m_request(request), m_root(std::move(root)), m_own_token(own_token()) {}

    /* Notes which folder the root is: before the lock in it is taken, which is for that one alone. */
    bool
    begin() {
        return dsd_path_object(m_root.c_str(), &m_object) == 0;
    }

    dsd_app_tidy_answer
    run() {
        Step step = Step::Again;
        for (int counts = 0; step == Step::Again && counts < kMostCounts; ++counts) {
            step = once();
        }
        return step == Step::Through   ? DSD_APP_TIDY_DONE
               : step == Step::Stopped ? DSD_APP_TIDY_STOPPED
                                       : DSD_APP_TIDY_HELD_BACK;
    }

    std::size_t
    removed() const {
        return m_removed;
    }

  private:
    bool
    stop() const {
        return m_request.stop != nullptr && m_request.stop(m_request.user) != 0;
    }

    /* The root is the folder it was: the drive did not go away, and no other one came. */
    bool
    root_is_there() const {
        dsd_file_object_t now = {};
        return dsd_path_object(m_root.c_str(), &now) == 0 && dsd_file_object_same(&now, &m_object) == 1;
    }

    std::string
    path_of(const std::string& name) const {
        return m_root + "/" + name;
    }

    /* The folder of @p recording, without the '/' behind it, which would lead through a link. */
    std::string
    folder_of(const Count& count, const Recording& recording) const {
        const std::string& name = count.folders[recording.folder];
        return path_of(name.substr(0, name.size() - 1));
    }

    Step
    once() {
        const std::uint64_t began = dsd_realtime_mono_ns();
        Count count;
        Step step = count_all(&count);
        if (step != Step::Through) {
            return step;
        }
        std::vector<dsd_app_limit_recording> list = list_of(count);
        const std::int64_t usage = std::accumulate(list.begin(), list.end(), std::int64_t{0},
                                                   [](std::int64_t sum, const dsd_app_limit_recording& recording) {
                                                       return sum + std::min(recording.bytes, INT64_MAX - sum);
                                                   });
        if (dsd_app_recording_limit_exceeded(m_request.limit, usage) == 0) {
            return Step::Through;
        }
        if (!ask_systems() || !ask_sessions(&m_playing)) {
            return Step::HeldBack;
        }
        mark_kept(count, &list);
        m_counted_at = dsd_realtime_mono_ns();
        m_fresh_ns = std::max(kFreshNs, m_counted_at - began);
        const auto path_order = [](void* user, std::uint32_t a, std::uint32_t b) {
            return static_cast<const Count*>(user)->compare(a, b);
        };
        dsd_app_limit_walk walk = {};
        const std::size_t going =
            dsd_app_recording_limit_begin(&walk, m_request.limit, list.data(), list.size(),
                                          static_cast<std::int64_t>(dsd_realtime_time()), path_order, &count);
        step = remove_oldest(count, list, going, &walk);
        const bool over = dsd_app_recording_limit_exceeded(m_request.limit, walk.usage) != 0;
        return step == Step::Through && (over || dsd_app_recording_limit_retry(&walk) != 0) ? Step::HeldBack : step;
    }

    /* ---- Counting ---- */

    Step
    count_all(Count* count) const {
        Texts names;
        if (dsd_dir_list_folders(m_root.c_str(), take_name, &names) != 0) {
            return cannot_read(m_root);
        }
        count->folders = names.get();
        std::sort(count->folders.begin(), count->folders.end());
        for (std::size_t i = 0; i < count->folders.size(); ++i) {
            const Step step = stop() ? Step::Stopped : count_folder(static_cast<std::uint32_t>(i), count);
            if (step != Step::Through) {
                return step;
            }
        }
        const std::lock_guard<std::mutex> guard(g_said_mutex);
        g_said_unread.clear();
        /* One that went away while it was counted is not one with fewer recordings. */
        return root_is_there() ? Step::Through : Step::HeldBack;
    }

    Step
    cannot_read(const std::string& path) const {
        const int error = errno;
        if (root_is_there()) {
            say_once(&g_said_unread, "the storage limit removes nothing while this cannot be read", path, error);
        }
        return Step::HeldBack;
    }

    Step
    count_folder(std::uint32_t number, Count* count) const {
        std::string& name = count->folders[number];
        const std::string folder = path_of(name);
        name += '/';
        if (dsd_session::c_text(dsd_session::from_c_text(name)) != name) {
            return Step::Through; /* no UTF-8: the window never sees it */
        }
        const Reading marker = read_marker(folder);
        if (marker != Reading::Whole) {
            return marker == Reading::None ? Step::Through : cannot_read(folder + "/folder.json");
        }
        std::vector<Published> published;
        std::unordered_map<std::string, std::size_t> by_id;
        std::unordered_map<std::string, std::size_t> by_file;
        const std::string journal = folder + "/recordings.jsonl";
        const Reading read = read_journal(
            journal,
            [&](const std::string& line) {
                Published next;
                if (read_line(line, &next)) {
                    /* The last line counts, of one recording and of one file. */
                    if (!next.id.empty()) {
                        forget(by_id, next.id, &published);
                        by_id[next.id] = published.size();
                    }
                    forget(by_file, next.file, &published);
                    by_file[next.file] = published.size();
                    published.push_back(std::move(next));
                }
            },
            [this]() { return stop(); });
        if (read == Reading::Failed) {
            return cannot_read(journal);
        }
        const std::size_t first = count->recordings.size();
        if (read == Reading::Stopped || !count_published(number, folder, &published, count)) {
            return Step::Stopped;
        }
        /* After the journal was read: what a program that holds the folder now had put into it by then is under its
           hold. One that began and ended meanwhile needs none of it any more. */
        const Look look(folder);
        if (look.ours()) {
            count_unfinished(number, folder, by_file, count);
            return Step::Through;
        }
        for (std::size_t i = first; i < count->recordings.size(); ++i) {
            count->recordings[i].elsewhere = true;
        }
        return Step::Through;
    }

    static void
    forget(const std::unordered_map<std::string, std::size_t>& earlier, const std::string& key,
           std::vector<Published>* published) {
        const auto found = earlier.find(key);
        if (found != earlier.end()) {
            (*published)[found->second].file.clear();
        }
    }

    /* Counts those of @p published that are there. False when it was stopped. */
    bool
    count_published(std::uint32_t number, const std::string& folder, std::vector<Published>* published,
                    Count* count) const {
        unsigned looked = 0;
        for (Published& each : *published) {
            if (++looked % kFilesBetweenStops == 0 && stop()) {
                return false;
            }
            Recording recording;
            if (each.file.empty() || !is_in_folders(folder, each.file)
                || dsd_path_file_mark((folder + "/" + each.file).c_str(), &recording.mark) != 0) {
                continue; /* removed since, no file, or not to be looked at: none of the limit's */
            }
            const std::size_t leaf = each.file.rfind('/') + 1; /* 0 without one */
            const std::string token = unfinished_token(each.file.substr(leaf));
            recording.folder = number;
            recording.ours = !token.empty() && token == m_own_token;
            recording.start = each.start;
            recording.file = std::move(each.file);
            if (!each.id.empty()) {
                const auto added = count->ids.emplace(std::move(each.id), count->recordings.size());
                if (!added.second) {
                    count->recordings[added.first->second].file.clear();
                    added.first->second = count->recordings.size();
                }
            }
            count->recordings.push_back(std::move(recording));
        }
        return true;
    }

    /* Counts what a program that is gone left unfinished in @p folder, which nobody else has now. */
    void
    count_unfinished(std::uint32_t number, const std::string& folder,
                     const std::unordered_map<std::string, std::size_t>& published, Count* count) const {
        Texts names;
        (void)dsd_dir_list(folder.c_str(), take_name, &names); /* what cannot be listed is not counted */
        const std::string place = folder + "/";
        for (std::string& name : names.get()) {
            const std::string token = unfinished_token(name);
            Recording recording;
            if (token.empty() || token == m_own_token || published.count(name) != 0
                || dsd_path_file_mark((place + name).c_str(), &recording.mark) != 0) {
                continue;
            }
            recording.folder = number;
            recording.unfinished = true;
            recording.start = recording.mark.identity.mtime_s;
            recording.file = std::move(name);
            count->recordings.push_back(std::move(recording));
        }
    }

    /* Whether the way from the root to the file @p file of @p folder goes through folders alone, and no link. */
    static bool
    is_in_folders(const std::string& folder, const std::string& file) {
        const std::string path = folder + "/" + file;
        for (std::size_t end = folder.size(); end != std::string::npos; end = path.find('/', end + 1)) {
            dsd_path_type type = DSD_PATH_TYPE_OTHER;
            if (dsd_path_type_nofollow(path.substr(0, end).c_str(), &type) != 1 || type != DSD_PATH_TYPE_DIR) {
                return false;
            }
        }
        return true;
    }

    static std::vector<dsd_app_limit_recording>
    list_of(const Count& count) {
        std::vector<dsd_app_limit_recording> list;
        list.reserve(count.recordings.size());
        for (std::size_t i = 0; i < count.recordings.size(); ++i) {
            const Recording& recording = count.recordings[i];
            if (!recording.file.empty()) {
                dsd_app_limit_recording next = {};
                next.bytes = recording.mark.identity.size;
                next.start = recording.start;
                next.written = recording.mark.identity.mtime_s;
                next.id = static_cast<std::uint32_t>(i);
                next.stays = recording.ours ? 1U : 0U;
                next.elsewhere = recording.elsewhere ? 1U : 0U;
                list.push_back(next);
            }
        }
        return list;
    }

    /* ---- What stays ---- */

    /* Reads what the saved systems play. False when nobody can tell. */
    bool
    ask_systems() {
        m_named.clear();
        if (refresh(&m_library, dsd_realtime_mono_ns() + kWaitForLibraryNs) != Status::Ok
            || m_library.at(Store::Systems).stored.state != StoredRows::State::Whole) {
            return false;
        }
        for (const Row& row : m_library.at(Store::Systems).stored.rows) {
            const StoredSystem system = read_system(row.fields);
            /* One that was switched to a receiver keeps the path, and does not play it. */
            if (system.source == u"file" && !system.file_path.empty()) {
                m_named.push_back(dsd_session::c_text(system.file_path));
            }
        }
        return true;
    }

    /* What this program's sessions play. False when they cannot tell. */
    bool
    ask_sessions(std::vector<std::string>* out) const {
        Texts told;
        if (m_request.played != nullptr && m_request.played(m_request.user, take_text, &told) != 0) {
            return false;
        }
        *out = told.get();
        return true;
    }

    void
    mark_kept(const Count& count, std::vector<dsd_app_limit_recording>* list) const {
        std::vector<std::string> played = m_named;
        played.insert(played.end(), m_playing.begin(), m_playing.end());
        const Kept kept(m_root, played);
        for (dsd_app_limit_recording& each : *list) {
            const Recording& recording = count.recordings[each.id];
            const std::string name = count.name(recording);
            if (kept.has(name, recording.mark) || m_left.count(name) != 0) {
                each.stays = 1U;
            }
        }
    }

    /* Whether what was counted holds for one more removal. */
    bool
    is_current() const {
        std::vector<std::string> playing;
        return dsd_realtime_mono_ns() - m_counted_at <= m_fresh_ns && !files_changed(m_library, false)
               && ask_sessions(&playing) && playing == m_playing && root_is_there();
    }

    /* ---- Removing ---- */

    Step
    remove_oldest(const Count& count, const std::vector<dsd_app_limit_recording>& list, std::size_t going,
                  dsd_app_limit_walk* walk) {
        for (std::size_t i = 0; i < going && dsd_app_recording_limit_next(walk) != 0; ++i) {
            if (stop()) {
                return Step::Stopped;
            }
            if (!is_current()) {
                return Step::Again;
            }
            const dsd_app_limit_outcome outcome = remove_one(count, count.recordings[list[i].id]);
            if (outcome != DSD_APP_LIMIT_REMOVED && outcome != DSD_APP_LIMIT_HELD && outcome != DSD_APP_LIMIT_FAILED) {
                return Step::Again; /* not as it was counted: others may be so too */
            }
            m_removed += outcome == DSD_APP_LIMIT_REMOVED ? 1U : 0U;
            dsd_app_recording_limit_note(walk, &list[i], outcome, -1);
        }
        return Step::Through;
    }

    dsd_app_limit_outcome
    remove_one(const Count& count, const Recording& recording) {
        const std::string name = count.name(recording);
        const std::string path = path_of(name);
        /* A session that began since may have taken the folder, and be writing. */
        std::unique_ptr<const Look> look;
        if (recording.unfinished) {
            look.reset(new Look(folder_of(count, recording)));
            if (!look->ours()) {
                return DSD_APP_LIMIT_UNREADABLE;
            }
        }
        if (dsd_rdio_upload_holds(path.c_str()) != 0) {
            return DSD_APP_LIMIT_HELD;
        }
        if (!is_in_folders(folder_of(count, recording), recording.file)) {
            return DSD_APP_LIMIT_NOT_RECORDING;
        }
        dsd_file_identity_t now = {};
        if (dsd_path_file_identity(path.c_str(), &now) != 0) {
            return errno == ENOENT ? DSD_APP_LIMIT_GONE : DSD_APP_LIMIT_UNREADABLE;
        }
        if (dsd_file_identity_equal(&now, &recording.mark.identity) == 0) {
            m_left.insert(name); /* somebody works on it: nothing for this pass */
            return DSD_APP_LIMIT_CHANGED;
        }
        if (dsd_remove_file(path.c_str()) == 0) {
            return DSD_APP_LIMIT_REMOVED;
        }
        const int error = errno;
        if (error == ENOENT) {
            return DSD_APP_LIMIT_GONE;
        }
        say_once(&g_said_refused, "a recording over the storage limit cannot be removed", path, error);
        return DSD_APP_LIMIT_FAILED;
    }

    const dsd_app_tidy_request& m_request;
    const std::string m_root;
    const std::string m_own_token;
    dsd_file_object_t m_object = {};
    /* As they were read for the last count, and what they and the sessions play. */
    Loaded m_library;
    std::vector<std::string> m_named;
    std::vector<std::string> m_playing;
    /* Files that were not as they were counted. */
    std::set<std::string> m_left;
    std::uint64_t m_counted_at = 0;
    std::uint64_t m_fresh_ns = 0;
    std::size_t m_removed = 0;
};

/* The right to apply the limit, for one pass. */
struct GiveBackLock {
    void
    operator()(dsd_file_lock* lock) const {
        dsd_file_lock_release(lock);
    }
};

dsd_app_tidy_answer
tidy(const dsd_app_tidy_request& request, std::size_t* removed) {
    Pass pass(request, without_end(request.root));
    if (!pass.begin()) {
        /* Nothing was recorded there yet. */
        return errno == ENOENT || errno == ENOTDIR ? DSD_APP_TIDY_DONE : DSD_APP_TIDY_HELD_BACK;
    }
    dsd_file_lock* taken = nullptr;
    const dsd_file_lock_status status = dsd_app_recording_tidy_lock(request.root, &taken);
    const std::unique_ptr<dsd_file_lock, GiveBackLock> lock(taken);
    switch (status) {
        case DSD_FILE_LOCK_OK: break;
        case DSD_FILE_LOCK_BUSY: return DSD_APP_TIDY_SKIPPED;
        case DSD_FILE_LOCK_UNSUPPORTED: return DSD_APP_TIDY_NO_LOCKS;
        case DSD_FILE_LOCK_FAILED:
        default: return DSD_APP_TIDY_HELD_BACK;
    }
    dsd_app_tidy_answer answer = DSD_APP_TIDY_HELD_BACK;
    try {
        answer = pass.run();
    } catch (const std::exception& error) {
        LOG_ERROR("Call recordings: the storage limit cannot be applied now: %s\n", error.what());
    }
    *removed = pass.removed();
    return answer;
}

} // namespace

} // namespace dsd_library

dsd_file_lock_status
dsd_app_recording_tidy_lock(const char* root, dsd_file_lock** lock) {
    if (lock != nullptr) {
        *lock = nullptr;
    }
    if (lock == nullptr || root == nullptr || root[0] == '\0') {
        errno = EINVAL;
        return DSD_FILE_LOCK_FAILED;
    }
    try {
        const std::string path = dsd_library::without_end(root) + "/tidy.lock";
        return dsd_file_lock_take(path.c_str(), 0, 0, lock);
    } catch (const std::bad_alloc&) {
        errno = ENOMEM;
    }
    return DSD_FILE_LOCK_FAILED;
}

dsd_app_tidy_answer
dsd_app_recording_tidy(const dsd_app_tidy_request* request, std::size_t* removed) {
    std::size_t count = 0;
    dsd_app_tidy_answer answer = DSD_APP_TIDY_HELD_BACK;
    if (request == nullptr || request->root == nullptr || request->root[0] == '\0') {
        errno = EINVAL;
    } else if (request->limit <= 0) {
        answer = DSD_APP_TIDY_DONE;
    } else {
        try {
            answer = dsd_library::tidy(*request, &count);
        } catch (const std::bad_alloc&) {
            errno = ENOMEM;
        }
    }
    if (removed != nullptr) {
        *removed = count;
    }
    return answer;
}
