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
 * A model's row has the library's record it was made from. Each form that opens gets an OpenedRecord of its own from it, as
 * "opened", which it hands back with what it saves. So a save says which fields the user changed, whatever another program
 * saved meanwhile. QML can do nothing with that value but hand it on. Like the models' rows it can hold a key: it is never
 * shown or logged.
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
#include <QtGlobal>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <string>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.
#include <vector>

namespace dsd_qt {

/** A record of the library as it was read. */
using SharedRow = std::shared_ptr<const dsd_library::Row>;

/** What a form of the window begins with. Nobody else has the same one: what became of its saves is for that form alone. */
struct Opened {
    /** The records as it opened them, with what it has saved since; none for a form of new ones that are not saved. */
    std::vector<SharedRow> rows;
    /** The one that it opened, as it was then, whatever it has saved since: a start of what was given with it goes by this. */
    SharedRow first;
    /** The library that it tried to add to; empty before that. */
    std::string mark;
};

using OpenedRecord = std::shared_ptr<Opened>;

/** @brief What a form begins with that opens @p row; null is for a form of a new record. */
OpenedRecord open_record(const SharedRow& row);
/** @brief The record of @p form as it opened it, with what it has saved since; null for none. */
SharedRow opened_row(const OpenedRecord& form);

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

    /** What is saved, as the last change left it or read it. */
    const dsd_library::Library&
    saves() const {
        return m_saves;
    }

    /** @brief The record with the id @p uid in saves(); null for none. */
    SharedRow saved(dsd_library::Store store, const QString& uid) const;

    /** @brief Calls @p tell after each readAgain(), while @p owner lives. */
    void whenRead(QObject* owner, std::function<void()> tell);

    /** @brief Reads what is shown again and has every model take it over. While another program has the lock nothing new
     * is known, and the models stay as they are: lookAgain() tries again then. */
    void readAgain();

    /**
     * @brief Reads again whether the record that @p form was opened with is there, in the library that it is from, for a form
     * that is to show it as it is now. What is shown is that then.
     * @return Ok, or why not: Busy, CannotRead, Deleted, OtherLibrary.
     */
    dsd_library::Status lookFor(dsd_library::Store store, const OpenedRecord& form);

    /** @brief readAgain() when the library has become another one since, or could not be had then. Costs six looks at a
     * file; with @p content it is read in any case. */
    void lookAgain(bool content);

    /* A save of which the system says that it failed, and nobody can tell whether that is so, is read at once, and the
     * answer is a plain one then: what is stored says it. A store is replaced as a whole, so one thing in it that is as it
     * was tried, and was another one before, tells that all of it arrived. Only when it cannot be read either the answer is
     * MaybeSaved. Then the save stays open, one for each store, and nothing else goes into that store before settle(). */

    /** @brief Whether nobody can tell yet what became of the last save in @p store. */
    bool
    isOpen(dsd_library::Store store) const {
        return m_open[static_cast<std::size_t>(store)] != nullptr;
    }

    /**
     * @brief Finds out what became of an open save in @p store: to be called before anything of a change is worked out.
     *
     * When it arrived, the form that tried it has it in Opened::rows from then on, and what it saves next is an edit of
     * that. When it did not, the form has what it had. The models show what was read (whenRead()), so their rows can be
     * others after this.
     * @return False while it cannot be read: then the change is refused, as Busy.
     */
    bool settle(dsd_library::Store store);

    /**
     * @brief Adds the new records @p drafts of the form @p form with the files @p files, all or none.
     *
     * Those that the form has saved by now are edited instead: with what @p drafts have otherwise than they were saved. An
     * edit that cannot go in is told, and the others are in then all the same. After Ok the form has all of them, of
     * which another program can have removed some: saves() says it.
     */
    dsd_library::Saved add(dsd_library::Store store, const OpenedRecord& form, std::vector<dsd_library::Row> drafts,
                           const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check);

    /** @brief Saves what differs in @p edited from @p was, which is the record of @p form with Qt's types
     * (changed_members()). After Ok the form has that too.
     * @param insists As for Library::save(), and @p seen. */
    dsd_library::Saved edit(dsd_library::Store store, const OpenedRecord& form, const QJsonObject& was,
                            const QJsonObject& edited, const std::vector<dsd_library::PickedFile>& files,
                            const dsd_library::Library::Check& check, bool insists = false,
                            const SharedRow& seen = nullptr);

    /** @brief Who saves profiles makes files for them, and gives Library::remove_made_files() and remove_left_key_files()
     * here: they need all that reads imports, which nobody else who has these lists does. */
    void
    setRemovesKeyFiles(dsd_library::Saved (dsd_library::Library::*made)(const dsd_library::Row& removed),
                       dsd_library::Saved (dsd_library::Library::*left)()) {
        m_removesMade = made;
        m_removesLeft = left;
    }

    /** @brief Whether the last save was uncertain at first, whatever came of it. */
    bool
    wasUncertain() const {
        return m_wasUncertain;
    }

    /** @brief Library::remove_left_key_files(), once for a run of this program, and again when files of a profile could not
     * go with it. Until that was done it is for each reading of the lists. */
    void removeLeftKeyFiles();

    /** @brief Library::may_change(), or NotShared where nothing is saved. A refusal for want of a slot is asked anew. */
    dsd_library::Status canChange();

