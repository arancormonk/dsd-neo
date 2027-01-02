// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/app_control/signal_search_rows.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search.h>
#include <dsd-neo/runtime/signal_search_avoids.h>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdint.h>
#include <stdlib.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include "signal_search_history.h"
#include "signal_search_store_test_hooks.h"
#ifdef DSD_NEO_TEST_HOOKS
#include <atomic>
#endif

namespace {
using Hit = dsd_signal_search_hit;
using Bytes = std::vector<unsigned char>;
using FileLoad = dsd_app_search_file_load;
using dsd_search_history::Age;
using dsd_search_history::Key;
using dsd_search_history::KeyHash;
using dsd_search_history::Limits;
using dsd_search_history::Row;
using dsd_search_history::Rows;
using dsd_search_history::stricter;
constexpr int history_file = DSD_APP_SEARCH_STORE_HISTORY;
constexpr int avoids_file = DSD_APP_SEARCH_STORE_AVOIDS;
constexpr int v1_file = DSD_APP_SEARCH_STORE_V1;
constexpr int file_count = 3;
/* A file the store could not read is kept as "<name>.unreadable-1" .. "-99", the first name that is free. */
constexpr int kept_limit = 99;
/* The journal is rewritten once it holds this many records more than the rows it would keep, or twice the rows when
   those are more: appends stay the rule at every size. */
constexpr size_t spare_records = 3000;
constexpr int most_days = 36500;

#ifdef DSD_NEO_TEST_HOOKS
struct TestHooks {
    int fail_open[file_count] = {0, 0, 0};
    long fail_read[file_count] = {-1, -1, -1};
    int fail_probe = 0;
    void (*after_aside)(const char*, const char*) = nullptr;
    std::atomic<long> tear_append{0};
    std::atomic<uint64_t> now_ms{0};
    std::atomic<void (*)(int)> at{nullptr};
    std::atomic<size_t> rows_read{0};
    std::atomic<size_t> pending_most{0};
    std::atomic<size_t> served_rows{0}, served_pending{0};
    std::atomic<size_t> start_rows{0};
    std::atomic<int> start_days{-1};
    std::atomic<bool> no_sync{false};
    std::atomic<int> flushes_unserved{0};
};

TestHooks test_hooks;
#endif

/* A point a test can stop a thread at, or see it reach; nothing otherwise. */
void
reached(int point) {
#ifdef DSD_NEO_TEST_HOOKS
    void (*const at)(int) = test_hooks.at.load();
    if (at) {
        at(point);
    }
#else
    (void)point;
#endif
}

/* What ages are judged against: real time, as a detection's start is on a live receiver. */
uint64_t
now_ms() {
#ifdef DSD_NEO_TEST_HOOKS
    if (const uint64_t set = test_hooks.now_ms.load()) {
        return set;
    }
#endif
    const double now = dsd_realtime_now_s() * 1000.0;
    return now > 0.0 ? (uint64_t)now : 0;
}

/* Record magics, little endian. Version 2 appends the checked site, call slot and encryption to version 1's body.
   Each version has its own file: version 2 records live in the version 2 journal, and the version 1 journal an
   earlier release keeps writing is only ever read (migrated from while no version 2 journal exists). */
constexpr uint32_t magic_v1 = 0x31535344; // DSS1
constexpr uint32_t magic = 0x32535344;    // DSS2

void
put(Bytes& out, uint64_t value, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        out.push_back((unsigned char)(value >> (8 * i)));
    }
}

uint64_t
take(const Bytes& data, size_t& at, unsigned n) {
    uint64_t value = 0;
    for (unsigned i = 0; i < n; ++i) {
        value |= (uint64_t)data[at++] << (8 * i);
    }
    return value;
}

uint32_t
checksum(const Bytes& b) {
    return std::accumulate(b.begin(), b.end(), uint32_t{2166136261U},
                           [](uint32_t sum, unsigned char c) { return (sum ^ c) * 16777619U; });
}

/* The text up to its NUL, then zeros: bytes left behind a shorter text are neither persisted nor compared. The last
   byte is always NUL. */
template <size_t N>
void
put_text(Bytes& b, const char (&text)[N]) {
    size_t i = 0;
    for (; i + 1 < N && text[i]; ++i) {
        b.push_back((unsigned char)text[i]);
    }
    b.insert(b.end(), N - i, 0);
}

template <size_t N>
void
take_text(const Bytes& b, size_t& at, char (&text)[N]) {
    DSD_MEMCPY(text, b.data() + at, N);
    text[N - 1] = '\0';
    at += N;
}

Bytes
encode(const Hit& h) {
    Bytes b;
    b.reserve(2048); // one record (1,652 bytes) without regrowing: this runs on every publication
    put(b, h.session_id, 8);
    put(b, h.hit_id, 8);
    put(b, h.started_ms, 8);
    put(b, h.ended_ms, 8);
    put(b, h.frequency_hz, 4);
    put(b, h.bandwidth_hz, 4);
    put(b, h.step_num, 4);
    put(b, h.step_den, 4);
    put(b, h.range_index, 4);
    put(b, (uint32_t)(int32_t)(h.power_dbfs * 1000), 4);
    put(b, (uint32_t)(int32_t)(h.noise_dbfs * 1000), 4);
    put(b, h.confirmed, 1);
    put(b, h.ended, 1);
    put(b, h.am, 1);
    put(b, h.unresolved, 1);
    put(b, (uint32_t)h.gain_tenth_db, 4);
    put(b, h.gain_auto, 1);
    put(b, h.target, 4);
    put(b, h.source, 4);
    put_text(b, h.range_name);
    put_text(b, h.protocol);
    put_text(b, h.access);
    put_text(b, h.tone);
    put_text(b, h.target_text);
    put_text(b, h.source_text);
    put_text(b, h.input_spec);
    put(b, (uint32_t)h.ppm, 4);
    put(b, h.bias_tee, 1);
    put_text(b, h.airspy.serial);
    put(b, h.airspy.sample_rate, 4);
    for (int v : {h.airspy.gain_mode, h.airspy.sensitivity_gain, h.airspy.linearity_gain, h.airspy.lna_gain,
                  h.airspy.mixer_gain, h.airspy.vga_gain, h.airspy.lna_agc, h.airspy.mixer_agc, h.airspy.bias_tee}) {
        put(b, (uint32_t)v, 4);
    }
    put_text(b, h.site);
    put(b, h.slot >= 0 && h.slot <= 2 ? (unsigned)h.slot : 0U, 1);
    put_text(b, h.crypt);
    return b;
}

/* @p b holds one whole record of @p version (its size was checked against the magic). Nothing loaded is trusted:
   every text ends at its own last byte and the slot is 0, 1 or 2. */
