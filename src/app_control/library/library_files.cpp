// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_files.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <new>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace dsd_library {

namespace {

#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

bool
is_absence(int error) {
    return error == ENOENT || error == ENOTDIR;
}

/* What is left to read from @p fd in @p out, which has room for one byte more than there should be. Not through the
   stream, whose buffer would keep keys. False on an error, before the end too, or another size. */
bool
read_whole(int fd, Json* out) {
    std::size_t have = 0;
    while (have < out->size()) {
        const auto got = dsd_read(fd, out->data() + have, out->size() - have);
        if (got == 0) {
            errno = 0;
            return have + 1 == out->size();
        }
        if (got > 0) {
            have += static_cast<std::size_t>(got);
        } else if (errno != EINTR) {
            return false;
        }
    }
    errno = 0;
    return false;
}

bool
write_whole(int fd, const Json& text) {
    std::size_t done = 0;
    while (done < text.size()) {
        const auto put = dsd_write(fd, text.data() + done, text.size() - done);
        if (put < 0 && errno == EINTR) {
            continue;
        }
        if (put <= 0) {
            return false;
        }
        done += static_cast<std::size_t>(put);
    }
    return true;
}

/* Windows has no call that syncs a folder. It refuses to replace a file that somebody has open, a virus scanner for one,
   as busy or as denied. */
#ifdef _WIN32
constexpr bool kNoFolderSync = true;
constexpr int kOpenElsewhere = EACCES;
#else
constexpr bool kNoFolderSync = false;
constexpr int kOpenElsewhere = EBUSY;
#endif

/* 0 when the folder @p path is made or something is there, else the errno. */
int
make_one(const std::string& path) {
    return dsd_mkdir(path.c_str(), 0700) == 0 || errno == EEXIST ? 0 : errno;
}

} // namespace

bool
passes(int error) {
    return error == EBUSY || error == kOpenElsewhere;
}

#ifdef DSD_NEO_TEST_HOOKS
namespace {
StepHook g_step_hook = nullptr;
}

void
step_hook_for_test(StepHook hook) {
    g_step_hook = hook;
}

StepFate
step_fate(FileStep step, const char* path) {
    return g_step_hook != nullptr ? g_step_hook(step, path) : StepFate::Go;
}
#endif

int
make_folders(const std::string& path) {
    std::vector<std::string> missing;
    std::string at = path;
    int error = make_one(at);
    while (error == ENOENT) {
        const std::size_t cut = at.find_last_of(kSeparators);
        if (cut == std::string::npos || cut == 0) {
            return error;
        }
        missing.push_back(at);
        at.resize(cut);
        error = make_one(at);
    }
    for (; error == 0 && !missing.empty(); missing.pop_back()) {
        error = make_one(missing.back());
    }
    return error;
}

std::string
canonical(const std::string& path) {
    char out[4096] = "";
    return dsd_path_canonical(path.c_str(), out, sizeof out) == 0 ? std::string(out) : std::string();
}

std::string
without_end(const char* path) {
    std::string out(path);
    while (out.size() > 1 && std::strchr(kSeparators, out.back()) != nullptr) {
        out.pop_back();
    }
    return out;
}

namespace {

struct Names {
    std::vector<std::string> all;
    bool failed = false;
};

/* Nothing can be thrown through the walk. */
int
add_name(const char* name, void* user) {
    Names* const names = static_cast<Names*>(user);
    try {
        names->all.emplace_back(name);
    } catch (const std::bad_alloc&) {
        names->failed = true;
    }
    return names->failed ? 1 : 0;
}

} // namespace

bool
list_files(const std::string& folder, std::vector<std::string>* names) {
    const std::string base = folder + "/";
    std::vector<std::string> folders(1); /* each with a '/' at its end, but for the first */
    names->clear();
    while (!folders.empty()) {
        const std::string inside = folders.back();
        folders.pop_back();
        Names found;
        if (dsd_dir_list_all((base + inside).c_str(), add_name, &found) != 0 || found.failed) {
            errno = found.failed ? ENOMEM : errno;
            return false;
        }
        for (const std::string& name : found.all) {
            const std::string at = inside + name;
            dsd_path_type type = DSD_PATH_TYPE_OTHER;
            const int there = dsd_path_type_nofollow((base + at).c_str(), &type);
            if (there == 1 && type == DSD_PATH_TYPE_DIR) {
                folders.push_back(at + "/");
            } else if (there == 1 && type == DSD_PATH_TYPE_FILE) {
                names->push_back(at);
            } else {
                errno = there == 1 ? EINVAL : there == 0 ? ENOENT : errno;
                return false;
            }
        }
    }
    std::sort(names->begin(), names->end());
    return true;
}

