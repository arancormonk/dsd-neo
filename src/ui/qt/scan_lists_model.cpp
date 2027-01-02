// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QUuid>
#include <QVariantList>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/log.h>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include "app_prefs.h"
#include "json_store.h"
#include "realtime_clock.h"
#include "scan_lists_model.h"
#include "session_input_qt.h"
#include "shared_lists.h"

namespace dsd_qt {
namespace {
QString
uuid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

/* @p input's entries, each with a uid of its own: a uid that is missing, repeats an earlier entry's, or is in @p taken
 * (another list's) is replaced. A target id names one target in a session, so two lists of the app's never share one;
 * only a person's own target CSVs can (issue #697). */
QVariantList
normalizeEntries(const QVariantList& input, const QSet<QString>& taken) {
    QVariantList entries;
    QSet<QString> ids;
    for (const auto& value : input) {
        const auto old = value.toMap();
        QVariantMap entry{{"kind", "freq"}, {"enabled", true},  {"dwellMs", 0},
                          {"holdMs", 0},    {"modulation", ""}, {"gainDb", -1}};
        for (const auto& field : {"uid", "kind", "systemUid", "name", "protocol", "freqMhz", "enabled", "dwellMs",
                                  "holdMs", "modulation", "gainDb", "decryptionMode", "decryptionProfileUid"}) {
            if (old.contains(field)) {
                entry[field] = old.value(field);
            }
        }
        QString id = entry.value("uid").toString();
        if (id.isEmpty() || ids.contains(id) || taken.contains(id)) {
            id = uuid();
        }
        ids.insert(id);
        entry["uid"] = id;
        if (!entry.contains("enabled")) {
            entry["enabled"] = true;
        }
        entries << entry;
    }
    return entries;
}

/* @p input over @p base (the defaults when empty), its entries' uids apart from @p taken: the uids of every other list's
 * entries. */
QVariantMap
normalize(const QVariantMap& input, const QVariantMap& base = {}, const QSet<QString>& taken = {}) {
    QVariantMap result =
        base.isEmpty()
            ? QVariantMap{{"name", ""},         {"sourceType", "usb"}, {"host", ""},          {"port", 1234},
                          {"rtlSerial", ""},    {"gainDb", -1},        {"ppm", ""},           {"bandwidthKhz", -1},
                          {"biasTee", -1},      {"voiceOnly", false},  {"skipSilent", false}, {"defaultDwellMs", 0},
                          {"defaultHoldMs", 0}, {"groupCsvPath", ""},  {"srcCsvPath", ""},    {"lastHeard", 0}}
            : base;
    const QStringList fields{
        "airspy",       "name",         "sourceType", "host",      "port",       "rtlSerial",      "gainDb",
        "ppm",          "bandwidthKhz", "biasTee",    "voiceOnly", "skipSilent", "defaultDwellMs", "defaultHoldMs",
        "groupCsvPath", "srcCsvPath",   "lastHeard",  "entries",   "isDraft",    "targetSource",   "targetsCsvPath"};
    for (const auto& field : fields) {
        if (input.contains(field)) {
            result[field] = input.value(field);
        }
    }
    if (!result.contains("uid")) {
        result["uid"] = input.value("uid", uuid());
    }
    if (!result.contains("isDraft")) {
        result["isDraft"] = false;
    }
    if (!result.contains("lastHeard")) {
        result["lastHeard"] = 0;
    }
    if (!result.contains("targetSource")) {
        result["targetSource"] = "entries";
    }
    if (result.value("targetSource") == "csv") {
        result["entries"] = QVariantList();
    } else {
        result["targetsCsvPath"] = "";
    }
    result["entries"] = normalizeEntries(result.value("entries").toList(), taken);
    return result;
}

/* The uids of the entries of every list in @p rows but row @p skip. */
QSet<QString>
entryUids(const QList<QVariantMap>& rows, qsizetype skip = -1) {
    QSet<QString> uids;
    for (qsizetype i = 0; i < rows.size(); ++i) {
        if (i != skip) {
            for (const auto& entry : rows[i].value("entries").toList()) {
                uids.insert(entry.toMap().value("uid").toString());
            }
        }
    }
    return uids;
}

/* Whether the load gave an entry of @p row a uid other than the one @p stored holds for it: none, a repeat, or one an
 * earlier list holds. */
bool
entryUidsMinted(const QJsonObject& stored, const QVariantMap& row) {
    const QJsonArray before = stored.value(QStringLiteral("entries")).toArray();
    const QVariantList after = row.value("entries").toList();
    for (qsizetype i = 0; i < after.size(); ++i) {
        if (i >= before.size()
            || after[i].toMap().value("uid").toString()
                   != before.at(i).toObject().value(QStringLiteral("uid")).toString()) {
            return true;
        }
    }
    return false;
}

constexpr QLatin1String kOpened("opened");
constexpr QLatin1String kForm("form");

/* The row that the library's record @p stored is, with @p object from shared_objects(). */
QVariantMap
sharedRow(const SharedRow& stored, const QJsonObject& object) {
    QVariantMap row = normalize(object.toVariantMap());
    row[QStringLiteral("uid")] = to_qstring(stored->uid);
    row[kOpened] = QVariant::fromValue(stored);
    return row;
}

QVariantMap
sharedRow(const SharedRow& stored) {
    return sharedRow(stored, shared_objects(dsd_library::Store::ScanLists, {*stored}).at(0).toObject());
}
} // namespace

ScanListsModel::ScanListsModel(QObject* parent) : QAbstractListModel(parent), m_lists(SharedLists::instance()) {
    if (m_lists != nullptr) {
        m_lists->whenRead(this, [this] { showShared(); });
        showShared();
        return;
    }
    QSet<QString> ids;
    QSet<QString> entryIds;
    bool entryUidsRepaired = false;
    for (const auto& value : json_store_load_array(QStringLiteral("scan_lists.json"))) {
        if (!value.isObject()) {
            continue;
        }
        const QJsonObject object = value.toObject();
        const QString stored = object.value(QStringLiteral("uid")).toString();
        // Issue #697: an entry uid an earlier list holds (a hand-edited or older store) is given another, the first
        // list keeping it, so no two of the app's lists share a target id.
        auto row = normalize(object.toVariantMap(), {}, entryIds);
        entryUidsRepaired = entryUidsRepaired || entryUidsMinted(object, row);
        entryIds.unite(entryUids({row}));
        auto id = row.value("uid").toString();
        if (id.isEmpty() || ids.contains(id)) {
            id = uuid();
        }
        // Stored as text, so a UID that was not (a number) is saved as the one it reads as, and loads unrepaired.
        row["uid"] = id;
        // Issue #697: a UID minted here is not the one anything stored before this load named.
        m_uidsRepaired = m_uidsRepaired || id != stored;
        ids.insert(id);
        m_rows << row;
    }
    // Issue #697: a remembered scan session names its other lists by uid; after a re-mint those may be other lists
    // or none, so they are forgotten, as a restore forgets them.
    if (m_uidsRepaired) {
        (void)AppPrefs::forgetScanCompanions();
    }
    // Saved now (issue #801), or the next launch mints others and whatever named these (a pinned shortcut, the last
    // started list, a history row's entry) loses them. Unsaved, they still hold for this run. An entry's new uid names
    // no list, so it leaves the remembered companions alone.
    if ((m_uidsRepaired || entryUidsRepaired) && !save(m_rows)) {
        LOG_WARN("Scan-list identity repair could not be persisted; identities may change on restart.\n");
    }
}

void
ScanListsModel::showShared() {
    const auto state = m_lists->shown().state(dsd_library::Store::ScanLists);
    const bool other_state = std::exchange(m_shownState, state) != state;
    // A reading that failed takes nothing off the screen: the last rows stay, and nothing starts or goes by them.
    if (isUnreadable() && !m_rows.isEmpty()) {
        if (other_state) {
            Q_EMIT countChanged(); // `unreadable`
        }
        return;
    }
    const std::vector<dsd_library::Row>& stored = m_lists->shown().rows(dsd_library::Store::ScanLists);
    const QJsonArray objects = shared_objects(dsd_library::Store::ScanLists, stored);
    QList<QVariantMap> rows;
    for (std::size_t i = 0; i < stored.size(); ++i) {
        rows << sharedRow(std::make_shared<const dsd_library::Row>(stored[i]),
                          objects.at(static_cast<qsizetype>(i)).toObject());
    }
    // The same lists in the same order: their cards stay, with the focus, and only those that changed are told.
    const bool same_lists =
        std::equal(rows.cbegin(), rows.cend(), m_rows.cbegin(), m_rows.cend(),
                   [](const QVariantMap& a, const QVariantMap& b) { return a.value("uid") == b.value("uid"); });
    if (!same_lists) {
        beginResetModel();
        m_rows = rows;
        endResetModel();
    }
    // All of them first: who hears of one looks at the others too.
    QList<int> changed;
    for (int row = 0; same_lists && row < count(); ++row) {
        if (!same_record(m_rows.at(row).value(kOpened).value<SharedRow>(), stored[static_cast<std::size_t>(row)])) {
            m_rows[row] = rows.at(row);
            changed.append(row);
        }
    }
    for (qsizetype first = 0, next = 0; first < changed.size(); first = next) {
        for (next = first + 1; next < changed.size() && changed.at(next) == changed.at(next - 1) + 1;) {
            ++next;
        }
        Q_EMIT dataChanged(index(changed.at(first)), index(changed.at(next - 1)));
    }
    if (!same_lists || other_state) {
        Q_EMIT countChanged();
    }
}

bool
ScanListsModel::isWhole() const {
    return m_lists == nullptr
           || m_lists->shown().state(dsd_library::Store::ScanLists) == dsd_library::StoredRows::State::Whole;
}

bool
ScanListsModel::isUnreadable() const {
    return m_lists != nullptr && m_lists->isUnread(dsd_library::Store::ScanLists);
}

int
ScanListsModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : count();
}

