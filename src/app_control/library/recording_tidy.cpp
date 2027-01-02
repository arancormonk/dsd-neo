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
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_limit.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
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

#include "../session/text_rules.h"
#include "library_files.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr std::size_t kMostMarkerBytes = std::size_t{64} * 1024;
/* A longer line is none that can be read (parse_object()), and is not kept. */
constexpr std::size_t kMostLineBytes = std::size_t{16} * 1024 * 1024;
/* A count that is older is made again before the next removal: somebody can have removed recordings by hand. */
constexpr std::uint64_t kFreshNs = 2000000000;
/* How long a folder is held for several removals in it: a start that meets it takes the owner's next one. */
constexpr std::uint64_t kHoldNs = 50000000;
constexpr int kMostCounts = 32;
constexpr unsigned kFilesBetweenStops = 64;

/* ---- What is said once ---- */

struct AllSaid {
    std::mutex mutex;
    std::string lock;
    std::string unread;
    std::string played;
    std::string refused;
};

/* Never destroyed: a pass that nobody waits for any more can still run while the program ends. */
union KeptSaid {
    AllSaid all;

    KeptSaid() noexcept : all() {}

    ~KeptSaid() {}

    KeptSaid(const KeptSaid&) = delete;
    KeptSaid& operator=(const KeptSaid&) = delete;
};

KeptSaid g_kept;

void
forget_said(std::string* said) {
    const std::lock_guard<std::mutex> guard(g_kept.all.mutex);
    said->clear();
}

/* Says @p text, about the file @p path, unless it was the last thing said through @p said. */
void
say_once(std::string* said, const char* text, const std::string& path, int error) {
    const std::string now = path + ": " + std::strerror(error);
    const std::lock_guard<std::mutex> guard(g_kept.all.mutex);
    if (*said != now) {
        *said = now;
        LOG_ERROR("Call recordings: %s: %s\n", text, now.c_str());
    }
}

/* ---- What lies in a folder ---- */

enum class Reading {
    /* What was looked for is there. */
    Whole,
    /* Nothing is there, or it is certain that it is something else. */
    None,
    /* It is there, or may be, and cannot be read now: errno. */
    Failed,
    Stopped
};

/* Whether a file is at @p path, which ends in @p file, its place in a recording folder. No link is followed: neither at
   its name nor on the way from that folder, which has to go through folders alone. */
Reading
look_at_file(const std::string& path, const std::string& file, dsd_file_mark_t* mark) {
    for (std::size_t end = path.size() - file.size() - 1; end != std::string::npos; end = path.find('/', end + 1)) {
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        const int there = dsd_path_type_nofollow(path.substr(0, end).c_str(), &type);
        if (there != 1 || type != DSD_PATH_TYPE_DIR) {
            return there < 0 ? Reading::Failed : Reading::None;
        }
    }
    if (dsd_path_file_mark(path.c_str(), mark) == 0) {
        return Reading::Whole;
    }
    const int error = errno;
    bool none = error == ENOENT || error == ENOTDIR || error == ELOOP || error == EISDIR;
    if (error == ENODEV) { /* something else than a file, or a drive that does not answer */
        dsd_path_type type = DSD_PATH_TYPE_FILE;
        const int there = dsd_path_type_nofollow(path.c_str(), &type);
        none = there == 0 || (there == 1 && type != DSD_PATH_TYPE_FILE);
        errno = error;
    }
    return none ? Reading::None : Reading::Failed;
}

/* Whether the window can see a file or folder with this name. */
bool
is_utf8(const std::string& name) {
    return dsd_utf8_whole_prefix_len(name.data(), name.size(), name.size()) == name.size();
}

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
        dsd_file_mark_t mark = {};
        const Reading there = look_at_file(path, "folder.json", &mark);
        errno = error;
        return there == Reading::None ? there : Reading::Failed; /* one that is there and cannot be opened, too */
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

/* Whose unfinished recording the file @p name is, by the 16 digits in "TEMP_<date>_<time>_<digits>_<number>", with
   ".wav" or not; empty when it is none. */