Hit
decode(const Bytes& b, uint32_t version) {
    Hit h{};
    size_t at = 0;
    h.session_id = take(b, at, 8);
    h.hit_id = take(b, at, 8);
    h.started_ms = take(b, at, 8);
    h.ended_ms = take(b, at, 8);
    h.frequency_hz = (uint32_t)take(b, at, 4);
    h.bandwidth_hz = (uint32_t)take(b, at, 4);
    h.step_num = (uint32_t)take(b, at, 4);
    h.step_den = (uint32_t)take(b, at, 4);
    h.range_index = (uint32_t)take(b, at, 4);
    h.power_dbfs = (int32_t)take(b, at, 4) / 1000.0f;
    h.noise_dbfs = (int32_t)take(b, at, 4) / 1000.0f;
    h.confirmed = (int)take(b, at, 1);
    h.ended = (int)take(b, at, 1);
    h.am = (int)take(b, at, 1);
    h.unresolved = (int)take(b, at, 1);
    h.gain_tenth_db = (int32_t)take(b, at, 4);
    h.gain_auto = (int)take(b, at, 1);
    h.target = (uint32_t)take(b, at, 4);
    h.source = (uint32_t)take(b, at, 4);
    take_text(b, at, h.range_name);
    take_text(b, at, h.protocol);
    take_text(b, at, h.access);
    take_text(b, at, h.tone);
    take_text(b, at, h.target_text);
    take_text(b, at, h.source_text);
    take_text(b, at, h.input_spec);
    h.ppm = (int32_t)take(b, at, 4);
    h.bias_tee = (int)take(b, at, 1);
    take_text(b, at, h.airspy.serial);
    h.airspy.sample_rate = (uint32_t)take(b, at, 4);
    for (int* v :
         {&h.airspy.gain_mode, &h.airspy.sensitivity_gain, &h.airspy.linearity_gain, &h.airspy.lna_gain,
          &h.airspy.mixer_gain, &h.airspy.vga_gain, &h.airspy.lna_agc, &h.airspy.mixer_agc, &h.airspy.bias_tee}) {
        *v = (int32_t)take(b, at, 4);
    }
    if (version >= 2) {
        take_text(b, at, h.site);
        h.slot = (int)take(b, at, 1);
        if (h.slot > 2) {
            h.slot = 0;
        }
        take_text(b, at, h.crypt);
    }
    return h;
}

/* The body size of a version 1 record: the version 2 body without what version 2 appended. */
size_t
v1_size() {
    Hit h{};
    return encode(h).size() - sizeof(h.site) - 1 - sizeof(h.crypt);
}

/* The version 2 journal beside the version 1 journal @p base: a trailing ".v1" becomes ".v2", else ".v2" is
   appended. */
std::string
v2_journal_path(const std::string& base) {
    const std::string v1 = ".v1";
    if (base.size() > v1.size() && base.compare(base.size() - v1.size(), v1.size(), v1) == 0) {
        return base.substr(0, base.size() - v1.size()) + ".v2";
    }
    return base + ".v2";
}

/* @p f's bytes on storage; false when they are not. */
bool
synced(FILE* f) {
    const bool flushed = fflush(f) == 0;
#ifdef DSD_NEO_TEST_HOOKS
    if (test_hooks.no_sync.load()) {
        return flushed;
    }
#endif
    return dsd_fsync(dsd_fileno(f)) == 0 && flushed;
}

/* The size of every version 2 record: texts are padded to their fields. */
size_t
record_size() {
    static const size_t size = 12 + encode(Hit{}).size();
    return size;
}

/* One journal record: its header, then the encoded detection. */
bool
write_hit(FILE* f, const Hit& h) {
    Bytes b = encode(h), header;
    put(header, magic, 4);
    put(header, b.size(), 4);
    put(header, checksum(b), 4);
#ifdef DSD_NEO_TEST_HOOKS
    if (const long tear = test_hooks.tear_append.exchange(0)) {
        header.insert(header.end(), b.begin(), b.end());
        (void)fwrite(header.data(), 1, std::min((size_t)tear, header.size()), f);
        return false;
    }
#endif
    return fwrite(header.data(), 1, header.size(), f) == header.size() && fwrite(b.data(), 1, b.size(), f) == b.size();
}

const char*
skip_space(const char* p) {
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
        ++p;
    }
    return p;
}