QHash<int, QByteArray>
ScanListsModel::roleNames() const {
    return {{Qt::UserRole + 1, "name"},          {Qt::UserRole + 2, "uid"},     {Qt::UserRole + 3, "lastHeard"},
            {Qt::UserRole + 4, "entries"},       {Qt::UserRole + 5, "isDraft"}, {Qt::UserRole + 6, "targetSource"},
            {Qt::UserRole + 7, "targetsCsvPath"}};
}

QVariant
ScanListsModel::data(const QModelIndex& index, int role) const {
    return get(index.row()).value(QString::fromUtf8(roleNames().value(role)));
}

QVariantMap
ScanListsModel::get(int row) const {
    QVariantMap list = m_rows.value(row);
    const auto stored = list.value(kOpened).value<SharedRow>();
    if (stored) {
        list[kOpened] = QVariant::fromValue(open_record(stored));
    }
    return list;
}

int
ScanListsModel::rowForUid(const QString& uid) const {
    for (int i = 0; i < count(); ++i) {
        if (m_rows[i].value("uid") == uid) {
            return i;
        }
    }
    return -1;
}

QVariantMap
ScanListsModel::newDraft() const {
    QVariantMap draft = normalize({{"isDraft", true}});
    if (m_lists != nullptr) {
        draft[kForm] = QVariant::fromValue(open_record(nullptr));
    }
    return draft;
}

