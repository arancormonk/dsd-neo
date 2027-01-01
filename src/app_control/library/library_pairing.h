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

#include <dsd-neo/platform/file_lock.h>
#include <string>

namespace dsd_library {

/** @brief Whether @p data_dir is that of the library in @p config_dir alone now, and stays so until @p lock is given
 * back. It does not wait. To be taken before the lock between the programs, never after it. */
bool hold_folder(const std::string& data_dir, const std::string& config_dir, dsd_file_lock** lock);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief As if the program had just been started. */
void pair_forget_for_test();
#endif

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_PAIRING_H_ */
