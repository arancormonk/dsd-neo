// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A staged file about to be moved into the library, noted so that a move can be checked afterwards: a network
 * folder can report one that happened as failed.
 */

#ifndef DSD_NEO_SRC_UI_QT_STAGED_FILE_H_
#define DSD_NEO_SRC_UI_QT_STAGED_FILE_H_

#include <QByteArray>
#include <QString>
#include <cerrno>
#include <dsd-neo/platform/file_compat.h>

namespace dsd_qt {

/** Whether @p path itself, no link, is still the file @p mark is of, with the size and time it had. */
inline bool
is_file_at(const QByteArray& path, const dsd_file_mark_t& mark) {
    dsd_file_mark_t now{};
    return dsd_path_file_mark(path.constData(), &now) == 0 && dsd_file_mark_same(&now, &mark) != 0;
}

class StagedFile {
  public:
    explicit StagedFile(const QString& path) : m_path(path.toUtf8()) {
        m_known = dsd_path_file_mark(m_path.constData(), &m_mark) == 0;
    }

    /** What was staged, to know the file by once it was moved (is_file_at()). */
    const dsd_file_mark_t&
    mark() const {
        return m_mark;
    }

    /** Whether the staged file could be looked at. */
    bool
    known() const {
        return m_known;
    }

    /** Whether @p path names the staged file, with the size and time it was staged with. */
    bool
    isAt(const QString& path) const {
        return isAt(path.toUtf8());
    }

    /** Whether the staged file is still under its own name, so that no rename of it happened. */
    bool
    stayed() const {
        return isAt(m_path);
    }

    /** Move it to @p path, where nothing may be (dsd_rename_noreplace()). False with errno set when it is not there, or
        when it could not be looked at before, since no outcome could be told then. */
    bool
    moveToNew(const QString& path) const {
        if (!m_known) {
            errno = EIO;
            return false;
        }
        const QByteArray to = path.toUtf8();
        int sourceLeft = 0;
        if (dsd_rename_noreplace(m_path.constData(), to.constData(), &sourceLeft) == 0) {
            return true;
        }
        const int error = errno;
        const bool there = isAt(to);
        errno = error;
        return there;
    }

  private:
    bool
    isAt(const QByteArray& path) const {
        return m_known && is_file_at(path, m_mark);
    }

    QByteArray m_path;
    dsd_file_mark_t m_mark{};
    bool m_known = false;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_STAGED_FILE_H_ */