QString
ScanListsModel::newEntryId() const {
    const QSet<QString> existing = entryUids(m_rows);
    QString id;
    do {
        id = uuid();
    } while (existing.contains(id));
    return id;
}

bool
ScanListsModel::isSettled() {
    if (m_lists->settle(dsd_library::Store::ScanLists)) {
        m_lists->readIfUnread(dsd_library::Store::ScanLists); // the rows are those of the last reading that went well
        return true;
    }
    dsd_library::Saved busy;
    busy.status = dsd_library::Status::Busy;
    return isSaved(busy);
}

bool
ScanListsModel::isSaved(const dsd_library::Saved& saved) {
    m_lastSave = shared_answer(saved);
    put_question(dsd_library::Store::ScanLists, saved, &m_lastSave);
    if (saved.status == dsd_library::Status::MaybeSaved) {
        m_lists->readAgain();
    }
    return saved.status == dsd_library::Status::Ok;
}

QVariantMap
ScanListsModel::openedRow(int* row, QVariantMap* edit) {
    const OpenedRecord form = take_opened(edit);
    const QString shown = m_rows.value(*row).value("uid").toString();
    if (m_lists != nullptr && !isSettled()) {
        return {};
    }
    if (m_lists == nullptr || !form) {
        *row = m_lists != nullptr ? rowForUid(shown) : *row;
        return get(*row);
    }
    const SharedRow opened = form->rows.front();
    const QString uid = to_qstring(opened->uid);
    if (rowForUid(uid) < 0 && !isWhole()) {
        m_lists->readAgain();
    }
    *row = rowForUid(uid);
    if (*row < 0) {
        dsd_library::Saved gone;
        gone.status = !isWhole()                                ? dsd_library::Status::CannotRead
                      : opened->mark == m_lists->shown().mark() ? dsd_library::Status::Deleted
                                                                : dsd_library::Status::OtherLibrary;
        (void)isSaved(gone);
        return {};
    }
    QVariantMap was = sharedRow(opened);
    was[kOpened] = QVariant::fromValue(form);
    return was;
}