bool
parse_avoid_frequency(const char*& p, uint32_t& frequency) {
    if (*p < '0' || *p > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    unsigned long value = strtoul(p, &end, 10);
    if (errno || end == p || !value || value > UINT32_MAX) {
        return false;
    }
    frequency = (uint32_t)value;
    p = skip_space(end);
    return true;
}

/* @p text is the file's @p n bytes followed by a NUL. A NUL inside them is not a list the store takes (issue #828: the
   text after it would be dropped), nor are more than DSD_SEARCH_MAX_AVOIDS different frequencies; a frequency the file
   repeats is kept once (issue #828), so one removal lifts it. */
bool
parse_avoids(const char* text, size_t n, std::vector<uint32_t>& result) {
    if (std::memchr(text, '\0', n) != nullptr || text[n] != '\0') {
        return false;
    }
    const char* p = skip_space(text);
    if (*p++ != '[') {
        return false;
    }
    p = skip_space(p);
    if (*p == ']') {
        return !*skip_space(p + 1);
    }
    for (;;) {
        uint32_t frequency = 0;
        if (!parse_avoid_frequency(p, frequency)) {
            return false;
        }
        if (std::find(result.begin(), result.end(), frequency) == result.end()) {
            if (result.size() == DSD_SEARCH_MAX_AVOIDS) {
                return false;
            }
            result.push_back(frequency);
        }
        if (*p == ']') {
            return !*skip_space(p + 1);
        }
        if (*p++ != ',') {
            return false;
        }
        p = skip_space(p);
    }
}

/* The name after @p path's last folder separator. */
size_t
name_start(const std::string& path) {
#if DSD_PLATFORM_WIN_NATIVE
    const size_t cut = path.find_last_of("/\\");
#else
    const size_t cut = path.find_last_of('/');
#endif
    return cut == std::string::npos ? 0 : cut + 1;
}

std::string
base_name(const std::string& path) {
    return path.substr(name_start(path));
}

std::string
kept_path(const std::string& path, int n) {
    return path + ".unreadable-" + std::to_string(n);
}

bool
confirmed_absent(int err) {
    return err == ENOENT || err == ENOTDIR;
}

/* Every load opens through here: a regular file only, without following a final symbolic link and without waiting on a
   FIFO (issue #828). */
FILE*
open_existing(const std::string& path, int which) {
#ifdef DSD_NEO_TEST_HOOKS
    if (test_hooks.fail_open[which]) {
        errno = test_hooks.fail_open[which];
        return nullptr;
    }
#else
    (void)which;
#endif
    errno = 0;
    return dsd_fopen_existing_regular_file(path.c_str(), "rb");
}

/* What an open_existing() that just failed says about the file: only a confirmed absence is missing. */
FileLoad
open_failure() {
    return confirmed_absent(errno) ? DSD_APP_SEARCH_FILE_MISSING : DSD_APP_SEARCH_FILE_UNREADABLE;
}

/* Reads one store file, telling a read error from its end: a short fread() is either, and only ferror() says which
   (issue #828). */
class Reader {
  public:
    Reader(FILE* file, int which) : f_(file) {
#ifdef DSD_NEO_TEST_HOOKS
        fail_after_ = test_hooks.fail_read[which];
#else
        (void)which;
#endif
    }

    size_t
    read(void* out, size_t n) {
        size_t want = n;
#ifdef DSD_NEO_TEST_HOOKS
        if (fail_after_ >= 0 && at_ + n > (size_t)fail_after_) {
            want = (size_t)fail_after_ > at_ ? (size_t)fail_after_ - at_ : 0;
            // A stream open to read refuses this and sets its error indicator, as a failing disk would.
            (void)fputc(0, f_);
            failed_ = true;
        }
#endif
        const size_t got = want ? fread(out, 1, want, f_) : 0;
#ifdef DSD_NEO_TEST_HOOKS
        at_ += got;
#endif
        if (ferror(f_)) {
            failed_ = true;
        }
        return got;
    }

    bool
    failed() const {
        return failed_;
    }

  private:
    FILE* f_;
    bool failed_ = false;
#ifdef DSD_NEO_TEST_HOOKS
    size_t at_ = 0;
    long fail_after_ = -1;
#endif
};

/* Whether kept name @p n of a version 2 journal exists: 1, 0, or -1 when that cannot be told. */
int
probe_kept(const std::string& name, int n) {
#ifdef DSD_NEO_TEST_HOOKS
    if (test_hooks.fail_probe == n) {
        errno = EACCES;
        return -1;
    }
#else
    (void)n;
#endif
    return dsd_path_exists_nofollow(name.c_str());
}

/* What renaming a marked file aside found. */
enum class Aside { None, Kept, Gone, Refused };

/* Renames the marked @p path, never following it, to its first free kept name, which @p kept receives as a base name.
   A file or a link (whatever it names: the link itself moves) is moved. Gone when the path is confirmed absent
   (removed behind the store's back: nothing is left to keep). Refused, leaving everything as it was, when it cannot be
   told whether the path exists, when it is a real folder, FIFO, socket or device, which is never moved or replaced, or
   when no kept name is free. A no-replace rename that made the new name but could not remove the old one (its
   out_source_left) has still kept the file: the replacement then takes the old name. */
Aside
keep_aside(const std::string& path, std::string& kept) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int present = dsd_path_type_nofollow(path.c_str(), &type);
    if (present == 0) {
        return Aside::Gone;
    }
    if (present < 0 || (type != DSD_PATH_TYPE_FILE && type != DSD_PATH_TYPE_LINK)) {
        return Aside::Refused;
    }
    for (int n = 1; n <= kept_limit; ++n) {
        const std::string to = kept_path(path, n);
        if (dsd_rename_noreplace(path.c_str(), to.c_str(), nullptr) == 0) {
#ifdef DSD_NEO_TEST_HOOKS
            if (test_hooks.after_aside) {
                test_hooks.after_aside(path.c_str(), to.c_str());
            }
#endif
            kept = base_name(to);
            return Aside::Kept;
        }
        if (errno != EEXIST) {
            return Aside::Refused;
        }
    }
    return Aside::Refused;
}

/* Whether @p target may take a replacement, never following it: nothing there (moved aside, or gone), or a file or a
   link (the link itself is replaced). A folder, FIFO, socket or device is never replaced, and neither is a path that
   cannot be told: a rename over a FIFO would delete it. */
bool
replaceable(const std::string& target) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int present = dsd_path_type_nofollow(target.c_str(), &type);
    return present == 0 || (present == 1 && (type == DSD_PATH_TYPE_FILE || type == DSD_PATH_TYPE_LINK));
}

/* How one file's write went, and what renaming it aside first found. */
struct Replaced {
    bool ok = false;
    Aside aside = Aside::None;
    std::string kept;
};

/* Replaces @p target with what @p write puts in a temporary file beside it, in the order that keeps a file the store
   could not read (@p marked): (1) write and sync the temporary file, (2) rename the marked target aside, (3) replace
   the target. A failure at (1) or (2) moves nothing; one at (3) leaves the file kept. (3) replaces only nothing, a
   file or a link (replaceable()), so the retry after a kept file, which is no longer marked, never replaces what the
   move would have refused. */
template <typename Write>
Replaced
replace_file(const std::string& target, bool marked, Write write) {
    Replaced out;
    char temp[4096];
    FILE* f = dsd_fopen_private_temp_for_replace(target.c_str(), temp, sizeof(temp), "wb");
    if (!f) {
        return out;
    }
    bool ok = write(f);
    if (!synced(f)) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    if (ok && marked) {
        out.aside = keep_aside(target, out.kept);
        ok = out.aside == Aside::Kept || out.aside == Aside::Gone;
    }
    if (ok) {
        ok = replaceable(target) && dsd_replace_file_with_temp(temp, target.c_str()) == 0;
    }
    if (!ok) {
        (void)dsd_remove_file(temp);
    }
    out.ok = ok;
    return out;
}

/* The temporary files of the store's own targets ("<target>.tmp.XXXXXX", dsd_fopen_private_temp_for_replace()) that a
   crash between their creation and their rename left behind (issue #828). */
struct TempSweep {
    std::vector<std::string> prefixes, found;
};

int
collect_temp(const char* name, void* user) {
    auto* sweep = static_cast<TempSweep*>(user);
    const std::string entry(name);
    if (std::any_of(sweep->prefixes.begin(), sweep->prefixes.end(), [&entry](const std::string& prefix) {
            return entry.size() == prefix.size() + 6 && entry.compare(0, prefix.size(), prefix) == 0;
        })) {
        sweep->found.push_back(entry);
    }
    return 0;
}

/* The folder holding @p path, to list it: "." for a bare name, else the path before its name without the separator,
   except at a root ("/", "C:\\"), which keeps it: "C:" alone names that drive's current folder, not its root. */
std::string
folder_of(const std::string& path) {
    const size_t start = name_start(path);
    if (start == 0) {
        return ".";
    }
    const bool root = start == 1 || (start == 3 && path[1] == ':');
    return path.substr(0, root ? start : start - 1);
}

/* Removes those of @p targets, which share one folder. Nothing else there is touched. */
void
sweep_temps(const std::vector<std::string>& targets) {
    if (targets.empty()) {
        return;
    }
    const std::string prefix = targets.front().substr(0, name_start(targets.front()));
    const std::string folder = folder_of(targets.front());
    TempSweep sweep;
    for (const std::string& target : targets) {
        sweep.prefixes.push_back(base_name(target) + ".tmp.");
    }
    (void)dsd_dir_list(folder.c_str(), collect_temp, &sweep);
    for (const std::string& name : sweep.found) {
        (void)dsd_remove_file((prefix + name).c_str());
    }
}

/* How an append went. Gone: the journal is not the one the store knows, and nothing was written. */
enum class Append { Done, Failed, Gone };

