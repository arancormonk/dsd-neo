// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Keeping a data folder this library's alone while something in it is removed.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_PAIRING_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_PAIRING_H_

#include <cstdint>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <string>

namespace dsd_library {

/** @brief Whether @p data_dir is that of the library in @p config_dir alone now, and stays so until @p lock is given
 * back. It does not wait. To be taken before the lock between the programs, never after it. */
bool hold_folder(const std::string& data_dir, const std::string& config_dir, dsd_file_lock** lock);

/** Keeps a data folder's note as it is while the first library is made, and writes that into it. To be made before the
 * lock between the programs is taken. */
class FolderMaker {
  public:
    /** @brief Takes the lock of the folder, which is made if it is missing. */
    FolderMaker(const std::string& data_dir, const std::string& config_dir, std::uint64_t wait_ns);
    ~FolderMaker();
    FolderMaker(const FolderMaker&) = delete;
    FolderMaker& operator=(const FolderMaker&) = delete;

    /** @brief Untold without the lock. */
    FolderBefore before() const;

    /** @brief Why not, for FolderBefore::Untold. */
    const Obstacle&
    obstacle() const {
        return m_obstacle;
    }

    /** @brief Notes that the library with the mark @p mark is about to get its place in the config folder, but where old
     * lists were not brought: in the folder that this was made for, not in another one at its path. Whoever reads that
     * after a stop looks whether it did. @return Why not, and then no library is made. */
    Obstacle note(const Json& mark) const;

    /** @brief It has its place: notes that the folder is used with it. Until that is written each reader finds it out. */
    void made() const;

  private:
    std::string m_data_dir;
    std::string m_config_dir;
    std::uint64_t m_wait_ns;
    Obstacle m_obstacle;
    dsd_file_object_t m_object = {};
    dsd_file_lock* m_lock = nullptr;
};

#ifdef DSD_NEO_TEST_HOOKS
/** @brief As if the program had just been started. */
void pair_forget_for_test();
#endif

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_PAIRING_H_ */