QVariantMap
ScanListsModel::savedRow(const QVariantMap& otherwise) const {
    const QString uid = otherwise.value("uid").toString();
    const SharedRow stored = m_lists->saved(dsd_library::Store::ScanLists, uid);
    if (stored) {
        return sharedRow(stored);
    }
    dsd_library::Row row{m_lists->saves().mark(), to_text(uid), {}};
    (void)shared_fields(dsd_library::Store::ScanLists, QJsonObject::fromVariantMap(otherwise),
                        &row.fields); // just saved
    return sharedRow(std::make_shared<const dsd_library::Row>(std::move(row)));
}

bool
ScanListsModel::storeRow(int row, const QVariantMap& was, const QVariantMap& edited,
                         const std::vector<dsd_library::PickedFile>& files, const SharedRow& over) {
    if (!isSaved(m_lists->edit(dsd_library::Store::ScanLists, was.value(kOpened).value<OpenedRecord>(),
                               QJsonObject::fromVariantMap(was), QJsonObject::fromVariantMap(edited), files, nullptr,
                               false, over))) {
        return false;
    }
    m_rows[row] = savedRow(edited);
    Q_EMIT dataChanged(index(row), index(row));
    return true;
}

bool
ScanListsModel::addShared(const QVariantMap& list) {
    if (!isSettled()) {
        return false;
    }
    QVariantMap draft = list;
    const std::vector<dsd_library::PickedFile> files = take_picked(&draft);
    const auto form = draft.take(kForm).value<OpenedRecord>();
    const bool there = form && !form->rows.empty(); // saved by now
    const QString known = there ? to_qstring(form->rows.front()->uid) : QString();
    auto row = normalize(draft, {}, entryUids(m_rows, rowForUid(known)));
    if (there) {
        row["uid"] = known;
    } else if (rowForUid(row.value("uid").toString()) >= 0) {
        row["uid"] = uuid();
    }
    row["lastHeard"] = 0;
    const QString uid = row.value("uid").toString();
    dsd_library::Row record{m_lists->shown().mark(), to_text(uid), {}};
    if (!shared_fields(dsd_library::Store::ScanLists, QJsonObject::fromVariantMap(row), &record.fields)) {
        return isSaved({}); // Failed
    }
    if (!isSaved(m_lists->add(dsd_library::Store::ScanLists, form, {record}, files, nullptr))) {
        m_lastSave.insert(QStringLiteral("uid"), uid);
        if (there) {
            m_lists->readAgain(); // it can be there, without the edit
        }
        return false;
    }
    const int at = rowForUid(uid);
    if (at < 0) {
        insertRow(savedRow(row));
    } else {
        m_rows[at] = savedRow(row);
        Q_EMIT dataChanged(index(at), index(at));
    }
    return true;
}

void
ScanListsModel::insertRow(const QVariantMap& row) {
    beginInsertRows({}, count(), count());
    m_rows << row;
    endInsertRows();
    Q_EMIT countChanged();
}

bool
ScanListsModel::add(const QVariantMap& list) {
    m_lastSave.clear();
    if (m_lists != nullptr) {
        return addShared(list);
    }
    auto row = normalize(list, {}, entryUids(m_rows));
    if (rowForUid(row.value("uid").toString()) >= 0) {
        row["uid"] = uuid();
    }
    row["lastHeard"] = 0;
    auto next = m_rows;
    next << row;
    if (!save(next)) {
        return false;
    }
    insertRow(row);
    return true;
}

