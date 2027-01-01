// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The settings of the library that the programs share, for AppPrefs (app_prefs.h), which has the window's own in
 * a file.
 *
 * Only when the window works on the library (shared_lists.h). A value has the form that it has in the window's file:
 * the receiver and the pins are JSON in a text, the companions a list. Values can be keys or names of accounts: none is
 * logged, and a refusal has the other program's value only where the library says that it may be shown.
 */
#ifndef DSD_NEO_SRC_UI_QT_SHARED_SETTINGS_H_
#define DSD_NEO_SRC_UI_QT_SHARED_SETTINGS_H_

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <memory>

#include "shared_lists.h"

class QObject;

namespace dsd_qt {

/** @brief The library's settings, a @p row of them, as Qt reads what the window would write. */
QJsonObject settings_object(const dsd_library::Row& row);

class SharedSettings {
  public:
    SharedSettings();

    /** @brief Whether the window works on the library. If not, nothing else here is asked. */
    bool
    used() const {
        return m_lists != nullptr;
    }

    /** @brief Calls @p tell with the settings that are others, by their keys, after the lists were read again, while
     * @p owner lives. */
    void whenRead(QObject* owner, const std::function<void(const QStringList& changed)>& tell);

    QVariant value(const QString& key, const QVariant& otherwise) const;
    bool contains(const QString& key) const;

    /**
     * @brief Saves @p values, by their keys, in one save, as a choice over the settings of @p form.
     *
     * What another program changed meanwhile comes along. Each of @p values is said, also one that is shown so.
     * @param form One of open() from when the user began; null for the settings as they are shown.
     * @param others Receives the keys of the settings that are others now, but for @p values that are saved.
     * @param insists All of them are to be stored as they are said here, or none is: another value is a clash.
     * @return shared_answer(); when another program changed one too, also "key" and, where it may be shown, "now".
     */
    QVariantMap save(const QVariantMap& values, QStringList* others, const OpenedRecord& form = nullptr,
                     bool insists = false);

    /** @brief What a form begins with; null while the settings are not known. */
    OpenedRecord open() const;

    /** @brief What is chosen over now, for save() after settle() has read other settings. */
    const OpenedRecord&
    current() const {
        return m_form;
    }

    /** @brief Whether nobody can tell yet what became of the last save. Then a value that is shown may not be what is
     * stored, and choosing it is a choice. */
    bool
    isOpen() const {
        return used() && m_lists->isOpen(dsd_library::Store::Settings);
    }

    /** @brief Finds out what became of an open save, and shows what is stored (SharedLists::settle()): before a change is
     * worked out on what is shown. @return Empty, or as save() refuses a change while that cannot be told. */
    QVariantMap settle();

    /** @brief Notes what was started last, all three together. @return save() */
    QVariantMap rememberStarted(const QString& kind, const QString& uid, const QStringList& companions,
                                QStringList* others);

    /** @brief Whether they were read once. They stay as they were read last when they cannot be read again; before that
     * every value is the default, and nobody's choice. */
    bool
    isKnown() const {
        return opened_row(m_form) != nullptr;
    }

    /** @brief Reads them if they were not read. */
    void
    readIfUnknown() {
        if (used() && !isKnown()) {
            (void)hasRead();
        }
    }

  private:
    /** What @p saved made of them, with the keys of those that are others now. */
    QVariantMap taken(const dsd_library::Saved& saved, const QVariantMap& wanted, QStringList* others);
    QStringList show(const SharedRow& row);
    QStringList showRead();
    dsd_library::Saved ifWhole(const std::function<dsd_library::Saved(const dsd_library::Library::Check& check)>& call);
    /** Whether there is something that an edit can begin with; reads again when there is not. */
    bool hasRead();

    SharedLists* m_lists;
    OpenedRecord m_form; // as they were read last; without a record before that
    QJsonObject m_values;
    bool m_current = false; // whether the last reading gave them
    bool m_reading = false;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_SETTINGS_H_ */
