// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief How long the terminal waits for the library, which a test can make longer (dsd_app_library_wait_for_test()).
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WAIT_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WAIT_H_

namespace dsd_library {

/** @brief Milliseconds for one call: Library::kWaitMs. */
unsigned terminal_wait_ms();

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WAIT_H_ */