bool
ScanListsModel::update(int row, const QVariantMap& list) {
    m_lastSave.clear();
    QVariantMap edit = list;
    const std::vector<dsd_library::PickedFile> files = take_picked(&edit);
    const auto over = edit.take("over").value<SharedRow>();
    const QVariantMap was = openedRow(&row, &edit);
    if (was.isEmpty()) {
        return false;
    }
    // The list's own entries keep their uids; one another list holds is given a new one, as at load and in add().
    const QVariantMap edited = normalize(edit, was, entryUids(m_rows, row));
    if (m_lists != nullptr) {
        const bool saved = storeRow(row, was, edited, files, over);
        if (was_changed_meanwhile(m_lastSave)) {
            m_lists->readAgain(); // what the user then asks for is for what is there now
        }
        return saved;
    }
    auto next = m_rows;
    next[row] = edited;
    if (!save(next)) {
        return false;
    }
    m_rows = std::move(next);
    Q_EMIT dataChanged(index(row), index(row));
    return true;
}

void
ScanListsModel::dropRow(int row, QList<QVariantMap>&& next) {
    const QString uid = m_rows[row].value("uid").toString();
    beginRemoveRows({}, row, row);
    m_rows = std::move(next);
    endRemoveRows();
    const QFileInfo generated(json_store_path(QStringLiteral("scan_lists")));
    const bool ownFolder = !generated.isSymLink() && !generated.isJunction(); // nothing is removed through a link
    if (ownFolder && QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]{1,63}$")).match(uid).hasMatch()) {
        // The generated targets: the list's folder (issue #697), hidden files included, and the file older versions
        // wrote beside it.
        (void)json_store_remove_tree(json_store_path(QStringLiteral("scan_lists/") + uid));
        QFile::remove(json_store_path(QStringLiteral("scan_lists/") + uid + QStringLiteral(".csv")));
    }
    Q_EMIT countChanged();
}

bool
ScanListsModel::removeShared(int row, const OpenedRecord& opened) {
    const QVariantMap shown = m_rows.value(row);
    const bool unread = isUnreadable();
    if (!isSettled()) {
        return false;
    }
    const SharedRow asked = opened_row(opened);
    // As the user saw it, whatever was read since.
    const SharedRow gone = asked ? asked : shown.value(kOpened).value<SharedRow>();
    if (!gone) {
        if (unread) {
            dsd_library::Saved refused;
            refused.status = dsd_library::Status::CannotRead;
            m_lastSave = shared_answer(refused);
        }
        return false;
    }
    const dsd_library::Saved removed = m_lists->remove(dsd_library::Store::ScanLists, *gone);
    if (!isSaved(removed)) {
        if (removed.status == dsd_library::Status::Clash) {
            m_lists->readAgain(); // the next question is about what is there now
        }
        return false;
    }
    const int at = rowForUid(to_qstring(gone->uid));
    if (at >= 0) {
        auto next = m_rows;
        next.removeAt(at);
        dropRow(at, std::move(next));
    } else if (isUnreadable()) {
        m_lists->readAgain();
    }
    return true;
}

bool
ScanListsModel::remove(int row, const QVariant& opened) {
    m_lastSave.clear();
    if (m_lists != nullptr) {
        return removeShared(row, opened.value<OpenedRecord>());
    }
    if (row < 0 || row >= count()) {
        return false;
    }
    auto next = m_rows;
    next.removeAt(row);
    if (!save(next)) {
        return false;
    }
    dropRow(row, std::move(next));
    return true;
}

void
ScanListsModel::touch(int row) {
    if (m_lists == nullptr) {
        update(row, {{"lastHeard", realtimeSecsSinceEpoch()}});
        return;
    }
    const QString uid = get(row).value("uid").toString();
    if (!m_lists->settle(dsd_library::Store::ScanLists)) {
        return;
    }
    row = rowForUid(uid);
    const auto heard = m_rows.value(row).value(kOpened).value<SharedRow>();
    if (!heard) {
        return;
    }
    const dsd_library::Status saved = m_lists->heard(dsd_library::Store::ScanLists, *heard, realtimeSecsSinceEpoch());
    if (saved == dsd_library::Status::MaybeSaved) {
        m_lists->readAgain();
    } else if (saved == dsd_library::Status::Ok) {
        m_rows[row] = savedRow(m_rows[row]);
        Q_EMIT dataChanged(index(row), index(row));
    }
}