/* Appends @p batch to the journal, which must be the @p records records the store read or wrote: added to a file that was
   emptied, cut short or begun again it would be all, or half, that is left. Only a regular file is appended to, opened
   without waiting on it: a FIFO or anything else that took the journal's name since it loaded fails the write, which
   stays owed and reported, and is never replaced. */
Append
append_history(const std::string& path, const std::vector<Row>& batch, size_t records) {
    errno = 0;
    FILE* f = dsd_fopen_append_existing_regular(path.c_str());
    if (!f) {
        return confirmed_absent(errno) ? Append::Gone : Append::Failed;
    }
    dsd_file_identity_t opened;
    if (dsd_file_stream_identity(f, &opened) != 0 || (uint64_t)opened.size != (uint64_t)records * record_size()) {
        fclose(f);
        return Append::Gone;
    }
    bool ok = std::all_of(batch.begin(), batch.end(), [f](const Row& row) { return write_hit(f, *row); });
    if (!synced(f)) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    return ok ? Append::Done : Append::Failed;
}

/* One store file's state (issue #828): how the open found it, whether it is marked (it did not load whole, so its
   first replacement renames it aside first; only that clears the mark, or its confirmed absence then), the base name
   it was kept as, and whether its write is owed. */
struct StoreFile {
    FileLoad load = DSD_APP_SEARCH_FILE_MISSING;
    bool marked = false;
    bool write_failed = false;
    std::string kept;

    void
    loaded(FileLoad state) {
        load = state;
        marked = state == DSD_APP_SEARCH_FILE_UNREADABLE;
    }

    /* Under the lock, after this file's write: a move clears the mark for good, so a replacement that fails after it
       leaves the file kept and the write owed, and the retry only writes. */
    void
    written(const Replaced& result) {
        write_failed = !result.ok;
        if (result.aside == Aside::Kept) {
            marked = false;
            load = DSD_APP_SEARCH_FILE_KEPT;
            kept = result.kept;
        } else if (result.aside == Aside::Gone) {
            marked = false;
            load = DSD_APP_SEARCH_FILE_MISSING;
        }
    }
};

/* A journal as it is read: once through, checking every record and keeping only where each detection's last one is, and
   then the rows some limits choose, from there. So what is chosen is exact whatever order the records come in, and only
   chosen rows are ever held. The file stays open between, so both read the same one. */
class JournalReader {
  public:
    StoreFile history, v1;
    size_t records = 0; // read whole, superseded ones included

    JournalReader() = default;
    JournalReader(const JournalReader&) = delete;
    JournalReader& operator=(const JournalReader&) = delete;

    ~JournalReader() {
        if (file_) {
            reached(DSD_SEARCH_STORE_TEST_LOAD_CLOSES);
            fclose(file_);
        }
    }

    void index(const std::string& base, const std::string& path);
    void choose(const Limits& limits, uint64_t now, Rows& rows);

  private:
    struct Place {
        Key key;
        uint64_t started_ms = 0;
        int64_t at = 0;
    };

    FileLoad scan();
    bool next(Reader& in, Bytes& body, FileLoad& end) const;
    bool read_at(int64_t at, Hit& hit);

    FILE* file_ = nullptr;
    int which_ = history_file;
    uint32_t version_ = 2;
    size_t body_size_ = 0;
    std::vector<Place> places_;                     // one a record
    std::unordered_map<Key, size_t, KeyHash> last_; // each detection's newest in places_
};

/* The next record's body, checked; else false and how the journal ended: whole at a clean end; unreadable at a read error
   or at a record that is incomplete, damaged or of any other version, keeping the records before it (a damaged or torn
   journal is kept aside too, so nothing after the damage is lost; issue #828). */
bool
JournalReader::next(Reader& in, Bytes& body, FileLoad& end) const {
    Bytes header(12);
    const size_t got = in.read(header.data(), header.size());
    end = !in.failed() && !got ? DSD_APP_SEARCH_FILE_OK : DSD_APP_SEARCH_FILE_UNREADABLE;
    size_t at = 0;
    if (in.failed() || got != header.size() || take(header, at, 4) != (version_ == 2 ? magic : magic_v1)
        || take(header, at, 4) != body_size_) {
        return false;
    }
    const uint32_t sum = (uint32_t)take(header, at, 4);
    return in.read(body.data(), body_size_) == body_size_ && checksum(body) == sum;
}

FileLoad
JournalReader::scan() {
    body_size_ = version_ == 2 ? record_size() - 12 : v1_size();
    Reader in{file_, which_};
    Bytes body(body_size_);
    FileLoad end = DSD_APP_SEARCH_FILE_OK;
    for (; next(in, body, end); ++records) {
        size_t at = 0; // the body's first fields: session, hit, start, end, frequency
        Key key;
        key.first = take(body, at, 8);
        key.second = take(body, at, 8);
        const uint64_t started_ms = take(body, at, 8);
        at += 8;
        if (key.first && key.second && take(body, at, 4)) {
            last_[key] = places_.size();
            Place place;
            place.key = key;
            place.started_ms = started_ms;
            place.at = (int64_t)(records * (12 + body_size_));
            places_.push_back(place);
        }
    }
    return end;
}

/* Record @p at again, checked again. An error the first pass ended on is not one of this read. */
bool
JournalReader::read_at(int64_t at, Hit& hit) {
    clearerr(file_);
    if (dsd_ftell64(file_) != at && dsd_fseek64(file_, at, SEEK_SET) != 0) {
        return false;
    }
    Reader in{file_, which_};
    Bytes body(body_size_);
    FileLoad end = DSD_APP_SEARCH_FILE_OK;
    if (!next(in, body, end)) {
        return false;
    }
    hit = decode(body, version_);
    return true;
}

/* With no version 2 journal at @p path, whether the version 1 rows may load: not while a kept version 2 journal exists,
   which a crash between renaming it aside and replacing it leaves alone. Every kept name is checked (one may have been
   removed), and one that cannot be checked counts as kept. @p history then reports the newest kept name, or stays
   unreadable when only unknowns were found. */
bool
v1_allowed(const std::string& path, StoreFile& history) {
    bool unknown = false;
    std::string newest;
    for (int n = 1; n <= kept_limit; ++n) {
        const std::string name = kept_path(path, n);
        const int found = probe_kept(name, n);
        if (found > 0) {
            newest = name;
        } else if (found < 0) {
            unknown = true;
        }
    }
    if (!newest.empty()) {
        history.load = DSD_APP_SEARCH_FILE_KEPT;
        history.kept = base_name(newest);
        return false;
    }
    if (unknown) {
        history.loaded(DSD_APP_SEARCH_FILE_UNREADABLE);
        return false;
    }
    return true;
}

/* The version 2 journal @p path when it exists, even empty or damaged; otherwise the rows of the version 1 journal
   @p base, which the first write after opening (a rewrite) copies into a new version 2 journal. The version 1 journal is
   never written, replaced, moved or removed: one that cannot be read whole is only reported (issue #828). */