std::string
unfinished_token(std::string name) {
    static constexpr char kShape[] = "TEMP_dddddddd_dddddd_xxxxxxxxxxxxxxxx_"; /* as g_kept, never destroyed */
    constexpr std::size_t kShapeSize = sizeof kShape - 1;
    constexpr std::size_t kToken = 21;
    const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wav") == 0) {
        name.resize(name.size() - 4);
    }
    const bool fits =
        name.size() > kShapeSize && std::equal(kShape, kShape + kShapeSize, name.begin(), [&](char shape, char c) {
            return shape == 'd' ? is_digit(c) : shape == 'x' ? is_digit(c) || (c >= 'A' && c <= 'F') : c == shape;
        });
    const auto number = name.begin() + static_cast<std::ptrdiff_t>(std::min(kShapeSize, name.size()));
    return fits && std::all_of(number, name.end(), is_digit) ? name.substr(kToken, 16) : std::string();
}

/* Whether a journal can name a recording @p file: one that leads to nowhere but into its folder. An unfinished one is
   known by its own name, whatever a journal says. */
bool
is_recording(const std::string& file) {
    const std::size_t leaf = file.rfind('/') + 1; /* 0 without one */
    if (!unfinished_token(file.substr(leaf)).empty()
        || file.find_first_of(std::string("\\:\0", 3)) != std::string::npos) {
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
    /* No file that the programs keep in a folder ends so. */
    const Text name = dsd_session::lower_ascii(file.text);
    return name.size() > 4 && name.compare(name.size() - 4, 4, u".wav") == 0 && is_recording(out->file);
}

/* Gives each whole line of the journal at @p path to @p take, asking @p stop now and then. A line without an end is
   still being written, or was torn. It is read as far as it went when it was opened: what comes later is for the next
   pass, and an end before that is a failure. */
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
    dsd_file_identity_t opened = {};
    if (dsd_file_stream_identity(file.get(), &opened) != 0) {
        return Reading::Failed;
    }
    std::string line;
    bool too_long = false;
    const auto keep = [&line, &too_long](const char* from, const char* to) {
        too_long = too_long || line.size() + static_cast<std::size_t>(to - from) > kMostLineBytes;
        if (!too_long) {
            line.append(from, to);
        }
    };
    std::array<char, 16384> part = {};
    std::size_t size = 0;
    for (std::uint64_t rest = static_cast<std::uint64_t>(opened.size); rest > 0; rest -= size) {
        size = std::fread(part.data(), 1, static_cast<std::size_t>(std::min<std::uint64_t>(part.size(), rest)),
                          file.get());
        if (size == 0) {
            errno = std::ferror(file.get()) != 0 ? errno : EIO;
            return Reading::Failed;
        }
        if (stop()) {
            return Reading::Stopped;
        }
        const char* at = part.data();
        const char* const end = at + size;
        for (const char* stop_at = std::find(at, end, '\n'); stop_at != end; stop_at = std::find(at, end, '\n')) {
            keep(at, stop_at);
            if (!too_long) {
                take(line);
            }
            line.clear();
            too_long = false;
            at = stop_at + 1;
        }
        keep(at, end);
    }
    return Reading::Whole;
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
        if (text != nullptr && *text != '\0') {
            texts->all.emplace_back(text);
        }
    } catch (const std::bad_alloc&) {
        texts->memory = false;
    }
}

/* A folder held while it is looked at, or a recording in it removed, beside a session of this program that has it. */
class Look {
  public:
    explicit Look(const std::string& folder)
        : m_answer(dsd_app_recording_folder_share(folder.c_str(), &m_hold)), m_error(errno) {}

    ~Look() { dsd_app_recording_hold_release(&m_hold); }

    Look(const Look&) = delete;
    Look& operator=(const Look&) = delete;

    bool
    held() const {
        return m_hold != nullptr;
    }

    /* 0 when it is held, when somebody else has it, or when there are no locks in it; else why nobody can tell. */
    int
    doubt() const {
        return m_answer > DSD_APP_RECORDING_BUSY ? m_error : 0;
    }

