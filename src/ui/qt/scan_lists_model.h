// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_SCAN_LISTS_MODEL_H
#define DSD_NEO_UI_QT_SCAN_LISTS_MODEL_H
#include <QAbstractListModel>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <array>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <utility>
#include <vector>
#include "scan_protocol_catalog.h"
#include "shared_lists.h"

namespace dsd_library {
struct PickedFile;
struct Saved;
} // namespace dsd_library

namespace dsd_qt {
class ScanListsModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /* The library's lists cannot be read now: none of them is shown, which is not the same as having none. */
    Q_PROPERTY(bool unreadable READ isUnreadable NOTIFY countChanged)
    /* All of them are shown, as far as the window knows: one that is not among them is gone. */
    Q_PROPERTY(bool whole READ isWhole NOTIFY countChanged)
    /** @brief The protocols a frequency entry can run, in picker order (issue #890, scan_protocols_variant()): the one
     *  list the scan list editor reads its protocol ids, labels and capabilities from. */
    Q_PROPERTY(QVariantList protocols READ protocols CONSTANT)
  public:
    explicit ScanListsModel(QObject* parent = nullptr);
    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int
    count() const {
        return m_rows.size();
    }

    bool isUnreadable() const;
    bool isWhole() const;

    QVariantList
    protocols() const {
        return m_protocols;
    }

    /** @brief The protocol a saved system's decode flags select (scan_protocol_for_flag()), as protocols lists it;
     *  an empty map for flags a scan list does not map. */
    Q_INVOKABLE QVariantMap
    protocolForFlag(const QString& decodeFlag) const {
        return protocolEntry(scan_protocol_for_flag(decodeFlag));
    }

    /** @brief The protocol an engine target type names, read whole (scan_protocol_for_type()), as protocols lists it;
     *  an empty map for a type the catalog does not have. */
    Q_INVOKABLE QVariantMap
    protocolForType(const QString& type) const {
        return protocolEntry(scan_protocol_for_type(type));
    }

    Q_INVOKABLE QVariantMap get(int row) const;
    Q_INVOKABLE int rowForUid(const QString& uid) const;

    Q_INVOKABLE QVariantMap
    getByUid(const QString& uid) const {
        return get(rowForUid(uid));
    }

    Q_INVOKABLE QVariantMap newDraft() const;
    Q_INVOKABLE QString newEntryId() const;
    /**
     * @brief Append @p list, each of its entries under an id of its own. Persists first; false leaves the lists as they
     * were.
     *
     * When the window works on the library that the programs share (shared_lists.h), @p list can have "pickedFiles"
     * (take_picked()), and "form", which newDraft() gave it: when nobody could tell whether it was saved (lastSave()),
     * the form's next try does not add it a second time, and what it says otherwise then is an edit of it
     * (SharedLists::add()).
     */
    Q_INVOKABLE bool add(const QVariantMap& list);
    /**
     * @brief Replace the fields of row @p row that @p list has. Persists first; false leaves the row as it was.
     *
     * On the library @p list can have "opened", get()'s value when the form opened, and "pickedFiles": the list is the
     * one that was opened then, and only what the edit changes is saved (SavedSystemsModel::update()).
     */
    Q_INVOKABLE bool update(int row, const QVariantMap& list);
    /** @brief Remove row @p row, or on the library the list @p opened, as it was when the user was asked
     * (SavedSystemsModel::remove()). Persists first. While the lists are unreadable no row is there: lastSave() says so,
     * and they are read again. */
    Q_INVOKABLE bool remove(int row, const QVariant& opened = QVariant());

    /** @brief What became of the last add(), update() or remove(): shared_answer(), and empty for what was refused before
     * the library was asked. On the window's own lists own_lists_refusal(). On the library touch() leaves it as it is. */
    Q_INVOKABLE QVariantMap
    lastSave() const {
        return m_lastSave;
    }