void
JournalReader::index(const std::string& base, const std::string& path) {
    file_ = open_existing(path, history_file);
    if (file_) {
        history.loaded(scan());
        return;
    }
    history.loaded(open_failure());
    if (history.load != DSD_APP_SEARCH_FILE_MISSING || !v1_allowed(path, history)) {
        return;
    }
    which_ = v1_file;
    version_ = 1;
    file_ = open_existing(base, v1_file);
    v1.load = file_ ? scan() : open_failure();
}

/* The rows @p limits keep at @p now, ended, into @p rows: none too old, then the newest. One that does not read again
   leaves the file reported and, once something is saved, kept aside like any other damaged one. */
void
JournalReader::choose(const Limits& limits, uint64_t now, Rows& rows) {
    const Age age{limits.days, now};
    std::vector<int64_t> chosen;
    for (size_t i = places_.size(); i-- > 0 && chosen.size() < limits.rows;) {
        const Place& place = places_[i];
        if (last_.at(place.key) == i && !age.expired(place.started_ms)) { // its detection's last record
            chosen.push_back(place.at);
        }
    }
    for (size_t i = chosen.size(); i-- > 0;) {
        auto row = std::make_shared<Hit>();
        if (read_at(chosen[i], *row)) {
            row->ended = 1;
            rows.put(row);
        } else {
            (version_ == 2 ? history : v1).loaded(DSD_APP_SEARCH_FILE_UNREADABLE);
        }
    }
}

struct AvoidLoad {
    std::vector<uint32_t> avoids;
    StoreFile file;
};

/* All or nothing: a list that cannot be read whole loads empty and is marked. */
AvoidLoad
load_avoids(const std::string& path) {
    AvoidLoad load;
    FILE* f = open_existing(path, avoids_file);
    if (!f) {
        load.file.loaded(open_failure());
        return load;
    }
    char buf[16385];
    Reader in{f, avoids_file};
    const size_t n = in.read(buf, sizeof(buf) - 1);
    const bool whole = !in.failed() && n < sizeof(buf) - 1;
    buf[n] = '\0';
    fclose(f);
    std::vector<uint32_t> parsed;
    if (whole && parse_avoids(buf, n, parsed)) {
        load.avoids = std::move(parsed);
        load.file.loaded(DSD_APP_SEARCH_FILE_OK);
    } else {
        load.file.loaded(DSD_APP_SEARCH_FILE_UNREADABLE);
    }
    return load;
}

Replaced
rewrite_history(const std::string& path, const std::vector<Row>& rows, bool marked) {
    return replace_file(path, marked, [&rows](FILE* f) {
        return std::all_of(rows.begin(), rows.end(), [f](const Row& row) { return write_hit(f, *row); });
    });
}

Replaced
save_avoids(const std::string& path, const std::vector<uint32_t>& list, bool marked) {
    return replace_file(path, marked, [&list](FILE* f) {
        bool ok = DSD_FPRINTF(f, "[") >= 0;
        for (size_t i = 0; i < list.size(); ++i) {
            if (DSD_FPRINTF(f, "%s%u", i ? "," : "", list[i]) < 0) {
                ok = false;
            }
        }
        return DSD_FPRINTF(f, "]\n") >= 0 && ok;
    });
}

/* What one worker pass writes, all of it taken under the lock before the files are touched. */
struct Pass {
    uint64_t ticket = 0; // every request up to this one is served by the pass
    bool history = false, avoids = false;
    bool rewrite = false; // the whole history, else an append of the new rows
    bool history_marked = false, avoids_marked = false;
    std::vector<Row> rows;
    size_t records = 0; // in the journal an append adds to
    Limits limits;      // what it was taken by, in force once it is written
    uint64_t now = 0;   // the one reading of the clock its rows and the trim after it go by
    std::vector<uint32_t> avoid_list;
};

/* How a pass's files went. */
struct Outcome {
    Replaced history{true, Aside::None, {}}, avoids{true, Aside::None, {}};
};

/* Stopped: no worker, nothing is queued. Running: the worker takes requests. Closing: it finishes what was requested,
   makes one last attempt at a write still owed, and stops. */
enum class Phase { Stopped, Running, Closing };

struct Store {
    /* Open and close, one at a time, and the thread's handle. Taken before `mutex`, never by the worker or a caller that
       only reads or queues, so a join never holds `mutex`. */
    std::mutex lifecycle;
    std::thread worker;
    /* Everything below. Never held over a file operation. */
    std::mutex mutex;
    std::condition_variable wake, finished;
    /* `base` is the path the store was opened with: the version 1 journal, and the avoid list's prefix (unchanged, so
       every release shares one avoid list). `path` is the version 2 journal this store reads and writes. All three
       change only while no worker runs. */
    std::string base, path, avoid_path;
    /* `pending` holds the rows of the history no write has taken yet, in the order they were stored: a row that leaves the
       history leaves it too, so it never holds more. During the load, which merges it, it holds at most as many as the
       largest limit, whatever their age. */
    Rows history, pending;
    /* The limits asked for, and those in force. A change is in force once the next save has worked: a stricter one makes
       that save a rewrite, and until then every row stays shown. Only a change that drops nothing, with no save under
       way, and one the load can still choose by are in force at once. */
    Limits limits, applied;
    /* The permanent avoids. The runtime's permanent list, which the running search reads, is set from it under the
       mutex at every change, so the two never disagree and only this store writes that list (issue #828). */
    std::vector<uint32_t> avoids;
    dsd_signal_search_status status{};
    Phase phase = Phase::Stopped;
    bool loading = false, writing = false, dirty_avoids = false;
    /* The next history write must replace the journal, never append: it is missing or unreadable, or a write to it failed
       and may have left part of a record, which would hide every record after it from the next load. */
    bool replace_next = false;
    /* Requests are numbered as they are accepted (the load, a detection, an avoid change, another attempt at a failed
       write) and served in order; both numbers only grow. A flush waits for its own number. */
    uint64_t accepted = 0, served = 0;
    /* Indexed by dsd_app_search_store_file. A file whose write failed stays owed until its own write succeeds; every
       worker pass retries it. */
    StoreFile files[file_count];
    size_t records = 0;
    /* Bumped on every change a frontend shows: history rows (upserts, trims, reloads), the permanent avoids, and
       which session's avoid list is shown (session_avoids_shown_locked()); the runtime's session revision adds the
       rest. */
    uint64_t history_revision = 1, avoids_revision = 1;

    ~Store() {
        std::lock_guard<std::mutex> life(lifecycle);
        stop();
    }

    bool
    owed() const {
        return files[history_file].write_failed || files[avoids_file].write_failed;
    }

    /* Queues one request for the worker, if there is one. */
    void
    request_locked() {
        if (phase != Phase::Stopped) {
            ++accepted;
            wake.notify_all();
        }
    }