  private:
    dsd_app_recording_hold* m_hold = nullptr;
    dsd_app_recording_answer m_answer;
    int m_error;
};

/* ---- What was counted ---- */

struct Recording {
    /* Below the folder. Empty: it turned out to be none. */
    std::string file;
    dsd_file_mark_t mark = {};
    std::int64_t start = 0;
    /* Its folder's place in Count::folders. */
    std::uint32_t folder = 0;
    /* For now: another program may have its folder. */
    bool stays = false;
};

struct Count {
    /* Each with a '/' behind it: they compare then as the whole paths do. */
    std::vector<std::string> folders;
    /* Which folder each was before anything in it was read. */
    std::vector<dsd_file_object_t> objects;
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

/* Whether the file of @p mark is one of @p objects: 1, 0, or -1 when it does not compare with one. */
int
is_among(const std::vector<dsd_file_object_t>& objects, const dsd_file_mark_t& mark) {
    int among = 0;
    for (const dsd_file_object_t& object : objects) {
        const int same = dsd_file_object_same(&object, &mark.object);
        if (same == 1) {
            return 1;
        }
        among = same < 0 ? -1 : among;
    }
    return among;
}

/* The file name at the end of @p path so that names which one disk or another takes for the same are: without the case
   of a letter, and with one sign for letters outside of ASCII, whose case and form nobody can tell here. */
std::string
loose_name(const std::string& path) {
#ifdef _WIN32
    const std::size_t end = path.find_last_of("/\\");
#else
    const std::size_t end = path.rfind('/');
#endif
    std::string out;
    for (const char c : path.substr(end == std::string::npos ? 0 : end + 1)) {
        if (static_cast<unsigned char>(c) < 0x80U) {
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        } else if (out.empty() || out.back() != '\x7F') {
            out += '\x7F';
        }
    }
    return out;
}

/* ---- The pass ---- */

struct GiveBackLock {
    void
    operator()(dsd_file_lock* lock) const {
        dsd_file_lock_release(lock);
    }
};

using HeldLock = std::unique_ptr<dsd_file_lock, GiveBackLock>;

/* How a step ended. */
enum class Step {
    Through,
    /* What was counted is not so any more. */
    Again,
    HeldBack,
    Stopped
};

/* Whose the recordings are, which is noted for the other programs too. */
Pairing
pairing_of(const dsd_app_tidy_request& request) {
    return pair_folder(request.data_dir != nullptr ? request.data_dir : "", dsd_managed_config_dir(), WasLoaded::No,
                       std::uint64_t{Library::kWaitMs} * 1000000);
}

class Pass {
  public:
    Pass(const dsd_app_tidy_request& request, std::string root)
        : m_request(request), m_root(std::move(root)), m_own_token(own_token()), m_data(pairing_of(request)),
          m_limit(std::max(request.limit, INT64_C(0))) {}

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

    /* Asked for each file that is looked at. */
    bool
    stop_among_files() const {
        return ++m_looked % kFilesBetweenStops == 0 && stop();
    }

    /* Whether @p path is still the folder @p object. */
    static bool
    is_folder(const std::string& path, const dsd_file_object_t& object) {
        dsd_file_object_t now = {};
        return dsd_path_object(path.c_str(), &now) == 0 && dsd_file_object_same(&now, &object) == 1;
    }

    /* The root is the folder it was: the drive did not go away, and no other one came. */
    bool
    root_is_there() const {
        return is_folder(m_root, m_object);
    }

    std::string
    path_of(const std::string& name) const {
        return m_root + "/" + name;
    }

