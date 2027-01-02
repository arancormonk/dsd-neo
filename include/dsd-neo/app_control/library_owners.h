// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether the library (<dsd-neo/app_control/library.h>) knows all who own something, for whoever removes what
 * nobody here names: a recording over the limit, a replay copy, the talkgroups of a system, a file.
 *
 * A system that is missing in a damaged or lost store is no deleted one. So a cleaner asks Library::owners() before it
 * works out what goes, and Library::owners_hold() right before each removal:
 *
 *     data = pair_folder(data_dir, config_dir);                       at the start of each pass
 *     if (library.owners(data, use) != Owners::Certain) return;
 *     const std::uint64_t seen = library.revision();                  then what goes, by the rows
 *     if (library.owners_hold(data, use, seen, &lock)) ...            one removal, then lock.release()
 *
 * That is for what lies outside of the library. Its own changes ask by themselves. On old lists
 * (dsd_app_library_source()) nobody asks this.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_OWNERS_H
#define DSD_NEO_APP_CONTROL_LIBRARY_OWNERS_H

#include <cstdint>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <memory>
#include <string>
#include <vector>

namespace dsd_library {

/** What is to be removed, which says who can own it. */
enum class OwnerUse {
    /** Recordings, replay copies, heard talkgroups: owned by saved systems, scan lists and the settings. */
    SystemsAndSettings,
    /** A file that records name: by decryption profiles too. */
    FileReferences
};

/** Whether everybody who can own something is in the lists. When more than one holds, the first in this order. */
enum class Owners {
    Certain,
    /** The lists were not read just now, or one of the stores cannot be read: another time it may be known. */
    NotNow,
    /** Nobody keeps another program from saving meanwhile: no lock between the programs, or no slot. */
    NoLock,
    /** The data folder is not this library's alone (Pairing). */
    OtherFolder,
    /** Something of the lists was lost (Library::damage()). */
    Lost
};

/** Whose the data folder is, that with the recordings, the heard talkgroups and the replay copies. */
struct Pairing {
    enum class Is {
        Ours,
        /** Libraries in other config folders too, @c others, at least one: nobody cleans up there, from either side. */
        Several,
        /** Nobody's: its old lists were left as they are, for there was a library already. */
        NotBrought,
        /** It cannot be told, or not be noted. Nothing is cleaned up in this run. */
        Untold
    };

    Is is = Is::Untold;
    std::vector<std::string> others;
    std::string data_dir;
    /** Which folder that was: another drive can come to its path. Zero-filled for none. */
    dsd_file_object_t object = {};
};

/** Whether the caller of pair_folder() has loaded the library. Only then it is noted that old lists in the data folder
 * were not brought into it; else, with such lists and no note, it is Untold. */
enum class WasLoaded { No, Yes };

/** How long the answer may take when another program is writing it down. */
constexpr std::uint64_t kPairingWaitNs = 1000000000;

/**
 * @brief Whose @p data_dir is, for the library in @p config_dir, which has to be there.
 *
 * The first call of a program for a data folder notes there that this library has its lists in it. Every later one only
 * looks, so it can be asked as often as somebody likes, and is never better than the first: what could not be told then
 * is not told in this run, and when the user has given the folder to other lists this library stays one of several.
 * What could not be noted is tried again each time, for the other programs.
 */
Pairing pair_folder(const std::string& data_dir, const std::string& config_dir, WasLoaded loaded = WasLoaded::No,
                    std::uint64_t wait_ns = kPairingWaitNs);

/** @brief The user says that the lists in @p config_dir are those that count for the data folder of @p shown, as it was
 * shown to them. Somebody who has come there meanwhile is not put out, nor is another folder taken that is there by now:
 * then the answer says how it is, for the user to be asked again. */
Pairing take_folder(const Pairing& shown, const std::string& config_dir);

/** What folder_before() tells. */
enum class FolderBefore {
    /** Nobody's yet, or this config folder's: what is in it can be brought along. */
    Free,
    /** Another config folder is noted: its library has what was there. */
    Others,
    /** Its old lists were left as they are, for a library that was there already. */
    NotBrought,
    /** It cannot be told now. */
    Untold
};

/** @brief Whose @p data_dir is, for one who is to make the first library in @p config_dir, by a look without the lock:
 * nothing is noted or made, unlike with pair_folder(). */
FolderBefore folder_before(const std::string& data_dir, const std::string& config_dir);

/** Gives a lock back, for std::unique_ptr. */
struct LockRelease {
    void
    operator()(dsd_file_lock* lock) const {
        dsd_file_lock_release(lock);
    }
};

/** What keeps other programs from saving, and from using the data folder with other lists, for one removal. */
class OwnersLock {
  public:
    OwnersLock() = default;

    OwnersLock(dsd_file_lock* folder, dsd_file_lock* library) : m_folder(folder), m_library(library) {}

    void
    release() {
        m_library.reset();
        m_folder.reset();
    }

  private:
    /* In the order in which they are taken. */
    std::unique_ptr<dsd_file_lock, LockRelease> m_folder;
    std::unique_ptr<dsd_file_lock, LockRelease> m_library;
};

/** What was lost of the lists. Two are equal when nothing of it is another one by now: the library, what is noted, and
 * what is wrong with each store. */
struct Damage {
    enum class Why {
        /** The store is damaged, or was when somebody saved over it. */
        Damaged,
        /** The store is not there, or was not when somebody saved it. */
        Gone,
        /** The lists were gone, and empty ones took their place. */
        BeganEmpty,
        /** The window's old store was damaged when it was brought here. */
        OldStore,
        /** There was an earlier copy of an unreadable store beside the window's old one. */
        KeptBefore,
        /** The window's settings were damaged and mended when they were brought here. */
        SettingsMended,
        /** A record had an id that is none, or that another one has, and got a new one. */
        OtherId,
        /** What was noted of all this cannot be read. */
        Unknown
    };

    struct One {
        Store store = Store::Systems;
        Why why = Why::Damaged;
        /** The name under which the file as it was is kept; empty for none. */
        std::string kept;
        /** Which loss it is: another text for each. Once somebody has saved over the store it has another one, so
         * the same loss can be told twice, and none is taken for one before it. */
        std::string which;
    };

    std::vector<One> all;
    /** The library, and what was noted and stored in it when this was read. */
    std::string mark;
    std::string content;
    /** Going on leaves the recordings without a storage limit: that was lost, or may have been, and no valid one is
     * there. */
    bool unsets_limit = false;

    bool
    empty() const {
        return all.empty();
    }

    /** @brief Whether the settings are among it, or may be: then no limit of the recordings is set any more. */
    bool has_settings() const;
};

bool operator==(const Damage& a, const Damage& b);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_OWNERS_H */