    /* Hands the permanent avoids to the runtime list the search reads. Under the mutex, so the runtime takes every change
       in the order the store made it. */
    void
    publish_avoids_locked() const {
        dsd_signal_search_avoids_permanent_set(avoids.data(), avoids.size());
    }

    void
    avoids_changed_locked() {
        ++avoids_revision;
        publish_avoids_locked();
        dirty_avoids = true;
        request_locked();
    }

    /* With `lifecycle` held. */
    void
    stop() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (phase == Phase::Running) {
                phase = Phase::Closing;
            }
            wake.notify_all();
        }
        reached(DSD_SEARCH_STORE_TEST_CLOSING);
        if (worker.joinable()) {
            worker.join();
        }
    }

    /* With `lifecycle` held and the store stopped. The avoids are there when this returns, since a search must not start
       without them; the history loads on the worker. */
    void
    start(const std::string& at) {
        const std::string journal = v2_journal_path(at), avoid_file = at + ".avoids.json";
        sweep_temps({journal, avoid_file});
        AvoidLoad found = load_avoids(avoid_file);
        std::lock_guard<std::mutex> lock(mutex);
        base = at;
        path = journal;
        avoid_path = avoid_file;
        history.clear();
        pending.clear();
        replace_next = dirty_avoids = false;
        applied = limits;
        records = 0;
        std::fill(files, files + file_count, StoreFile{});
        files[avoids_file] = found.file;
        avoids = std::move(found.avoids);
        ++history_revision;
        ++avoids_revision;
        publish_avoids_locked();
        worker = std::thread([this] { run(); });
        loading = true;
        phase = Phase::Running;
        ++accepted;
#ifdef DSD_NEO_TEST_HOOKS
        test_hooks.start_rows.store(limits.rows);
        test_hooks.start_days.store(limits.days);
        test_hooks.pending_most.store(0);
#endif
    }

    Limits
    limits_now() {
        std::lock_guard<std::mutex> lock(mutex);
        return limits;
    }

    /* Reads the journal without the lock. Rows are chosen from it by the limits in force and one reading of the clock, and
       chosen again when the limits changed before they could be installed. */
    void
    load() {
        JournalReader journal;
        journal.index(base, path);
        reached(DSD_SEARCH_STORE_TEST_LOAD_INDEXED);
        for (;;) {
            const Limits chosen_by = limits_now();
            const uint64_t now = now_ms();
            Rows rows;
            journal.choose(chosen_by, now, rows);
#ifdef DSD_NEO_TEST_HOOKS
            test_hooks.rows_read.store(rows.size());
#endif
            reached(DSD_SEARCH_STORE_TEST_LOAD_READ);
            std::lock_guard<std::mutex> lock(mutex);
            if (limits == chosen_by) {
                install_locked(journal, rows, now);
                return;
            }
        }
    }

    /* The file's rows, then everything published since the open, under the limits both were chosen by and at the same
       @p now: a published detection replaces its record from the file, and only the file's are ended. */
    void
    install_locked(const JournalReader& journal, Rows& rows, uint64_t now) {
        std::swap(history, rows);
        for (const Row& row : pending.all()) {
            history.put(row);
        }
        records = journal.records;
        files[history_file] = journal.history;
        files[v1_file] = journal.v1;
        replace_next = journal.history.load != DSD_APP_SEARCH_FILE_OK;
        loading = false;
        ++history_revision;
        retain_locked(now);
    }

    /* What the history keeps under the limits in force. What leaves it is no longer waited for. */
    void
    retain_locked(uint64_t now) {
        const std::vector<Row> gone = history.retain(applied, now);
        if (!gone.empty()) {
            ++history_revision;
        }
        if (!loading) { // then `pending` has all that was published, whatever is on show
            std::for_each(gone.begin(), gone.end(), [this](const Row& row) { pending.erase(*row); });
        }
    }

    void
    limit_locked(const Limits& wanted) {
        limits = wanted;
        if (loading || phase == Phase::Stopped || !(writing || stricter(limits, applied))) {
            applied = limits;
            retain_locked(now_ms());
        }
    }

    /* What the history's write is. Age alone never costs a rewrite per detection: the file loses expired rows at its
       next rewrite. */
    void
    take_history_locked(Pass& pass) {
        pass.now = now_ms();
        pass.limits = limits;
        pass.records = records;
        pass.history_marked = files[history_file].marked;
        pass.rewrite = replace_next || pass.history_marked || stricter(limits, applied)
                       || records + pending.size() > history.size() + std::max(spare_records, history.size());
        pass.rows = pass.rewrite ? history.kept_by(pass.limits, pass.now) : pending.kept_by(pass.limits, pass.now);
        pending.clear();
    }

    Pass
    take_locked() {
        Pass pass;
        pass.ticket = accepted;
        pass.history = !pending.empty() || files[history_file].write_failed;
        if (pass.history) {
            take_history_locked(pass);
        }
        pass.avoids = dirty_avoids || files[avoids_file].write_failed;
        if (pass.avoids) {
            pass.avoid_list = avoids;
            pass.avoids_marked = files[avoids_file].marked;
        }
        dirty_avoids = false;
        writing = true;
        return pass;
    }

    /* Saving one file settles nothing about the other. With the history saved, the limits it was saved by are in force, and
       the rows they do not keep go before anyone who waited hears of it; a failed write changes nothing. */
    void
    settle_locked(const Pass& pass, const Outcome& outcome) {
        writing = false;
        if (pass.avoids) {
            files[avoids_file].written(outcome.avoids);
        }
        if (pass.history) {
            files[history_file].written(outcome.history);
            replace_next = !outcome.history.ok;
        }
        if (pass.history && outcome.history.ok) {
            records = pass.rewrite ? pass.rows.size() : records + pass.rows.size();
            applied = pass.limits;
            retain_locked(pass.now);
        }
#ifdef DSD_NEO_TEST_HOOKS
        test_hooks.served_rows.store(history.size());
        test_hooks.served_pending.store(pending.size());
#endif
        served = pass.ticket;
        finished.notify_all();
    }

    /* One worker pass, entered and left holding @p lock: takes what is pending and every file still owed, writes them
       unlocked, and records how each write went. */
    void
    write_pass(std::unique_lock<std::mutex>& lock) {
        Pass pass = take_locked();
        lock.unlock();
        reached(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
        Outcome outcome;
        if (pass.history && !pass.rewrite) {
            const Append append = append_history(path, pass.rows, pass.records);
            outcome.history.ok = append == Append::Done;
            if (append == Append::Gone) {
                lock.lock();
                pass.rewrite = true;
                pass.rows = history.kept_by(pass.limits, pass.now); // `pending` still owes a save by newer limits
                lock.unlock();
            }
        }
        if (pass.history && pass.rewrite) {
            outcome.history = rewrite_history(path, pass.rows, pass.history_marked);
        }
        if (pass.avoids) {
            outcome.avoids = save_avoids(avoid_path, pass.avoid_list, pass.avoids_marked);
        }
        reached(DSD_SEARCH_STORE_TEST_WRITE_DONE);
        lock.lock();
        settle_locked(pass, outcome);
        lock.unlock();
        reached(DSD_SEARCH_STORE_TEST_WRITE_SETTLED);
        pass = Pass(); // the rows it dropped are freed here, without the lock
        lock.lock();
    }

    /* A close ends it once everything accepted is served and any write still owed had one more attempt: each failure its
       own, so what was accepted during such an attempt gets another. */
    void
    run() {
        load();
        uint64_t last_try = 0;
        std::unique_lock<std::mutex> lock(mutex);
        ++served; // the open's own request, the first, now that the journal is closed again
        finished.notify_all();
        for (;;) {
            wake.wait(lock, [this] { return accepted != served || phase == Phase::Closing; });
            if (accepted == served) {
                if (!owed() || last_try == accepted) {
                    break;
                }
                last_try = ++accepted;
            }
            write_pass(lock);
        }
        phase = Phase::Stopped;
        finished.notify_all();
        lock.unlock();
        reached(DSD_SEARCH_STORE_TEST_STOPPED);
    }

    void
    flush() {
        std::unique_lock<std::mutex> lock(mutex);
        if (owed()) {
            request_locked();
        }
        const uint64_t mine = accepted;
        reached(DSD_SEARCH_STORE_TEST_FLUSH_WAITS);
        finished.wait(lock, [this, mine] { return served >= mine; });
#ifdef DSD_NEO_TEST_HOOKS
        if (served < mine) {
            ++test_hooks.flushes_unserved;
        }
#endif
    }

    /* A detection too old is not stored. One already in the history leaves it with the others that expired, once, and its
       later publications find nothing to change. */
    void
    publish_locked(const Hit& hit, const Bytes& encoded) {
        const uint64_t now = applied.days > 0 ? now_ms() : 0;
        const Row held = history.find(hit);
        if (Age{applied.days, now}.expired(hit.started_ms)) {
            if (held) {
                retain_locked(now);
            }
            return;
        }
        if (held && encode(*held) == encoded) {
            return;
        }
        const Row row = std::make_shared<const Hit>(hit);
        history.put(row);
        if (phase != Phase::Stopped) {
            pending.put(row);
        }
        ++history_revision;
        retain_locked(now);
        if (loading) {
            (void)pending.retain(Limits{DSD_SEARCH_HISTORY_MAX, 0}, 0);
        }
#ifdef DSD_NEO_TEST_HOOKS
        test_hooks.pending_most.store(std::max(test_hooks.pending_most.load(), pending.size()));
#endif
        request_locked();
    }
};

