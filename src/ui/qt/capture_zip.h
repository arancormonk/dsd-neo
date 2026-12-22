// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The most bytes a ZIP of an I/Q capture can take (issue #940), so Save refuses one that would need Zip64.
 *
 * RecordingExport.kt writes the ZIP: every entry DEFLATED at level 0 (stored blocks, 5 header bytes each) with a data
 * descriptor, then the central directory and the end record. ZipOutputStream writes Zip64 records once an entry or the
 * archive reaches 0xFFFFFFFF bytes, which some unzip tools cannot read, so a capture is saved only while this bound
 * stays below that, and the Kotlin writer stops a capture ZIP the moment its output would reach it anyway.
 *
 * The stored-block count is twice what zlib's level-0 encoder needs: it holds every block but the last at 32 KiB or
 * more (32,506 bytes in older zlib), and Z_FINISH may add one short tail block. Measured with RecordingExport's
 * settings: 5 bytes per 32,768.
 */

#ifndef DSD_NEO_SRC_UI_QT_CAPTURE_ZIP_H_
#define DSD_NEO_SRC_UI_QT_CAPTURE_ZIP_H_

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <QtGlobal>

namespace dsd_qt {

/** The first ZIP size ZipOutputStream writes Zip64 records for: no capture ZIP may reach it. */
constexpr qint64 kCaptureZipLimitBytes = 0xFFFFFFFFLL;

namespace capture_zip_detail {
constexpr qint64 kLocalHeaderBytes = 30;
constexpr qint64 kCentralHeaderBytes = 46;
constexpr qint64 kDescriptorBytes = 16;
constexpr qint64 kEndRecordBytes = 22;
/* An extended timestamp field (4 + 1 + 3 x 4 bytes), which ZipOutputStream adds for a time outside the DOS range;
   counted in both headers whether or not it is written. */
constexpr qint64 kExtraBytes = 17;
constexpr qint64 kStoredBlockBytes = 16384;
constexpr qint64 kStoredBlockHeaderBytes = 5;
/* Above this an entry is past any ZIP this bound could allow; the sum stays far from overflow. */
constexpr qint64 kLargestEntryBytes = qint64{1} << 48;
} // namespace capture_zip_detail

/**
 * @brief The most bytes a ZIP of entries named @p names (UTF-8 in the archive) holding @p sizes bytes takes, as
 * RecordingExport writes it: local headers, every entry's data and stored-block headers, data descriptors, the central
 * directory and the end record. -1 when the lists differ in length or a size is negative.
 */
inline qint64
capture_zip_bytes(const QStringList& names, const QList<qint64>& sizes) {
    using namespace capture_zip_detail;
    if (names.size() != sizes.size()) {
        return -1;
    }
    qint64 total = kEndRecordBytes;
    for (qsizetype i = 0; i < names.size(); ++i) {
        const qint64 size = sizes.at(i);
        if (size < 0) {
            return -1;
        }
        if (size > kLargestEntryBytes) {
            return kLargestEntryBytes;
        }
        const qint64 name = names.at(i).toUtf8().size();
        // Every started block, and one more for the tail Z_FINISH may write (an empty entry still has one block).
        const qint64 blocks = (size + kStoredBlockBytes - 1) / kStoredBlockBytes + 1;
        total += kLocalHeaderBytes + kCentralHeaderBytes + 2 * (name + kExtraBytes) + kDescriptorBytes + size
                 + blocks * kStoredBlockHeaderBytes;
    }
    return total;
}

/** @brief Whether a ZIP of @p names holding @p sizes stays below kCaptureZipLimitBytes (no Zip64). */
inline bool
capture_zip_fits(const QStringList& names, const QList<qint64>& sizes) {
    const qint64 bytes = capture_zip_bytes(names, sizes);
    return bytes >= 0 && bytes < kCaptureZipLimitBytes;
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CAPTURE_ZIP_H_ */