    Step
    once() {
        const std::uint64_t began = dsd_realtime_mono_ns();
        if (m_request.limit < 0) {
            if (!ask_library()) {
                return Step::HeldBack;
            }
            if (m_limit == 0) {
                return Step::Through;
            }
        }
        Count count;
        Step step = count_all(&count);
        if (step != Step::Through) {
            return step;
        }
        std::vector<dsd_app_limit_recording> list = list_of(count);
        const std::int64_t usage = std::accumulate(
            list.begin(), list.end(), std::int64_t{0},
            [](std::int64_t sum, const dsd_app_limit_recording& each) { return sum_of(sum, each.bytes); });
        if (dsd_app_recording_limit_exceeded(m_limit, usage) == 0) {
            return Step::Through;
        }
        step = mark_kept(count, &list);
        if (step != Step::Through) {
            return step;
        }
        m_counted_at = dsd_realtime_mono_ns();
        m_fresh_ns = std::max(kFreshNs, m_counted_at - began);
        const auto path_order = [](void* user, std::uint32_t a, std::uint32_t b) {
            return static_cast<const Count*>(user)->compare(a, b);
        };
        dsd_app_limit_walk walk = {};
        const std::size_t going =
            dsd_app_recording_limit_begin(&walk, m_limit, list.data(), list.size(), 0, path_order, &count);
        step = remove_oldest(count, list, going, &walk);
        const bool over = dsd_app_recording_limit_exceeded(m_limit, sum_of(walk.others, walk.kept)) != 0;
        const bool later = (over && m_passes) || dsd_app_recording_limit_retry(&walk) != 0;
        return step == Step::Through && later ? Step::HeldBack : step;
    }

    static std::int64_t
    sum_of(std::int64_t a, std::int64_t b) {
        return a + std::min(b, INT64_MAX - a);
    }

    /* ---- Counting ---- */

    struct Listing {
        const Pass* pass = nullptr;
        Texts names;
        bool stopped = false;
    };

    static int
    take_name(const char* name, void* user) {
        auto* const listing = static_cast<Listing*>(user);
        take_text(&listing->names, name);
        listing->stopped = listing->pass->stop_among_files();
        return listing->stopped || !listing->names.memory ? 1 : 0;
    }

    /* Every name in @p folder. */
    Step
    names_in(const std::string& folder, std::vector<std::string>* names) const {
        Listing listing;
        listing.pass = this;
        if (dsd_dir_list_all(folder.c_str(), take_name, &listing) != 0) {
            return cannot_read(folder);
        }
        *names = listing.names.get();
        return listing.stopped ? Step::Stopped : Step::Through;
    }

    Step
    count_all(Count* count) const {
        std::vector<std::string> names;
        Step step = names_in(m_root, &names);
        std::sort(names.begin(), names.end());
        for (std::size_t i = 0; i < names.size() && step == Step::Through; ++i) {
            dsd_path_type type = DSD_PATH_TYPE_OTHER;
            const std::string path = path_of(names[i]);
            const int there = is_utf8(names[i]) ? dsd_path_type_nofollow(path.c_str(), &type) : 0;
            if (there < 0) {
                return cannot_read(path);
            }
            if (there == 1 && type == DSD_PATH_TYPE_DIR) {
                dsd_file_object_t object = {};
                if (dsd_path_object(path.c_str(), &object) != 0) {
                    return cannot_read(path);
                }
                count->folders.push_back(names[i] + "/");
                count->objects.push_back(object);
                step = stop() ? Step::Stopped : count_folder(path, count);
            }
        }
        if (step != Step::Through) {
            return step;
        }
        forget_said(&g_kept.all.unread);
        /* One that went away while it was counted is not one with fewer recordings. */
        return root_is_there() ? Step::Through : Step::HeldBack;
    }

    Step
    cannot_read(const std::string& path) const {
        const int error = errno;
        if (root_is_there()) {
            say_once(&g_kept.all.unread, "the storage limit removes nothing while this cannot be read", path, error);
        }
        return Step::HeldBack;
    }