Store store;

/* The session whose own avoid list the frontends are shown: the store's running or paused search, none once it failed
   or stopped. The list itself is the engine's, in the runtime. */
uint64_t
session_avoids_shown_locked() {
    const int phase = store.status.phase;
    return phase == DSD_SEARCH_STOPPED || phase == DSD_SEARCH_ERROR ? 0 : store.status.session_id;
}

/* Replace the published status, moving the avoid revision when that changes which session's avoids are shown. */
void
status_set_locked(const dsd_signal_search_status& status) {
    const uint64_t shown = session_avoids_shown_locked();
    store.status = status;
    if (session_avoids_shown_locked() != shown) {
        ++store.avoids_revision;
    }
}
} // namespace

extern "C" int
dsd_app_signal_search_store_open(const char* path) {
    if (!path || !*path) {
        return -1;
    }
    std::lock_guard<std::mutex> life(store.lifecycle);
    {
        std::lock_guard<std::mutex> lock(store.mutex);
        if (store.phase == Phase::Running && store.base == path) {
            return 0;
        }
    }
    store.stop();
    store.start(path);
    return 0;
}

extern "C" int
dsd_app_signal_search_history_limits(size_t rows, int days) {
    if (rows < 1 || rows > DSD_SEARCH_HISTORY_MAX || days < 0 || days > most_days) {
        return -1;
    }
    Limits wanted;
    wanted.rows = rows;
    wanted.days = days;
    std::lock_guard<std::mutex> lock(store.mutex);
    store.limit_locked(wanted);
    return 0;
}

/* A closed store keeps no permanent avoids, and a search reads none from it; the next open loads the file again. */
extern "C" void
dsd_app_signal_search_store_close(void) {
    std::lock_guard<std::mutex> life(store.lifecycle);
    store.stop();
    std::lock_guard<std::mutex> lock(store.mutex);
    if (!store.avoids.empty()) {
        store.avoids.clear();
        ++store.avoids_revision;
    }
    store.publish_avoids_locked();
}

extern "C" void
dsd_app_signal_search_store_flush(void) {
    store.flush();
}

extern "C" void
dsd_app_signal_search_publish(const dsd_signal_search_status* status, const Hit* hit, void* context) {
    (void)context;
    if (!hit || !hit->hit_id) {
        std::lock_guard<std::mutex> lock(store.mutex);
        status_set_locked(*status);
        return;
    }
    const Bytes encoded = encode(*hit);
    std::lock_guard<std::mutex> lock(store.mutex);
    status_set_locked(*status);
    store.publish_locked(*hit, encoded);
}

extern "C" void
dsd_app_signal_search_status_get(dsd_signal_search_status* status, char* error, size_t capacity) {
    std::lock_guard<std::mutex> lock(store.mutex);
    if (status) {
        *status = store.status;
    }
    if (error && capacity) {
        DSD_SNPRINTF(error, capacity, "%s",
                     store.owed() ? "Signal search history or avoids could not be saved; retained in memory" : "");
    }
}

extern "C" int
dsd_app_signal_search_store_file_state(int which, dsd_app_search_file_load* state, int* write_failed, char* kept_name,
                                       size_t cap) {
    if (which < 0 || which >= file_count) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(store.mutex);
    const StoreFile& file = store.files[which];
    if (state) {
        *state = file.load;
    }
    if (write_failed) {
        *write_failed = file.write_failed ? 1 : 0;
    }
    if (kept_name && cap) {
        DSD_SNPRINTF(kept_name, cap, "%s", file.load == DSD_APP_SEARCH_FILE_KEPT ? file.kept.c_str() : "");
    }
    return 0;
}

#ifdef DSD_NEO_TEST_HOOKS
extern "C" void
dsd_app_signal_search_store_test_fail_open(int which, int err) {
    if (which >= 0 && which < file_count) {
        test_hooks.fail_open[which] = err;
    }
}

extern "C" void
dsd_app_signal_search_store_test_fail_read(int which, long after) {
    if (which >= 0 && which < file_count) {
        test_hooks.fail_read[which] = after;
    }
}

extern "C" void
dsd_app_signal_search_store_test_fail_probe(int n) {
    test_hooks.fail_probe = n;
}

extern "C" void
dsd_app_signal_search_store_test_tear_append(long after) {
    test_hooks.tear_append.store(after);
}