    /** @brief Library::remove(). The key files that were made for a profile go with it (Library::remove_made_files()). So they
     * do after an uncertain save that turned out not to be in: a session can use them, which began while it was. After any
     * other refusal of a save they are for who made them (wasUncertain()). */
    dsd_library::Saved remove(dsd_library::Store store, const dsd_library::Row& opened,
                              const std::vector<dsd_session::Text>& agreed = {});

    /** @brief Library::heard() of @p row: that it was last heard at @p when, in seconds. */
    dsd_library::Status heard(dsd_library::Store store, const dsd_library::Row& row, qint64 when);

    /** One call of the library, which changes it. */
    using Change = std::function<dsd_library::Saved(dsd_library::Library& library)>;

    /** @brief Any other change of records that are there: @p call, which gives each of @p tried the fields it has there. */
    dsd_library::Saved change(dsd_library::Store store, const std::vector<dsd_library::Row>& tried, const Change& call);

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

    /** A save that nobody can tell the end of. */
    struct Attempt {
        std::weak_ptr<Opened> form;
        /** The library that it was for. */
        std::string mark;
        /** The records that were added, or those that were changed, with the fields that were to become others. */
        std::vector<dsd_library::Row> tried;
        /** Those of them that were there before, as they were. */
        std::vector<dsd_library::Row> before;
        /** They were to go. */
        bool removal = false;
    };

    /** All that changes the library: @p call, which @p attempt says in records. */
    dsd_library::Saved carryOut(dsd_library::Store store, Attempt attempt, const Change& call);
    /** Reads the store of an open save, and what became of it; Busy while it cannot be read. */
    dsd_library::Saved lookAtOpen(dsd_library::Store store);
    /** Removes the files that were made for the profiles @p rows, which are not in the library like that. */
    void removeMadeFor(dsd_library::Store store, std::vector<dsd_library::Row> rows);
    /** What the store, read since, tells of @p attempt: Ok when it arrived, Failed when not, MaybeSaved when it had nothing
     * to change there. */
    dsd_library::Status whatBecameOf(dsd_library::Store store, const Attempt& attempt) const;
    dsd_library::Saved editAdded(dsd_library::Store store, const OpenedRecord& form,
                                 const std::vector<dsd_library::Row>& drafts,
                                 const std::vector<dsd_library::PickedFile>& files);

    struct Reader {
        QPointer<QObject> owner;
        std::function<void()> tell;
    };

    dsd_library::Library m_shown;
    dsd_library::Library m_saves;
    dsd_library::Saved (dsd_library::Library::*m_removesMade)(const dsd_library::Row&) = nullptr;
    dsd_library::Saved (dsd_library::Library::*m_removesLeft)() = nullptr;
    bool m_wasUncertain = false;
    bool m_keyFilesStay = true; // there can be some of an earlier run
    QList<Reader> m_readers;
    std::array<std::unique_ptr<Attempt>, 4> m_open; // by store
};

/** @brief The @p rows of @p store, one object for each in their order, as Qt reads what the window would write. A field that Qt cannot read is left out, and a save, which has only what an edit changed,
 * leaves it as it is. */
QJsonArray shared_objects(dsd_library::Store store, const std::vector<dsd_library::Row>& rows);

/** @brief Puts the fields of @p record into @p fields as the library keeps them.
 * @return False for a record that is larger than a store can be. Nothing of it is to be saved then. */
bool shared_fields(dsd_library::Store store, const QJsonObject& record, dsd_library::Fields* fields);

/**
 * @brief shared_fields() of @p changed, what an edit of the record @p opened changes (changed_members()).
 * @return Ok; CannotRead when one of them has a value in @p opened that Qt cannot read (shared_objects()), so that the
 * user did not see what would be written over; or Failed for what is larger than a store can be, which the log says.
 */
dsd_library::Status shared_changes(dsd_library::Store store, const dsd_library::Row& opened, const QJsonObject& changed,
                                   dsd_library::Fields* fields);

/** @brief Whether @p shown is the record @p read as it is; false for null. */
bool same_record(const SharedRow& shown, const dsd_library::Row& read);

/** @brief Whether the terminal program made the saved system @p row; false for null. */
bool added_by_terminal(const SharedRow& row);

/** @brief The members of @p to that @p from does not have like that: what an edit changed. */
QJsonObject changed_members(const QJsonObject& from, const QJsonObject& to);

/** @brief Takes "opened" out of the form's @p edit; null when it has none, or no record. */
OpenedRecord take_opened(QVariantMap* edit);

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

/** @brief Whether the answer @p said is that another program changed the record meanwhile, or removed it. */
bool was_changed_meanwhile(const QVariantMap& said);

/**
 * @brief Puts into the answer @p said what a form asks the user after @p saved, a save of a record of @p store, when that came
 * to a clash:
 *
 *     question   what of theirs would be replaced (Saved::replaced), or that there is a clash at all
 *     theirs     the record that the other program made, as a value: for an edit() that is to go over that (@p seen)
 */
void put_question(dsd_library::Store store, const dsd_library::Saved& saved, QVariantMap* said);

/**
 * @brief Before a change of the window's own lists, their files or a setting that goes into the library: why it is not
 * made, as shared_answer() says it, or empty.
 *
 * While another program can make the library of them (dsd_app_old_lists_may_change()) a change would stay behind. Empty
 * when the window does not work on its own lists: there a save of the library says it. On any thread.
 */
QVariantMap own_lists_refusal();

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_LISTS_H_ */