    /* Counts what is in the folder at @p folder, the last one of @p count. */
    Step
    count_folder(const std::string& folder, Count* count) const {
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
        const Step step = read == Reading::Stopped ? Step::Stopped : count_published(folder, &published, count);
        if (step != Step::Through) {
            return step;
        }
        const Look look(folder);
        if (!is_folder(folder, count->objects.back())) {
            return Step::Again; /* the journal can be another folder's than the files */
        }
        if (look.held()) {
            return count_unfinished(folder, count);
        }
        if (look.doubt() != 0) {
            errno = look.doubt();
            return cannot_read(folder);
        }
        /* Whoever has it tidies it, or anybody once it is free. */
        for (std::size_t i = first; i < count->recordings.size(); ++i) {
            count->recordings[i].stays = true;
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

    /* Counts those of @p published that are there. */
    Step
    count_published(const std::string& folder, std::vector<Published>* published, Count* count) const {
        for (Published& each : *published) {
            if (stop_among_files()) {
                return Step::Stopped;
            }
            if (each.file.empty()) {
                continue;
            }
            Recording recording;
            const std::string path = folder + "/" + each.file;
            const Reading there = look_at_file(path, each.file, &recording.mark);
            if (there == Reading::Failed) {
                return cannot_read(path);
            }
            if (there == Reading::None) {
                continue;
            }
            recording.start = each.start;
            recording.file = std::move(each.file);
            if (!each.id.empty()) {
                const auto added = count->ids.emplace(std::move(each.id), count->recordings.size());
                if (!added.second) {
                    count->recordings[added.first->second].file.clear();
                    added.first->second = count->recordings.size();
                }
            }
            add(std::move(recording), count);
        }
        return Step::Through;
    }

    /* Counts what a program that is gone left unfinished in @p folder, which nobody else has now. */
    Step
    count_unfinished(const std::string& folder, Count* count) const {
        std::vector<std::string> names;
        const Step step = names_in(folder, &names);
        if (step != Step::Through) {
            return step;
        }
        const std::string place = folder + "/";
        for (std::string& name : names) {
            if (stop_among_files()) {
                return Step::Stopped;
            }
            const std::string token = unfinished_token(name);
            if (token.empty() || token == m_own_token) {
                continue;
            }
            Recording recording;
            const Reading there = look_at_file(place + name, name, &recording.mark);
            if (there == Reading::Failed) {
                return cannot_read(place + name);
            }
            if (there == Reading::Whole) {
                recording.start = recording.mark.identity.mtime_s;
                recording.file = std::move(name);
                add(std::move(recording), count);
            }
        }
        return Step::Through;
    }

    static void
    add(Recording recording, Count* count) {
        recording.folder = static_cast<std::uint32_t>(count->folders.size() - 1);
        count->recordings.push_back(std::move(recording));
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
                next.id = static_cast<std::uint32_t>(i);
                list.push_back(next);
            }
        }
        return list;
    }

    /* ---- What stays ---- */