int
ScanListsModel::entryCount(const QVariantMap& list) const {
    if (list.value("targetSource") != "csv") {
        return static_cast<int>(list.value("entries").toList().size());
    }
    const int accepted = m_acceptedRows ? m_acceptedRows(list.value("targetsCsvPath").toString()) : -1;
    return accepted == kRowsUnknown ? -1 : std::max(accepted, 0);
}

namespace {
/* A list's own fallback files: talkgroups and source (radio ID) names. Empty is "none", which a start accepts. */
const char* const kFallbackCsvFields[] = {"groupCsvPath", "srcCsvPath"};

/* Whether @p row runs from target CSV @p path. */
bool
targetsPath(const QVariantMap& row, const QString& path) {
    return row.value("targetSource") == "csv" && row.value("targetsCsvPath") == path;
}

/* Whether @p row names @p path as one of its fallback files. */
bool
fallsBackOn(const QVariantMap& row, const QString& path) {
    return std::any_of(std::begin(kFallbackCsvFields), std::end(kFallbackCsvFields),
                       [&row, &path](const char* field) { return row.value(field) == path; });
}

/* The names of the lists @p matches picks for @p path; none for an empty path. */
template <typename Match>
QStringList
listNames(const QList<QVariantMap>& rows, const QString& path, Match matches) {
    QStringList names;
    if (!path.isEmpty()) {
        for (const auto& row : rows) {
            if (matches(row, path)) {
                names << row.value("name").toString();
            }
        }
    }
    return names;
}
} // namespace

QStringList
ScanListsModel::listsReferencingPath(const QString& path) const {
    return listNames(m_rows, path, [](const QVariantMap& row, const QString& p) {
        return targetsPath(row, p) || fallsBackOn(row, p);
    });
}

QStringList
ScanListsModel::listsTargetingPath(const QString& path) const {
    return listNames(m_rows, path, targetsPath);
}

QStringList
ScanListsModel::listsFallingBackOnPath(const QString& path) const {
    return listNames(m_rows, path, fallsBackOn);
}

QStringList
ScanListsModel::csvPaths() const {
    QStringList paths;
    const auto note = [&paths](const QString& path) {
        if (!path.isEmpty() && !paths.contains(path)) {
            paths.append(path);
        }
    };
    for (const auto& row : m_rows) {
        if (row.value("targetSource") == "csv") {
            note(row.value("targetsCsvPath").toString());
        }
        for (const char* field : kFallbackCsvFields) {
            note(row.value(field).toString());
        }
    }
    return paths;
}

bool
ScanListsModel::clearCsvPath(const QString& path) {
    if (listsReferencingPath(path).isEmpty()) {
        return true;
    }
    auto next = m_rows;
    for (auto& row : next) {
        // A list without its targets cannot run until another is chosen; one without a fallback file runs without it.
        if (targetsPath(row, path)) {
            row["targetsCsvPath"] = "";
            row["isDraft"] = true;
        }
        for (const char* field : kFallbackCsvFields) {
            if (row.value(field) == path) {
                row[field] = "";
            }
        }
    }
    if (!save(next)) {
        return false;
    }
    m_rows = std::move(next);
    Q_EMIT dataChanged(index(0), index(count() - 1));
    return true;
}

bool
ScanListsModel::save(const QList<QVariantMap>& rows) {
    if (m_lists != nullptr) {
        LOG_ERROR("The scan lists that the programs share are not replaced as a whole. Nothing was saved.\n");
        return false;
    }
    m_lastSave = own_lists_refusal();
    if (!m_lastSave.isEmpty()) {
        return false;
    }
    QJsonArray array;
    for (const auto& row : rows) {
        array.append(QJsonObject::fromVariantMap(row));
    }
    return json_store_save_array(QStringLiteral("scan_lists.json"), array);
}
} // namespace dsd_qt