FileLook
look_at(const std::string& path) {
    FileLook out;
    if (dsd_path_file_mark(path.c_str(), &out.mark) == 0) {
        out.there = FileLook::There::Yes;
    } else if (is_absence(errno)) {
        out.there = FileLook::There::No;
    } else {
        (void)dsd_path_type_nofollow(path.c_str(), &out.kind);
    }
    return out;
}

bool
same_look(const FileLook& a, const FileLook& b) {
    return a.there == b.there && a.kind == b.kind
           && (a.there != FileLook::There::Yes || dsd_file_mark_same(&a.mark, &b.mark) == 1);
}

std::uint64_t
digest_of(const Json& text) {
    return std::accumulate(text.begin(), text.end(), std::uint64_t{14695981039346656037U},
                           [](std::uint64_t sum, char byte) {
                               return (sum ^ static_cast<unsigned char>(byte)) * std::uint64_t{1099511628211U};
                           });
}

FileText
read_file(const std::string& path, std::int64_t most) {
    FileText out;
    std::FILE* const fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    if (fp == nullptr) {
        const int error = errno;
        out.error = error;
        if (is_absence(error)) {
            out.state = FileText::State::Missing;
            out.look.there = FileLook::There::No;
            return out;
        }
        LOG_ERROR("Library: %s cannot be opened: %s\n", path.c_str(), std::strerror(error));
        out.look = look_at(path);
        return out;
    }
    const bool looked = dsd_file_stream_mark(fp, &out.look.mark) == 0;
    const std::int64_t size = out.look.mark.identity.size;
    bool read = false;
    errno = 0;
    if (looked && size <= most) {
        try {
            out.text.resize(static_cast<std::size_t>(size) + 1);
            read = do_step(FileStep::Read, path, [&]() { return read_whole(dsd_fileno(fp), &out.text); });
        } catch (const std::bad_alloc&) {
            errno = ENOMEM;
        }
    }
    const int error = errno;
    (void)std::fclose(fp);
    out.look.there = looked ? FileLook::There::Yes : FileLook::There::Unknown;
    if (!read) {
        LOG_ERROR("Library: %s cannot be read: %s\n", path.c_str(),
                  size > most  ? "it is too large"
                  : error != 0 ? std::strerror(error)
                               : "it changed meanwhile");
        out.error = error;
        out.text = Json();
        return out;
    }
    out.text.pop_back();
    out.state = FileText::State::Read;
    out.digest = digest_of(out.text);
    return out;
}

std::vector<FileText>
read_files(const std::vector<std::string>& paths) {
    std::vector<FileText> out;
    std::transform(paths.begin(), paths.end(), std::back_inserter(out),
                   [](const std::string& path) { return read_file(path); });
    return out;
}

bool
write_new_file(const std::string& path, const Json& text) {
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wbx");
    bool ok = fp != nullptr && write_whole(dsd_fileno(fp), text);
    int error = errno;
    if (fp != nullptr && std::fclose(fp) != 0 && ok) {
        error = errno;
        ok = false;
    }
    if (!ok) {
        LOG_ERROR("Library: %s cannot be written: %s\n", path.c_str(), std::strerror(error));
    }
    return ok;
}

StagedFile::StagedFile(const std::string& path, const Json& text) : m_path(path), m_digest(digest_of(text)) {
    std::vector<char> name(path.size() + 32);
    m_name.reserve(name.size()); /* so that nothing can go wrong between the open and the close */
    std::FILE* fp = nullptr;
    bool ok = do_step(FileStep::Stage, path, [&]() {
        fp = dsd_fopen_private_temp_for_replace(path.c_str(), name.data(), name.size(), "wb");
        return fp != nullptr;
    });
    int error = errno;
    if (fp != nullptr) {
        m_name = name.data();
        const int fd = dsd_fileno(fp);
        ok = do_step(FileStep::Write, m_name, [&]() { return write_whole(fd, text); })
             && do_step(FileStep::Sync, m_name, [&]() { return dsd_fsync(fd) == 0; });
        error = errno;
        const bool closed = do_step(FileStep::Close, m_name, [&]() { return std::fclose(fp) == 0; });
        error = ok ? errno : error;
        ok = ok && closed;
    }
    if (!ok) {
        LOG_ERROR("Library: no new %s could be written: %s\n", path.c_str(), std::strerror(error));
        m_error = error;
        remove();
    }
}