    /* Reads what the saved systems play, and the limit. False when nobody can tell. */
    bool
    ask_library() {
        const bool told = m_library.recording_protection(m_data, &m_protection);
        m_seen = m_library.revision();
        m_limit = m_request.limit < 0 ? m_protection.limit : m_request.limit;
        return told;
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

    /* Which files @p played lead to, as they are written and as a function that opens a file for the user takes them.
       One that is not there is none; one that cannot be looked at could be any. */
    Step
    look_at_played(const std::vector<std::string>& played, std::vector<dsd_file_object_t>* out) const {
        for (const std::string& path : played) {
            if (stop()) {
                return Step::Stopped;
            }
            std::array<char, 4096> opened = {};
            bool told = dsd_path_expand_user(path.c_str(), opened.data(), opened.size()) == 0;
            for (const char* const form : {path.c_str(), static_cast<const char*>(opened.data())}) {
                dsd_file_object_t object = {};
                if (told && dsd_path_object(form, &object) == 0) {
                    out->push_back(object);
                } else if (told) {
                    told = errno == ENOENT || errno == ENOTDIR;
                }
            }
            if (!told) {
                say_once(&g_kept.all.played,
                         "the storage limit removes nothing: a file that is played cannot be looked at", path, errno);
                return Step::HeldBack;
            }
        }
        return Step::Through;
    }

    /* Notes the files that saved systems name from a folder that only the program which plays them knows. */
    void
    note_loose() {
        m_loose.clear();
        for (const std::string& path : m_protection.played) {
            std::array<char, 4096> opened = {};
            if (dsd_path_expand_user(path.c_str(), opened.data(), opened.size()) == 0
                && dsd_path_is_absolute(opened.data()) == 0) {
                m_loose.insert(loose_name(opened.data()));
            }
        }
    }

    void
    mark_one(const Recording& recording, const std::string& name, const std::vector<dsd_file_object_t>& systems,
             const std::vector<dsd_file_object_t>& sessions, dsd_app_limit_recording* out) {
        const int by_system = m_loose.count(loose_name(recording.file)) != 0 ? 1 : is_among(systems, recording.mark);
        const bool for_now =
            recording.stays || by_system < 0 || is_among(sessions, recording.mark) != 0 || m_left.count(name) != 0;
        const bool stays = by_system != 0 || for_now;
        const bool held = !stays && dsd_rdio_upload_holds(path_of(name).c_str()) != 0;
        out->stays = stays ? 1U : 0U;
        out->held = held ? 1U : 0U;
        m_passes = m_passes || (for_now && by_system != 1) || held;
    }

    /* Marks in @p list what stays: for good, or, as is noted then, for now. */
    Step
    mark_kept(const Count& count, std::vector<dsd_app_limit_recording>* list) {
        if (!ask_library() || !ask_sessions(&m_playing)) {
            return Step::HeldBack;
        }
        std::vector<dsd_file_object_t> systems;
        std::vector<dsd_file_object_t> sessions;
        note_loose();
        Step step = look_at_played(m_protection.played, &systems);
        step = step == Step::Through ? look_at_played(m_playing, &sessions) : step;
        if (step != Step::Through) {
            return step;
        }
        forget_said(&g_kept.all.played);
        m_passes = false;
        for (dsd_app_limit_recording& each : *list) {
            if (stop_among_files()) {
                return Step::Stopped;
            }
            mark_one(count.recordings[each.id], count.name(count.recordings[each.id]), systems, sessions, &each);
        }
        return Step::Through;
    }

    /* Whether what was counted holds for one more removal, as far as all of it goes. */
    bool
    is_current() const {
        return dsd_realtime_mono_ns() - m_counted_at <= m_fresh_ns && !m_library.changed(false) && root_is_there();
    }

    /* ---- Removing ---- */

    /* The folder of the last removal. */
    struct Holding {
        std::unique_ptr<const Look> look;
        std::uint64_t since = 0;
        std::uint32_t folder = 0;
    };

    /* Holds the folder of @p recording for its removal. False: it cannot be had now, or is another one. */
    bool
    hold(const Count& count, const Recording& recording, Holding* holding) const {
        const std::uint64_t now = dsd_realtime_mono_ns();
        const std::string folder = path_of(count.folders[recording.folder]);
        if (!holding->look || holding->folder != recording.folder || now - holding->since > kHoldNs) {
            holding->look.reset();
            holding->look.reset(new Look(folder));
            holding->folder = recording.folder;
            holding->since = now;
        }
        return holding->look->held() && is_folder(folder, count.objects[recording.folder]);
    }

    Step
    remove_oldest(const Count& count, const std::vector<dsd_app_limit_recording>& list, std::size_t going,
                  dsd_app_limit_walk* walk) {
        Holding holding;
        for (std::size_t i = 0; i < going && dsd_app_recording_limit_next(walk) != 0; ++i) {
            if (stop()) {
                return Step::Stopped;
            }
            const Recording& recording = count.recordings[list[i].id];
            if (!is_current() || !hold(count, recording, &holding)) {
                return Step::Again;
            }
            const dsd_app_limit_outcome outcome = remove_one(recording, count.name(recording));
            if (outcome == kCountAgain) {
                return m_stop_seen ? Step::Stopped : m_data.is == Pairing::Is::Ours ? Step::Again : Step::HeldBack;
            }
            m_removed += outcome == DSD_APP_LIMIT_REMOVED ? 1U : 0U;
            m_passes = m_passes || outcome != DSD_APP_LIMIT_REMOVED;
            dsd_app_recording_limit_note(walk, &list[i], outcome, -1);
        }
        return Step::Through;
    }

    /* It is not as it was counted, and others may be so too. */
    static constexpr dsd_app_limit_outcome kCountAgain = DSD_APP_LIMIT_CHANGED;

    dsd_app_limit_outcome
    remove_one(const Recording& recording, const std::string& name) {
        const std::string path = path_of(name);
        if (dsd_rdio_upload_holds(path.c_str()) != 0) {
            return DSD_APP_LIMIT_HELD;
        }
        /* Last, so that what a start opens after this is what it finds gone. */
        std::vector<std::string> playing;
        if (!ask_sessions(&playing) || playing != m_playing) {
            return kCountAgain;
        }
        dsd_file_mark_t now = {};
        if (look_at_file(path, recording.file, &now) != Reading::Whole) {
            return kCountAgain;
        }
        if (dsd_file_mark_same(&now, &recording.mark) == 0) {
            m_left.insert(name); /* somebody works on it: nothing for this pass */
            return kCountAgain;
        }
        OwnersLock no_save; /* until it is removed, and no longer */
        if (!m_library.owners_hold(m_data, OwnerUse::SystemsAndSettings, m_seen, &no_save)) {
            m_data = pairing_of(m_request);
            return kCountAgain;
        }
        m_stop_seen = stop(); /* all of that can have taken long */
        if (m_stop_seen) {
            return kCountAgain;
        }
        const int error = dsd_remove_file(path.c_str()) == 0 ? 0 : errno;
        no_save.release();
        if (error == 0) {
            return DSD_APP_LIMIT_REMOVED;
        }
        if (error == ENOENT) {
            return kCountAgain;
        }
        say_once(&g_kept.all.refused, "a recording over the storage limit cannot be removed", path, error);
        return DSD_APP_LIMIT_FAILED;
    }

    const dsd_app_tidy_request& m_request;
    const std::string m_root;
    const std::string m_own_token;
    dsd_file_object_t m_object = {};
    /* As it was read for the last count, and what the sessions played then. */
    Library m_library;
    std::uint64_t m_seen = 0;
    RecordingProtection m_protection;
    Pairing m_data;
    std::int64_t m_limit = 0;
    std::vector<std::string> m_playing;
    /* The names of played files that only another program can find (loose_name()). */
    std::set<std::string> m_loose;
    /* Files that were not as they were counted. */
    std::set<std::string> m_left;
    std::uint64_t m_counted_at = 0;
    std::uint64_t m_fresh_ns = 0;
    std::size_t m_removed = 0;
    mutable unsigned m_looked = 0;
    /* Something stays for a reason that can pass. */
    bool m_passes = false;
    /* The caller said so right before a removal. */
    bool m_stop_seen = false;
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
    const HeldLock lock(taken);
    switch (status) {
        case DSD_FILE_LOCK_OK: break;
        case DSD_FILE_LOCK_BUSY: return DSD_APP_TIDY_SKIPPED;
        case DSD_FILE_LOCK_UNSUPPORTED: return DSD_APP_TIDY_NO_LOCKS;
        case DSD_FILE_LOCK_FAILED:
        default:
            say_once(&g_kept.all.lock, "the storage limit cannot be applied without this file",
                     without_end(request.root) + "/tidy.lock", errno);
            return DSD_APP_TIDY_HELD_BACK;
    }
    forget_said(&g_kept.all.lock);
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
    } else {
        try {
            if (request->limit == 0) {
                /* Nothing goes here, but what this library names has to stay for the others too. */
                (void)dsd_library::pairing_of(*request);
                answer = DSD_APP_TIDY_DONE;
            } else {
                answer = dsd_library::tidy(*request, &count);
            }
        } catch (const std::bad_alloc&) {
            errno = ENOMEM;
        }
    }
    if (removed != nullptr) {
        *removed = count;
    }
    return answer;
}
