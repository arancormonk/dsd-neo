// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a start of a scan list does beyond the session plan, for the desktop window and for a program without Qt:
 * it reads and copies an imported file of targets, and looks for the files that a list names.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_SCAN_START_H
#define DSD_NEO_APP_CONTROL_SCAN_START_H

#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <string>
#include <vector>

namespace dsd_library {

using dsd_session::Text;

/* ---- The file of a list ---- */

/**
 * @brief Writes the imported target file @p source to @p destination, in a folder that is there, each file that it
 * names as the same file seen from that folder, and checks the copy as the decoder reads it. A copy that leads to any
 * other file, through a link on the way or another spelling, cannot be used.
 * @return Why the copy cannot be used, for the log; empty when it can. What was written then is the caller's to remove.
 */
std::string copy_scan_file(const Text& source, const Text& destination);

/** @brief @p file as it is named from inside @p folder, with "/"; both absolute. By their texts alone: a link can make
 * it another file. The whole of @p file where no way leads there: on Windows, to another drive or share, or between one
 * and a path without any. */
std::string path_seen_from(const std::string& folder, const std::string& file);

/* ---- The targets ---- */

/** What a start asks of an imported file of targets. */
struct ScanFileTargets {
    std::vector<std::uint32_t> hz;
    std::vector<dsd_session::AnalogScanTarget> analog;
    /** Whether one is TETRA DMO. */
    bool tetra = false;
};

/** @brief Reads the targets of @p path, but none of the files that they name. @return None, or ReaderSaid, or
 * ScanFileGone when the reader says nothing. */
dsd_session::Message read_scan_file(const Text& path, ScanFileTargets* out);

/* ---- The files that a list names ---- */

/** @brief ScanSideFile when one of @p paths is no file that can be read; else None. */
dsd_session::Message scan_side_files_error(const std::vector<Text>& paths);

/** @brief ScanFallbackFiles when the talkgroup or the source-alias file of the list itself does not load; else None.
 * Empty for none. */
dsd_session::Message scan_fallback_error(const Text& group_csv, const Text& source_csv);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_SCAN_START_H */