StagedFile::~StagedFile() { remove(); }

StagedFile::StagedFile(StagedFile&& other) noexcept
    : m_path(std::move(other.m_path)), m_name(std::move(other.m_name)), m_digest(other.m_digest),
      m_error(other.m_error) {
    other.m_name.clear();
}

void
StagedFile::remove() {
    if (!m_name.empty() && dsd_remove_file(m_name.c_str()) != 0 && !is_absence(errno)) {
        LOG_ERROR("Library: the temporary file %s could not be removed\n", m_name.c_str());
    }
    m_name.clear();
}

/* Whether the file is at the path after all, for a rename that was reported as failed. */
StagedFile::Arrival
StagedFile::arrival() const {
    try {
        const FileText now = read_file(m_path);
        if (now.state == FileText::State::Read) {
            return now.digest == m_digest ? Arrival::Yes : Arrival::No;
        }
        if (now.state == FileText::State::Missing) {
            return Arrival::No;
        }
    } catch (const std::bad_alloc&) {
        return Arrival::Unknown;
    }
    return Arrival::Unknown;
}

StagedFile::Arrival
StagedFile::replace(std::uint64_t deadline_ns) {
    dsd_replace_status status = DSD_REPLACE_FAILED;
    const auto rename = [&]() {
        status = dsd_replace_file_with_temp_report(m_name.c_str(), m_path.c_str(), nullptr);
        return status != DSD_REPLACE_FAILED;
    };
    constexpr std::uint64_t kPauseNs = 10000000;
    bool renamed = do_step(FileStep::Replace, m_path, rename);
    int error = errno;
    std::uint64_t now_ns = dsd_realtime_mono_ns();
    while (!renamed && passes(error) && now_ns < deadline_ns) {
        dsd_sleep_ns(std::min(kPauseNs, deadline_ns - now_ns));
        now_ns = dsd_realtime_mono_ns();
        if (now_ns < deadline_ns) {
            renamed = do_step(FileStep::Replace, m_path, rename);
            error = errno;
            now_ns = dsd_realtime_mono_ns();
        }
    }
    if (!renamed) {
        const Arrival arrived = arrival();
        if (arrived != Arrival::Yes) {
            const bool unknown = arrived == Arrival::Unknown;
            LOG_ERROR("Library: %s could not be replaced: %s%s%s\n", m_path.c_str(), std::strerror(error),
                      unknown ? "; it cannot be read now, and what was to be saved is in " : "",
                      unknown ? m_name.c_str() : "");
            if (unknown) {
                m_name.clear();
            }
            m_error = error;
            return arrived;
        }
        dsd_fsync_parent_dir(m_path.c_str());
    }
    const bool synced = status == DSD_REPLACE_SYNCED || (kNoFolderSync && status == DSD_REPLACE_UNSYNCED);
    if (!do_step(FileStep::SyncFolder, m_path, [synced]() { return synced; })) {
        LOG_WARN("WARNING: Library: %s is saved, but the change may be lost in a power cut\n", m_path.c_str());
    }
    m_name.clear(); /* the name is free, and may be somebody else's by now */
    return Arrival::Yes;
}

std::string
StagedFile::keep_aside() {
    constexpr int kMost = 99;
    for (int n = 1; n <= kMost; ++n) {
        std::string kept = m_path + ".unreadable-" + std::to_string(n);
        int left = 0;
        if (do_step(FileStep::Aside, kept,
                    [&]() { return dsd_rename_noreplace(m_name.c_str(), kept.c_str(), &left) == 0; })) {
            dsd_fsync_parent_dir(kept.c_str());
            if (left == 0) {
                m_name.clear();
            }
            remove();
            LOG_WARN("WARNING: Library: %s was damaged; it is kept as %s\n", m_path.c_str(),
                     kept.c_str() + kept.find_last_of("/\\") + 1);
            return kept;
        }
        if (errno != EEXIST) {
            break;
        }
    }
    LOG_ERROR("Library: the damaged %s could not be kept aside, so it stays: %s\n", m_path.c_str(),
              std::strerror(errno));
    return std::string();
}

} // namespace dsd_library
