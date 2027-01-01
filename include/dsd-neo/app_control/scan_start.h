// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a start of a scan list does beyond the session plan, for the desktop window and for a program without Qt:
 * it reads and copies an imported file of targets, and looks for the files that a list names. For a program without Qt
 * it also works the start out from the records of the library.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_SCAN_START_H
#define DSD_NEO_APP_CONTROL_SCAN_START_H

#include <cstdint>
#include <dsd-neo/app_control/library.h> // IWYU pragma: keep -- a list of UsedRecord needs it whole.
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <string>
#include <vector>

namespace dsd_session {
struct StartPrefs;
} // namespace dsd_session

namespace dsd_library {

struct Row;
struct StoredScanList;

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

/** @brief @p path from the root on, with "/", by its text alone: a link in it stays, and ".." takes the name before it
 * away (QFileInfo::absoluteFilePath()). As it is when there is no current folder. */
std::string absolute_path(const std::string& path);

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

/* ---- A list of the library ---- */

/** A file that a record names for a target. */
struct MeantFile {
    /** Its path in the text of the targets. */
    Text written;
    /** The same as the record has it, which can be seen from the current folder. */
    Text meant;
};

/** What a scan list starts with, before anything is written for it. */
struct ScanPlan {
    ScanPlan() = default;
    ScanPlan(ScanPlan&&) = default;
    ScanPlan(const ScanPlan&) = delete;
    ScanPlan& operator=(const ScanPlan&) = delete;
    ScanPlan& operator=(ScanPlan&&) = delete;
    /** Overwrites @c csv. */
    ~ScanPlan();

    /** Why it cannot start; None when it can, as far as its records and files tell: build_scan() comes next. Only @c
        list, the warnings and @c used are given with a refusal. */
    dsd_session::ScanNote refusal;
    /** They hold for a start that build_scan() does not refuse either. */
    std::vector<dsd_session::ScanNote> warnings;
    /** For build_scan(), on the app receiver when there is one. */
    dsd_session::ScanListInput list;
    /** The name of the file that the decoder is given, without ".csv". */
    Text file_stem;
    /** The text of that file, for a list with entries. It can hold keys: never show it. */
    std::string csv;
    /** The imported file of targets, for a list that runs from one. */
    Text targets_csv;
    Text first_freq_mhz;
    bool tetra = false;
    /** The saved systems and the decryption profiles that its entries use, those that are switched on. */
    std::vector<UsedRecord> used;
    /** What the decoder calls those profiles (ProfileInput::reference). */
    std::vector<Text> profile_references;
    /** Every file that @c csv names. Its text can lead the decoder to another one than the record, as a folder called
        "$NAME" does: whoever writes @c csv compares what the decoder would open with what was meant. */
    std::vector<MeantFile> files;
    /** Who the targets in @c csv are, in the order of its rows: each by its name, its frequency or its place. */
    std::vector<Text> targets;
};

/**
 * @brief Works out the start of the scan list @p uid, read as @p list, from the records of the library: @p systems and
 * @p profiles, whole. It opens and reads the files that the list names, and writes none.
 *
 * It refuses what the desktop window refuses, in the same order and with the same sentences, and names the entry that
 * is refused also where the window does not: by its name, its frequency or its place in the list. An entry whose saved
 * system is avoided is scanned like any other. An imported file counts only with a record that says that it has
 * targets.
 */
ScanPlan plan_scan(const StoredScanList& list, const Text& uid, const std::vector<Row>& systems,
                   const std::vector<Row>& profiles, const dsd_session::StartPrefs& prefs);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_SCAN_START_H */
