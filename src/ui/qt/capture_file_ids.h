// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The device and inode of an I/Q capture's file (issue #940), which tell it from a file put in its place with
 * the same size and modification time.
 *
 * The capture store reads them when it inspects a pair, Save and Share carry them to the platform, and every later
 * check compares with them. A file rewritten in place, keeping its size and time, and restored before its last check
 * keeps both, and is not told apart: no content is hashed.
 */

#ifndef DSD_NEO_SRC_UI_QT_CAPTURE_FILE_IDS_H_
#define DSD_NEO_SRC_UI_QT_CAPTURE_FILE_IDS_H_

#include <QByteArray>
#include <QString>
#include <QtGlobal>
#include <dsd-neo/platform/file_compat.h>
#include "platform_path.h"

namespace dsd_qt {

/** A file's device and inode, as stat() gives them. */
struct CaptureFileIds {
    qint64 device = 0;
    qint64 inode = 0;
};

/**
 * @brief @p path's device and inode: 0, or -1 when it cannot be read. Where the platform reports no file index (native
 * Windows: st_ino is 0 and st_dev is the drive), both are 0, so the identity is the size and time alone.
 */
inline int
capture_file_ids(const QString& path, CaptureFileIds* out) {
    *out = CaptureFileIds{};
    dsd_stat_t st{};
    if (dsd_stat_path(platform_path(path).constData(), &st) != 0) {
        return -1;
    }
    if (st.st_ino == 0) {
        return 0; // no file index: nothing more to tell a file by than its size and time
    }
    out->device = static_cast<qint64>(st.st_dev);
    out->inode = static_cast<qint64>(st.st_ino);
    return 0;
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CAPTURE_FILE_IDS_H_ */