    /** @brief Names of the lists that name @p path in any CSV field: target CSV or a fallback file. */
    Q_INVOKABLE QStringList listsReferencingPath(const QString& path) const;
    /** @brief Names of the lists that run from target CSV @p path; clearing it makes them drafts. */
    Q_INVOKABLE QStringList listsTargetingPath(const QString& path) const;
    /** @brief Names of the lists with @p path as fallback talkgroups or radio IDs; clearing just empties those. */
    Q_INVOKABLE QStringList listsFallingBackOnPath(const QString& path) const;
    /**
     * @brief Blank every CSV field matching @p path, in every list. Persists first.
     *
     * A list that ran from @p path as its target CSV becomes a draft; a fallback file is emptied, and the list runs
     * without it. Returns false, with every list unchanged, when the save fails, and true when nothing named @p path.
     * On the library nobody calls it: an import that the programs share is removed by Library::remove_files().
     */
    Q_INVOKABLE bool clearCsvPath(const QString& path);
    /** @brief Every CSV path the lists name (target CSVs and fallback files), each once: what clearCsvPath() clears. */
    QStringList csvPaths() const;
    Q_INVOKABLE void touch(int row);
    /**
     * @brief How many targets @p list holds as Home counts them (issue #697): its entries, or for a list over an
     * imported target CSV the rows that file's import accepted (setAcceptedRowsLookup()), 0 when the file is gone and
     * -1 when nobody knows.
     */
    Q_INVOKABLE int entryCount(const QVariantMap& list) const;

    static constexpr int kRowsUnknown = -2;

    /** @brief How entryCount() reads an imported target CSV's accepted rows by path: -1 for no such file, kRowsUnknown
     * when nobody knows how many there are. */
    void
    setAcceptedRowsLookup(std::function<int(const QString&)> lookup) {
        m_acceptedRows = std::move(lookup);
    }

    /** @brief Whether the load gave a list a new UID (none stored, or one another list had). What a stored scan
     *  session names by UID (AppPrefs' companions, issue #697) may then be another list, so such a load forgets them
     *  (AppPrefs::forgetScanCompanions()). */
    bool
    uidsRepaired() const {
        return m_uidsRepaired;
    }

  Q_SIGNALS:
    void countChanged();

  private:
    /** Write @p rows as the window's own store. Never on the library, where it says no. */
    bool save(const QList<QVariantMap>& rows);
    /** The lists of the library as they were read last. */
    void showShared();
    /** SharedLists::settle(), before any change that the user asked for; false, with lastSave(), while it cannot be told
     *  what became of the last one. The rows can be others after it. */
    bool isSettled();
    /** Keep @p saved for lastSave(); true when it is saved. When nobody can tell, the lists are read again. */
    bool isSaved(const dsd_library::Saved& saved);
    /** The row that @p edit, whose "opened" it takes out, begins with, and in @p row where it is shown now; empty, with
     *  lastSave(), when there is none. */
    QVariantMap openedRow(int* row, QVariantMap* edit);
    /** The list of @p otherwise as the last save left it, or that itself when nobody can tell (no memory). */
    QVariantMap savedRow(const QVariantMap& otherwise) const;
    /** Save @p edited, made of @p was, into the library and take it over as row @p row. */
    bool storeRow(int row, const QVariantMap& was, const QVariantMap& edited,
                  const std::vector<dsd_library::PickedFile>& files, const SharedRow& over);
    bool addShared(const QVariantMap& list);
    bool removeShared(int row, const OpenedRecord& opened);
    /** Take row @p row out, which is saved, with the targets generated for it; @p next are the rows without it. */
    void dropRow(int row, QList<QVariantMap>&& next);
    /** Append @p row, which is saved. */
    void insertRow(const QVariantMap& row);

    SharedLists* m_lists; // null on the window's own lists
    QVariantMap m_lastSave;
    /* Of the library's lists, as they were shown last. */
    dsd_library::StoredRows::State m_shownState = dsd_library::StoredRows::State::Whole;
    /* On the library each has the record it was made from as "opened" (shared_lists.h). */
    QList<QVariantMap> m_rows;
    /* scan_protocols_variant(), built once: what protocols gives QML, and the protocol*() lookups' answers. */
    const QVariantList m_protocols = scan_protocols_variant();

    /* @p protocol's entry of m_protocols (the catalog's order), an empty map for nullptr. */
    QVariantMap
    protocolEntry(const ScanProtocol* protocol) const {
        return protocol != nullptr
                   ? m_protocols.value(static_cast<qsizetype>(protocol - dsd_session::scan_protocols().data())).toMap()
                   : QVariantMap();
    }

    bool m_uidsRepaired = false;
    std::function<int(const QString&)> m_acceptedRows;
};
} // namespace dsd_qt
#endif
