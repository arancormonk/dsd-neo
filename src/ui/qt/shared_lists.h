// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's side of the library that the programs share (<dsd-neo/app_control/library.h>): what its models
 * show of it and save into it, and their records with Qt's types.
 *
 * Only when the window works on the library (dsd_library::source()). On its own lists the models go through json_store.h,
 * and nothing here is asked.
 *
 * A model's row has the library's record it was made from, and hands it to a form as "opened", which the form hands back
 * with what it saves. So a save says which fields the user changed, whatever another program saved meanwhile. QML can do
 * nothing with that value but hand it on. Like the models' rows it can hold a key: it is never shown or logged.
 *
 * All of it is for the window's thread. A save waits for the lock between the programs for Library::kWaitMs at most.
 */
#ifndef DSD_NEO_SRC_UI_QT_SHARED_LISTS_H_
#define DSD_NEO_SRC_UI_QT_SHARED_LISTS_H_

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject> // IWYU pragma: keep -- QPointer asks for the whole type.
#include <QPointer>
#include <QString>
#include <QVariantMap>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.
#include <vector>

namespace dsd_qt {

/** A record of the library as it was read. */
using SharedRow = std::shared_ptr<const dsd_library::Row>;

/** What an add tried of which nobody can tell whether it is saved, for a form that saves once more. */
struct TriedAdd {
    std::vector<dsd_library::Row> drafts;
    std::vector<dsd_library::PickedFile> files;
};

/** An edit that nobody can tell the end of, for a form that saves the same record once more. */
struct TriedEdit {
    /** The record that it began with; gone once no form and no model has it. */
    std::weak_ptr<const dsd_library::Row> opened;
    /** With the fields alone that were to become others. */
    dsd_library::Row draft;
};

/** The library of this process. What is shown is read by another one than saves go through, so a save never makes what is
 * shown look new: whether the screen is old has one answer. */
class SharedLists {
  public:
    /** @brief Null when the window works on its own lists. Without lists of either kind (DSD_APP_LISTS_NONE) it is there,
     * shows nothing and refuses every save. */
    static SharedLists* instance();

    /** What the models show, as it was read last. */
    const dsd_library::Library&
    shown() const {
        return m_shown;
    }

    /** What saves and everything else that changes the library go through. */
    dsd_library::Library&
    saves() {
        return m_saves;
    }

    /** @brief The record with the id @p uid as the last save through saves() left it or read it; null for none. */
    SharedRow saved(dsd_library::Store store, const QString& uid) const;

    /** @brief Calls @p tell after each readAgain(), while @p owner lives. */
    void whenRead(QObject* owner, std::function<void()> tell);

    /** @brief Reads what is shown again and has every model take it over. While another program has the lock nothing new
     * is known, and the models stay as they are. */
    void readAgain();

    /**
     * @brief Adds the new records @p drafts of @p store with the files @p files, all or none.
     *
     * After an answer that nobody knows @p tried has what was tried. With @p again and the same ids that is said again as
     * it was tried: the library knows it when it is there, whoever changed it since, and one of several that somebody
     * removed since is added once more. Another library is an answer: nothing goes into that. What @p drafts have
     * otherwise is then
     * an edit of what was tried, in one write, and another program's changes stay. An edit that cannot go in is told; the
     * records are there then all the same.
     */
    dsd_library::Saved add(dsd_library::Store store, const std::vector<dsd_library::Row>& drafts,
                           const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check,
                           bool again, TriedAdd* tried);

    /**
     * @brief Saves what differs in @p edited from @p was, which is the record @p opened with Qt's types
     * (changed_members()).
     *
     * After an answer that nobody knows @p tried has what was tried. The next edit of the same @p opened then also says
     * each of those fields, as @p edited has it by now, and what is stored exactly as it was tried is the user's own: the
     * edit begins with that, and it is no other program's change.
     */
    dsd_library::Saved edit(dsd_library::Store store, const SharedRow& opened, const QJsonObject& was,
                            const QJsonObject& edited, const std::vector<dsd_library::PickedFile>& files,
                            const dsd_library::Library::Check& check, std::vector<TriedEdit>* tried);

