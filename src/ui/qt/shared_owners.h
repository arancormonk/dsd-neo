// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the window removes by itself from its data folder, asked of the library that the programs share
 * (<dsd-neo/app_control/library_owners.h>): nothing goes while it is not known who owns it, and no program saves while
 * one thing goes.
 */
#ifndef DSD_NEO_SRC_UI_QT_SHARED_OWNERS_H_
#define DSD_NEO_SRC_UI_QT_SHARED_OWNERS_H_

#include <QString>
#include <cstdint>
#include <dsd-neo/app_control/library_owners.h>
#include <functional>
#include <memory>

namespace dsd_library {
class Library;
} // namespace dsd_library

namespace dsd_qt {

class RecordingLimitOwner;

/**
 * For one pass on the window's thread over what no record that is shown owns. Made before it is worked out what goes.
 *
 * On the window's own lists it says yes to all: who cleans up has asked what there is to ask then.
 */
class SharedOwners {
  public:
    SharedOwners() : SharedOwners(false) {}

    /** @brief For what goes with a system that this window has just removed: by the records as that removal left them,
     * which is more than what is shown. */
    static SharedOwners
    afterRemoval() {
        return SharedOwners(true);
    }

    /** @brief Whether all who can own something are among the records that it goes by. */
    bool
    certain() const {
        return m_certain;
    }

    /** @brief Runs @p removal, which removes what belonged to the saved system @p uid, while no program can save.
     * @return False when that cannot be had, somebody saved since this was made, or the system is there after all. Nothing
     * was removed then, and nothing more is to be. */
    bool remove(const QString& uid, const std::function<void()>& removal) const;

  private:
    explicit SharedOwners(bool saved);

    const dsd_library::Library* m_library = nullptr; /* null on the window's own lists */
    dsd_library::Pairing m_data;
    std::uint64_t m_seen = 0;
    bool m_certain = true;
};

/**
 * @brief Before a pass over what no saved system of the window's own lists owns: false while a copy of them is kept that
 * could not be read whole (`saved_systems.json.unreadable-N`), for what was in it may own something.
 *
 * Only a program that asks for the library (dsd_library::has_asked()) looks for one. True on the library, which notes
 * itself what was lost.
 */
bool own_systems_are_complete();

/** @brief The library's word on what its systems play, and on the recordings' storage limit, for one thread: for
 * RecordingStore::setLimitOwner() and for the copies of replays. Null on the window's own lists. */
std::unique_ptr<RecordingLimitOwner> shared_recording_limit();

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_OWNERS_H_ */
