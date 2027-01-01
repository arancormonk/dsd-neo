// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The library's files: read whole, written beside the one they replace, put in place, and what a test needs to
 * stop or fail each step of that.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_FILES_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_FILES_H_

#include <cstdint>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <string>
#include <vector>

#ifdef DSD_NEO_TEST_HOOKS
#include <cerrno>
#endif

namespace dsd_library {

/** @brief @p path without separators at its end, but for a root's own. */
std::string without_end(const char* path);

/** @brief @p path with its links resolved; empty when nothing is there. */
std::string canonical(const std::string& path);

/** What stands between two folders of a path. */
#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

/** @brief Makes the folder @p path, for this user alone, and those above it that are missing.
 * @return 0, or the errno of what failed. */
int make_folders(const std::string& path);

/** @brief Whether a rename that failed with @p error is worth another try: somebody has a file open. */
bool passes(int error);

/** @brief The files in the folder @p folder and in those in it, by their names from there with '/', in order. False,
 * with errno, when that cannot be told, or when something there is no file and no folder. */
bool list_files(const std::string& folder, std::vector<std::string>* names);

/** What is at a name, by its size and time. */
struct FileLook {
    enum class There { No, Yes, Unknown };

    There there = There::Unknown;
    /** What it is when it is no regular file, or cannot be looked at as one. */
    dsd_path_type kind = DSD_PATH_TYPE_FILE;
    /** Zero-filled unless something is there. */
    dsd_file_mark_t mark = {};
};

FileLook look_at(const std::string& path);
bool same_look(const FileLook& a, const FileLook& b);

/** A file as one read found it. */
struct FileText {
    enum class State {
        Missing,
        Read,
        /** It is there, or may be, and cannot be read, or is too large. */
        Unreadable
    };

    State state = State::Unreadable;
    /** Why it is not read: an errno, 0 for none. */
    int error = 0;
    FileLook look;
    Json text;
    /** Tells one content from another; it guards against nobody. */
    std::uint64_t digest = 0;
};

/** No store that can be read is larger (split_rows()). */
constexpr std::int64_t kMostStoreBytes = std::int64_t{16} * 1024 * 1024;

/** @brief Reads the regular file at @p path, no link, whole; why it cannot be is in the log. One with more than @p most
 * bytes cannot be. */
FileText read_file(const std::string& path, std::int64_t most = kMostStoreBytes);

/** @brief read_file() for each of @p paths, in their order. */
std::vector<FileText> read_files(const std::vector<std::string>& paths);

std::uint64_t digest_of(const Json& text);

/** @brief Writes @p text to @p path, a new file for this user alone; why it cannot be is in the log. */
bool write_new_file(const std::string& path, const Json& text);

/** A private file beside the one it is to replace. It goes with this object unless it was put in place. */
class StagedFile {
  public:
    /** @brief Writes @p text for @p path and syncs it. written() says whether that worked; the log why not. */
    StagedFile(const std::string& path, const Json& text);
    ~StagedFile();
    StagedFile(StagedFile&& other) noexcept;
    StagedFile(const StagedFile&) = delete;
    StagedFile& operator=(const StagedFile&) = delete;
    StagedFile& operator=(StagedFile&&) = delete;

    bool
    written() const {
        return !m_name.empty();
    }

    enum class Arrival {
        No,
        Yes,
        /** Nobody can tell; then the file stays beside the other one. */
        Unknown
    };

    /** @brief Renames it over the file it was written for, with the lock between the programs held, and says whether it is
     * there. On Windows, where a file somebody has open cannot be replaced, tries again until @p deadline_ns. */
    Arrival replace(std::uint64_t deadline_ns);

    /** @brief The errno of what failed: the writing, or the last replace(). 0 when nothing did. */
    int
    cause() const {
        return m_error;
    }

    const std::string&
    path() const {
        return m_path;
    }

    /** @brief Renames it to the first free one of "<file>.unreadable-1" to 99, and returns the path of that; empty when
     * it could not. */
    std::string keep_aside();

  private:
    Arrival arrival() const;
    void remove();

    std::string m_path;
    std::string m_name;
    std::uint64_t m_digest;
    int m_error = 0;
};

/** The steps of a change, in their order. Lock, Locked, Done and Remove do nothing: the lock is about to be asked for,
 * was taken, a store is in place, imports are about to go, which has steps of its own (dsd_app_import_step). */
enum class FileStep { Stage, Write, Sync, Close, Lock, Locked, Read, Aside, Replace, SyncFolder, Done, Remove };

#ifdef DSD_NEO_TEST_HOOKS
enum class StepFate {
    Go,
    /** Not done, and it fails with the errno that the hook left. */
    Fail,
    /** Done, and reported as failed. */
    DoneButFails
};
/** Called before each step with the file it is about; a test can also end the program there. */
using StepHook = StepFate (*)(FileStep step, const char* path);
void step_hook_for_test(StepHook hook);
StepFate step_fate(FileStep step, const char* path);
#endif

/** @brief Does @p work, the step @p step, which returns whether it succeeded. */
template <typename Work>
bool
do_step(FileStep step, const std::string& path, const Work& work) {
#ifdef DSD_NEO_TEST_HOOKS
    const StepFate fate = step_fate(step, path.c_str());
    if (fate != StepFate::Go) {
        const int error = errno;
        if (fate == StepFate::DoneButFails) {
            (void)work();
        }
        errno = error;
        return false;
    }
#else
    (void)step;
    (void)path;
#endif
    return work();
}

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_FILES_H_ */