    /** @brief Whether the records of @p store could not be read, so that what is shown of them is none of them. So it is
     * when another program had the lock as the window started. */
    bool
    isUnread(dsd_library::Store store) const {
        return m_shown.state(store) == dsd_library::StoredRows::State::CannotRead;
    }

    /** @brief readAgain() if isUnread(): before a change of @p store that does not begin with a record that was shown. */
    void readIfUnread(dsd_library::Store store);

  private:
    SharedLists();
    /** Adds those of @p tried that are not there: another program can have removed some of them since. */
    dsd_library::Saved addMissing(dsd_library::Store store, const TriedAdd& tried);
    dsd_library::Saved editTried(dsd_library::Store store, const std::vector<dsd_library::Row>& drafts,
                                 const std::vector<dsd_library::PickedFile>& files, TriedAdd* tried);

    struct Reader {
        QPointer<QObject> owner;
        std::function<void()> tell;
    };

    dsd_library::Library m_shown;
    dsd_library::Library m_saves;
    QList<Reader> m_readers;
};

/** @brief The @p rows of @p store, which are records and not the settings, one object for each in their order, as Qt reads
 * what the window would write. A field that Qt cannot read is left out, and a save, which has only what an edit changed,
 * leaves it as it is. */
QJsonArray shared_objects(dsd_library::Store store, const std::vector<dsd_library::Row>& rows);

/** @brief Puts the fields of @p record, no settings, into @p fields as the library keeps them.
 * @return False for a record that is larger than a store can be. Nothing of it is to be saved then. */
bool shared_fields(dsd_library::Store store, const QJsonObject& record, dsd_library::Fields* fields);

/**
 * @brief shared_fields() of @p changed, what an edit of the record @p opened changes (changed_members()).
 * @return Ok; CannotRead when one of them has a value in @p opened that Qt cannot read (shared_objects()), so that the
 * user did not see what would be written over; or Failed for what is larger than a store can be, which the log says.
 */
dsd_library::Status shared_changes(dsd_library::Store store, const dsd_library::Row& opened, const QJsonObject& changed,
                                   dsd_library::Fields* fields);

/** @brief @p opened with the last edit of it in @p tried; @p opened itself when there is none. */
SharedRow as_tried(const SharedRow& opened, const std::vector<TriedEdit>& tried);

/** @brief Whether the terminal program made the saved system @p row; false for null. */
bool added_by_terminal(const SharedRow& row);

/** @brief The members of @p to that @p from does not have like that: what an edit changed. */
QJsonObject changed_members(const QJsonObject& from, const QJsonObject& to);

/** @brief Takes "opened" out of the form's @p edit; null when it has none. */
SharedRow take_opened(QVariantMap* edit);

/**
 * @brief Takes "pickedFiles" out of the form's @p edit: for a field of the record the file that was picked for it, with
 * its "path" and its "mark" (file_mark_text()). One that the record names otherwise by now is left out.
 */
std::vector<dsd_library::PickedFile> take_picked(QVariantMap* edit);

/** @brief The marks of a file and of its import record as a text: to compare, and for picked_file(). */
QString file_mark_text(const dsd_file_mark_t& file, const dsd_file_mark_t& record);

/** @brief The file at @p path as it was when file_mark_text() gave @p mark, picked for the field @p key. With a mark that is
 * none it is no file, and a save that needs it is refused. */
dsd_library::PickedFile picked_file(const QString& path, const QString& mark, const QString& key = QString());

/**
 * @brief What became of a save, for a form, which finds it beside the plain yes or no of the save itself:
 *
 *     ok         it is saved
 *     uncertain  the system reported an error, and nobody can tell whether it is saved. Nothing that was made for it may
 *                be removed
 *     text       the sentence for the user; empty when it is saved
 *     uid        the record
 *     reason     "clash", "deleted", "other-library", "in-use" or empty, for what a form can offer to do about it
 *     users      for "in-use" of a saved system: the scan lists that need it, each with "uid" and "name"
 *
 * @param name What the user calls the record (dsd_library::library_said()).
 */
QVariantMap shared_answer(const dsd_library::Saved& saved, const QString& name = QString());

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_LISTS_H_ */