extern "C" void
dsd_app_signal_search_store_test_now(uint64_t ms) {
    test_hooks.now_ms.store(ms);
}

extern "C" void
dsd_app_signal_search_store_test_at(void (*fn)(int point)) {
    test_hooks.at.store(fn);
}

extern "C" size_t
dsd_app_signal_search_store_test_rows_read(void) {
    return test_hooks.rows_read.load();
}

extern "C" void
dsd_app_signal_search_store_test_served(size_t* rows, size_t* pending) {
    *rows = test_hooks.served_rows.load();
    *pending = test_hooks.served_pending.load();
}

extern "C" int
dsd_app_signal_search_store_test_flushes_unserved(void) {
    return test_hooks.flushes_unserved.load();
}

extern "C" size_t
dsd_app_signal_search_store_test_pending_most(void) {
    return test_hooks.pending_most.load();
}

extern "C" void
dsd_app_signal_search_store_test_start_limits(size_t* rows, int* days) {
    *rows = test_hooks.start_rows.load();
    *days = test_hooks.start_days.load();
}

extern "C" int
dsd_app_signal_search_store_test_idle(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.served == store.accepted ? 1 : 0;
}

extern "C" void
dsd_app_signal_search_store_test_no_sync(int on) {
    test_hooks.no_sync.store(on != 0);
}

extern "C" void
dsd_app_signal_search_store_test_folder_of(const char* path, char* out, size_t cap) {
    DSD_SNPRINTF(out, cap, "%s", folder_of(path).c_str());
}

extern "C" void
dsd_app_signal_search_store_test_after_aside(void (*fn)(const char* path, const char* kept)) {
    std::lock_guard<std::mutex> lock(store.mutex);
    test_hooks.after_aside = fn;
}
#endif

extern "C" size_t
dsd_app_signal_search_history_get(Hit* hits, size_t capacity) {
    return dsd_app_signal_search_history_snapshot(hits, capacity, nullptr);
}

extern "C" size_t
dsd_app_signal_search_history_count(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.history.size();
}

extern "C" uint64_t
dsd_app_signal_search_history_revision(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.history_revision;
}

/* The rows' pointers are taken under the lock and the rows copied without it. */
extern "C" size_t
dsd_app_signal_search_history_snapshot(Hit* hits, size_t capacity, uint64_t* revision) {
    std::vector<Row> rows;
    {
        std::lock_guard<std::mutex> lock(store.mutex);
        if (revision) {
            *revision = store.history_revision;
        }
        rows = store.history.newest(hits ? capacity : 0);
    }
    std::transform(rows.begin(), rows.end(), hits, [](const Row& row) { return *row; });
    return rows.size();
}

dsd_app_signal_search_view
dsd_app_signal_search_history_view(size_t most) {
    dsd_app_signal_search_view view;
    std::lock_guard<std::mutex> lock(store.mutex);
    view.rows = store.history.newest(most);
    view.count = store.history.size();
    view.revision = store.history_revision;
    view.loading = store.loading;
    return view;
}

extern "C" int
dsd_app_signal_search_history_loading(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.loading ? 1 : 0;
}

/* Both counters only grow, so their sum moves whenever either does. */
extern "C" uint64_t
dsd_app_signal_search_avoids_revision(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.avoids_revision + dsd_signal_search_avoids_session_revision();
}

extern "C" size_t
dsd_app_signal_search_session_avoids_get(uint32_t* frequencies, size_t capacity) {
    std::lock_guard<std::mutex> lock(store.mutex);
    const uint64_t shown = session_avoids_shown_locked();
    if (!frequencies || !capacity || !shown) {
        return 0;
    }
    uint64_t session = 0;
    const size_t n = dsd_signal_search_avoids_session_get(&session, frequencies, capacity);
    return session == shown ? n : 0;
}

extern "C" void
dsd_app_signal_search_session_ended(void) {
    std::lock_guard<std::mutex> lock(store.mutex);
    /* A rejected start leaves an error with no coordinator to publish STOPPED. Keep its message for the idle screen,
       but nothing the next session sees may claim the tuner or a running phase. */
    if (store.status.phase != DSD_SEARCH_STOPPED || store.status.owned) {
        dsd_signal_search_status ended = store.status;
        ended.phase = DSD_SEARCH_STOPPED;
        ended.owned = 0;
        ended.identifying = 0;
        ended.live_power_valid = 0;
        ended.revision = dsd_signal_search_status_revision_next();
        status_set_locked(ended);
    }
}

extern "C" size_t
dsd_app_signal_search_avoids_get(uint32_t* frequencies, size_t capacity) {
    std::lock_guard<std::mutex> lock(store.mutex);
    size_t n = frequencies ? std::min(capacity, store.avoids.size()) : 0;
    for (size_t i = 0; i < n; ++i) {
        frequencies[i] = store.avoids[i];
    }
    return n;
}

extern "C" int
dsd_app_signal_search_permanent_avoid(uint32_t frequency) {
    if (frequency == 0) {
        return DSD_APP_SEARCH_AVOID_INVALID;
    }
    std::lock_guard<std::mutex> lock(store.mutex);
    if (std::find(store.avoids.begin(), store.avoids.end(), frequency) != store.avoids.end()) {
        return DSD_APP_SEARCH_AVOID_DUPLICATE;
    }
    if (store.avoids.size() >= DSD_SEARCH_MAX_AVOIDS) {
        return DSD_APP_SEARCH_AVOID_FULL;
    }
    store.avoids.push_back(frequency);
    store.avoids_changed_locked();
    return DSD_APP_SEARCH_AVOID_ADDED;
}

extern "C" int
dsd_app_signal_search_avoids_replace(const uint32_t* frequencies, size_t count) {
    if (count > DSD_SEARCH_MAX_AVOIDS || (count > 0 && frequencies == nullptr)
        || std::find(frequencies, frequencies + count, 0U) != frequencies + count) {
        return -1;
    }
    std::vector<uint32_t> next;
    for (size_t i = 0; i < count; ++i) {
        if (std::find(next.begin(), next.end(), frequencies[i]) == next.end()) {
            next.push_back(frequencies[i]);
        }
    }
    {
        std::lock_guard<std::mutex> lock(store.mutex);
        if (store.phase != Phase::Running) {
            return 1;
        }
        // A file that could not be read has other ones, which would be back once it can.
        if (store.avoids != next || store.files[avoids_file].marked) {
            store.avoids = std::move(next);
            store.avoids_changed_locked();
        }
    }
    store.flush(); // which also tries a write once more that was owed before
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.files[avoids_file].write_failed ? 1 : 0;
}

extern "C" int
dsd_app_signal_search_avoid_remove(uint32_t frequency) {
    std::lock_guard<std::mutex> lock(store.mutex);
    auto found = std::find(store.avoids.begin(), store.avoids.end(), frequency);
    if (found == store.avoids.end()) {
        return -1;
    }
    store.avoids.erase(found);
    store.avoids_changed_locked();
    return 0;
}
