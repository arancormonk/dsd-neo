// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ImportedFilesModel over the files that the terminal program has too: the rows are what SharedImports read last, and
   every change is one of its, about a file and a record as the user saw them. */

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include "imported_files_model.h"

#include <QAbstractListModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>

#include <dsd-neo/runtime/import_record.h>

#include "import_names.h"
#include "import_service.h"
#include "shared_imports.h"

namespace dsd_qt {

namespace {

constexpr int kWatchMs = 1000;

QVariantMap
refusal(const QString& error, const QString& detail) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}, {QStringLiteral("detail"), detail}};
}

} // namespace

void
ImportedFilesModel::startShared() {
    m_shared = std::make_unique<SharedImports>();
    m_listed = false;
    m_sharedTimer = new QTimer(this);
    m_sharedTimer->setInterval(kWatchMs);
    connect(m_sharedTimer, &QTimer::timeout, this, [this]() { readShared(false); });
    if (auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive) {
                readShared(true);
            }
        });
    }
    readShared(true);
}

void
ImportedFilesModel::watch(QObject* viewer, bool on) {
    if (!m_shared || viewer == nullptr) {
        return;
    }
    if (!on) {
        if (m_viewers.remove(viewer)) {
            disconnect(viewer, nullptr, this, nullptr);
        }
    } else if (!m_viewers.contains(viewer)) {
        m_viewers.insert(viewer);
        connect(viewer, &QObject::destroyed, this, [this](QObject* gone) {
            m_viewers.remove(gone);
            updateSharedTimer();
        });
        readShared(true);
    }
    updateSharedTimer();
}

void
ImportedFilesModel::updateSharedTimer() {
    const bool wanted = !m_viewers.isEmpty() || m_readBusy;
    if (wanted && !m_sharedTimer->isActive()) {
        m_sharedTimer->start();
    } else if (!wanted) {
        m_sharedTimer->stop();
    }
}

void
ImportedFilesModel::readShared(bool always) {
    if (m_reading) {
        m_readAgain = m_readAgain || always;
        return;
    }
    m_reading = true;
    m_shared->read(always, [this](const SharedListing& now) {
        m_reading = false;
        takeListing(now);
        if (std::exchange(m_readAgain, false)) {
            readShared(true);
        }
    });
}

void
ImportedFilesModel::takeListing(const SharedListing& now) {
    if (now.answer == SharedListing::Answer::Unchanged) {
        return;
    }
    m_readBusy = now.answer == SharedListing::Answer::Busy;
    updateSharedTimer();
    if (now.answer != SharedListing::Answer::Read) {
        // The rows stay: nobody knows that one of them is gone.
        setReadState(m_listed, m_outdated ? SharedImports::outdatedText() : SharedImports::readError());
        return;
    }
    m_outdated = false;
    QList<Row> next;
    for (const SharedImportRef& import : now.imports) {
        next.append(rowFromShared(import));
    }
    const int before = count();
    const bool first = !m_listed;
    const bool changed = mergeRows(next);
    setReadState(true, QString());
    if (count() != before) {
        Q_EMIT countChanged();
    }
    if (changed || first) {
        m_revision++;
        Q_EMIT entriesChanged();
    }
}

void
ImportedFilesModel::takeListingAfter(bool changed, const SharedListing& now) {
    m_outdated = m_outdated || changed;
    takeListing(now);
}

void
ImportedFilesModel::readAfter(bool changed) {
    m_outdated = m_outdated || changed;
    readShared(true);
}

void
ImportedFilesModel::setReadState(bool known, const QString& error) {
    if (known != m_listed || error != m_readError) {
        m_listed = known;
        m_readError = error;
        Q_EMIT readStateChanged();
    }
}

bool
ImportedFilesModel::mergeRows(const QList<Row>& next) {
    // Both are in the order of the paths as the list has them.
    const auto order = [](const Row& a, const Row& b) { return std::strcmp(a.seen->entry.path, b.seen->entry.path); };
    bool changed = false;
    int at = 0;
    const auto drop = [this, &changed](int row) {
        beginRemoveRows(QModelIndex(), row, row);
        m_rows.removeAt(row);
        endRemoveRows();
        changed = true;
    };
    for (const Row& row : next) {
        while (at < count() && order(m_rows.at(at), row) < 0) {
            drop(at);
        }
        if (at == count() || order(m_rows.at(at), row) != 0) {
            beginInsertRows(QModelIndex(), at, at);
            m_rows.insert(at, row);
            endInsertRows();
            changed = true;
        } else if (!same_shared_import(*m_rows.at(at).seen, *row.seen) || m_rows.at(at).accepted != row.accepted) {
            m_rows[at] = row;
            Q_EMIT dataChanged(index(at), index(at));
            changed = true;
        }
        at++;
    }
    while (at < count()) {
        drop(at);
    }
    return changed;
}

ImportedFilesModel::Row
ImportedFilesModel::rowFromShared(const std::shared_ptr<const SharedImport>& import) {
    const dsd_import_record& record = import->entry.record;
    Row row;
    row.name = import->name;
    row.path = import->path;
    row.type = import->type;
    row.accepted = import->accepted;
    row.skipped = import->skipped;
    row.seen = import;
    if (!import->readable()) {
        return row;
    }
    row.importedAt = record.rr.imported_at;
    if (record.rr.sid > 0) {
        row.origin = QStringLiteral("radioreference");
        row.rrSid = record.rr.sid;
        row.rrKind = import->type;
        row.rrSiteIds = QString::fromUtf8(record.rr.site_ids);
    }
    row.rrPartialEnc = record.rr.partial_enc_as_de != 0;
    row.rrEncryptionPolicy = record.policy;
    if (record.bundle[0] != '\0') {
        row.bundleRoot = libraryRoot() + QStringLiteral("/bundles/") + QString::fromUtf8(record.bundle);
    }
    return row;
}

QVariantMap
ImportedFilesModel::shownMap(const Row& row) const {
    QVariantMap map = mapFromRow(row);
    if (m_shared) {
        map.insert(QStringLiteral("mark"), row.seen->mark);
        map.insert(QStringLiteral("unreadable"), !row.seen->readable());
    }
    return map;
}

int
ImportedFilesModel::rowSeen(const QString& path, const QString& mark) const {
    const auto row = std::find_if(m_rows.cbegin(), m_rows.cend(),
                                  [&](const Row& item) { return item.path == path && item.seen->mark == mark; });
    return row != m_rows.cend() ? static_cast<int>(row - m_rows.cbegin()) : -1;
}

bool
ImportedFilesModel::isStill(const QString& path, const QString& mark) {
    if (!m_shared || (!mark.isEmpty() && shared_import_mark_at(path) == mark)) {
        return true;
    }
    readShared(true);
    return false;
}

int
ImportedFilesModel::rowStill(const QString& path, const QString& mark) {
    return isStill(path, mark) ? rowSeen(path, mark) : -1;
}

bool
ImportedFilesModel::arePicked(const QVariantMap& picked) {
    return std::all_of(picked.cbegin(), picked.cend(), [this](const QVariant& field) {
        const QVariantMap file = field.toMap();
        return isStill(file.value(QStringLiteral("path")).toString(), file.value(QStringLiteral("mark")).toString());
    });
}

QString
ImportedFilesModel::markOf(const QString& path) const {
    const int row = m_shared ? sharedRowForPath(path) : -1;
    return row >= 0 ? m_rows.at(row).seen->mark : QString();
}

QVariantMap
ImportedFilesModel::pickNow(const QString& path) const {
    const SharedImportRef now = m_shared ? shared_import_at(path) : SharedImportRef();
    if (!now) {
        return {};
    }
    const Row row = rowFromShared(now);
    return {{QStringLiteral("path"), now->path},
            {QStringLiteral("mark"), now->mark},
            {QStringLiteral("type"), row.type},
            {QStringLiteral("origin"), row.origin}};
}

QString
ImportedFilesModel::listNote() const {
    return m_listed || !m_readError.isEmpty() ? m_readError : tr("Reading the imported files…");
}

QString
ImportedFilesModel::changedText() {
    return SharedImports::changedText();
}

void
ImportedFilesModel::besideForTest(const std::function<void()>& job) {
    if (m_shared) {
        m_shared->besideForTest(job);
    }
}

int
ImportedFilesModel::sharedRowForPath(const QString& path) const {
    const auto find = [this](const auto& is) {
        const auto row = std::find_if(m_rows.cbegin(), m_rows.cend(), is);
        return row != m_rows.cend() ? static_cast<int>(row - m_rows.cbegin()) : -1;
    };
    const int row = find([&path](const Row& item) { return item.path == path; });
    if (row >= 0 || path.isEmpty()) {
        return row;
    }
    // The other program can write the same path in another way.
    const QString key = shared_import_key(path);
    return key.isEmpty() ? -1 : find([&key](const Row& item) { return item.seen->key == key; });
}

bool
ImportedFilesModel::isTargetList(const QString& path) const {
    if (m_shared) {
        const SharedImportRef now = shared_import_at(path);
        return now && now->type == QLatin1String("trunkTargets");
    }
    const int row = rowForPath(path);
    return row >= 0 && m_rows.at(row).type == QLatin1String("trunkTargets");
}

int
ImportedFilesModel::countedRows(const QString& path) const {
    const int row = rowForPath(path);
    if (row < 0) {
        return m_listed ? 0 : -1;
    }
    const Row& file = m_rows.at(row);
    return file.seen && !file.seen->readable() ? -1 : file.accepted;
}

QString
ImportedFilesModel::unreadableText(const QString& path) const {
    const SharedImportRef now = m_shared ? shared_import_at(path) : SharedImportRef();
    return now && !now->readable() ? tr("%1 cannot be read.").arg(now->name) : QString();
}

QVariantMap
ImportedFilesModel::sharedRefusal(const QString& type, const QString& replacePath, const QString& replaceMark,
                                  ImportTarget* target) const {
    const int row = replacePath.isEmpty() ? -1 : rowSeen(replacePath, replaceMark);
    QVariantMap result;
    if (!knownTypes().contains(type)) {
        result = refusal(QStringLiteral("format"), QString());
    } else if (!replacePath.isEmpty() && row < 0) {
        result = refusal(QStringLiteral("changed"), SharedImports::changedText());
    } else if (row >= 0 && m_rows[row].type != type) {
        result = refusal(QStringLiteral("path"), tr("Cannot replace this imported file."));
    } else if (row >= 0) {
        result = userReplaceRefusal(row);
    }
    if (result.isEmpty()) {
        target->type = type;
        if (row >= 0) {
            target->path = m_rows[row].path;
            target->seen = m_rows[row].seen;
        }
    } else {
        result.insert(QStringLiteral("type"), type);
    }
    return result;
}

int
ImportedFilesModel::beginShared(const QVariantMap& request, const QString& replacePath, const QString& replaceMark) {
    const QString type = request.value(QStringLiteral("type")).toString();
    ImportTarget target;
    QVariantMap refused = sharedRefusal(type, replacePath, replaceMark, &target);
    if (refused.isEmpty() && !m_imports) {
        refused = refusal(QStringLiteral("local"), QString());
        refused.insert(QStringLiteral("type"), type);
    }
    if (!refused.isEmpty()) {
        return answerLater(refused);
    }
    const bool before = importing();
    const QString name = request.value(QStringLiteral("fileName")).toString();
    QVariantMap whole = bundleRequest(request.value(QStringLiteral("reference")).toString(), name, type,
                                      request.value(QStringLiteral("companions")).toMap(), target);
    whole.insert(QStringLiteral("companionMarks"), request.value(QStringLiteral("companionMarks")));
    // A name that every system takes; what the document is called goes into the record.
    whole.insert(QStringLiteral("newPrimary"), QStringLiteral("map.csv"));
    const qint64 id = m_imports->submit(
        [whole](const ImportJob& job) { return stageShared(job, whole); },
        [self = QPointer<ImportedFilesModel>(this), target](qint64 done, const QVariantMap& staged, bool cancelled) {
            if (self) {
                self->finishImport(done, staged, cancelled, target);
            }
        });
    m_inFlight.insert(id, InFlight{sanitized_import_name(QString(), name), type});
    updateImporting(before);
    return static_cast<int>(id);
}

void
ImportedFilesModel::commitShared(qint64 id, const QVariantMap& staged, bool cancelled, const ImportTarget& target) {
    if (m_dropped.remove(id)) {
        return; // answered at its cancel
    }
    if (cancelled || !staged.value(QStringLiteral("ok")).toBool()) {
        answerShared(id, commitStaged(staged, cancelled, target, QVariantMap()));
        return;
    }
    const int row = target.path.isEmpty() ? -1 : sharedRowForPath(target.path);
    QVariantMap refused = row >= 0 ? userReplaceRefusal(row) : QVariantMap();
    if (!refused.isEmpty()) {
        refused.insert(QStringLiteral("name"), staged.value(QStringLiteral("name")).toString());
        refused.insert(QStringLiteral("type"), target.type);
        answerShared(id, refused);
        return;
    }
    const QSet<QString> taken = takenPaths();
    SharedPut what;
    what.type = target.type;
    what.name = staged.value(QStringLiteral("name")).toString();
    what.text = staged.value(QStringLiteral("text")).toByteArray();
    what.accepted = staged.value(QStringLiteral("accepted")).toInt();
    what.skipped = staged.value(QStringLiteral("skipped")).toInt();
    what.there = target.seen;
    what.reserved = QStringList(taken.cbegin(), taken.cend());
    what.turn = std::make_shared<ImportTurn>();
    what.file = staged.value(QStringLiteral("file")).toString();
    what.companions.bundle = staged.value(QStringLiteral("bundle")).toString();
    what.companions.revision = staged.value(QStringLiteral("revision")).toString();
    for (const QVariant& item : staged.value(QStringLiteral("companions")).toList()) {
        const QVariantMap file = item.toMap();
        what.companions.files.append(
            {file.value(QStringLiteral("name")).toString(), file.value(QStringLiteral("bytes")).toByteArray()});
    }
    putShared(id, what);
}

void
ImportedFilesModel::putShared(qint64 id, const SharedPut& what) {
    m_committing.insert(id, what.turn);
    m_shared->put(what, [this, id](const QVariantMap& put, const SharedListing& now) { finishShared(id, put, now); });
}

void
ImportedFilesModel::finishShared(qint64 id, const QVariantMap& put, const SharedListing& now) {
    const bool before = importing();
    QVariantMap result = put;
    const bool may_be_there = result.take(QStringLiteral("mayBeNew")).toBool();
    // Through for whoever hears of the list, so that a cancel from there finds nothing to answer.
    m_committing.remove(id);
    const bool answered = !m_inFlight.remove(id); // at its cancel
    takeListingAfter(may_be_there, now);
    if (!answered) {
        Q_EMIT importFinished(static_cast<int>(id), result);
    }
    updateImporting(before);
}

int
ImportedFilesModel::beginOnWorker(const QString& name, const QString& type) {
    const bool before = importing();
    const auto id = static_cast<int>(ImportService::newRequestId());
    m_inFlight.insert(id, InFlight{name, type});
    updateImporting(before);
    return id;
}

int
ImportedFilesModel::beginPairs(const QList<SharedPair>& pairs) {
    if (!m_shared) {
        return answerLater(refusal(QStringLiteral("local"), QString()));
    }
    const QSet<QString> taken = takenPaths();
    const int id = beginOnWorker(QString(), QString());
    const auto turn = std::make_shared<ImportTurn>();
    m_committing.insert(id, turn);
    m_shared->putPairs(pairs, QStringList(taken.cbegin(), taken.cend()), turn,
                       [this, id](const QVariantMap& put, const SharedListing& now) { finishShared(id, put, now); });
    return id;
}

int
ImportedFilesModel::beginRenewal(const std::shared_ptr<const SharedImport>& there, const QByteArray& text,
                                 const dsd_import_record& record) {
    if (!m_shared || !there) {
        return answerLater(refusal(QStringLiteral("local"), QString()));
    }
    SharedPut what;
    what.type = there->type;
    what.name = there->name;
    what.text = text;
    what.there = there;
    what.renewed = std::make_shared<dsd_import_record>(record);
    what.turn = std::make_shared<ImportTurn>();
    const int id = beginOnWorker(what.name, what.type);
    putShared(id, what);
    return id;
}

SharedImportRef
ImportedFilesModel::seenAt(int row) const {
    return row >= 0 && row < m_rows.size() ? m_rows.at(row).seen : nullptr;
}

void
ImportedFilesModel::answerShared(qint64 id, const QVariantMap& result) {
    const bool before = importing();
    m_inFlight.remove(id);
    Q_EMIT importFinished(static_cast<int>(id), result);
    updateImporting(before);
}

void
ImportedFilesModel::describeTalkgroupList(const QString& path) {
    if (!m_shared) {
        const bool ok = registerTalkgroupList(path);
        QMetaObject::invokeMethod(
            this, [this, path, ok]() { Q_EMIT talkgroupListDescribed(path, ok); }, Qt::QueuedConnection);
        return;
    }
    m_shared->describe(path, [this, path](const QVariantMap& result, const SharedListing& now) {
        const bool ok = result.value(QStringLiteral("ok")).toBool();
        takeListingAfter(ok, now);
        if (ok) {
            releaseTalkgroupListPath(path);
        }
        Q_EMIT talkgroupListDescribed(path, ok);
    });
}

int
ImportedFilesModel::refuseRemoval() {
    const auto id = static_cast<int>(ImportService::newRequestId());
    const QVariantMap answer{{QStringLiteral("state"), QStringLiteral("refused")},
                             {QStringLiteral("message"), SharedImports::changedText()}};
    QMetaObject::invokeMethod(this, [this, id, answer]() { Q_EMIT removalAnswered(id, answer); }, Qt::QueuedConnection);
    return id;
}

void
ImportedFilesModel::answerRemoval(int id, const SharedAnswer& answer) {
    QVariantMap told = answer.answer;
    told.insert(QStringLiteral("id"), id);
    m_question = id;
    m_questionUsers = answer.users;
    Q_EMIT removalAnswered(id, told);
    // Not before the answer: a folder can take long to be read, or for ever.
    readAfter(answer.changed);
}

int
ImportedFilesModel::askRemoval(const QString& path, const QString& mark) {
    const int row = m_shared ? rowSeen(path, mark) : -1;
    if (row < 0) {
        return refuseRemoval();
    }
    const auto id = static_cast<int>(ImportService::newRequestId());
    m_shared->ask(m_rows.at(row).seen, [this, id](const SharedAnswer& answer) { answerRemoval(id, answer); });
    return id;
}

int
ImportedFilesModel::confirmRemoval(int question) {
    // An agreement is good once, and only for the question that was asked last.
    const SharedUsersRef agreed = std::exchange(m_questionUsers, nullptr);
    if (question != m_question || !agreed) {
        return refuseRemoval();
    }
    const auto id = static_cast<int>(ImportService::newRequestId());
    m_shared->remove(agreed, [this, id](const SharedAnswer& answer) { answerRemoval(id, answer); });
    return id;
}

int
ImportedFilesModel::holdForSession(const QString& path, const QString& mark) {
    const auto id = static_cast<int>(ImportService::newRequestId());
    const auto answer = [this, id](const QString& refusal) {
        if (!refusal.isEmpty()) {
            readShared(true);
        }
        Q_EMIT sessionFileHeld(id, refusal);
    };
    const int row = m_shared ? rowSeen(path, mark) : -1;
    if (row < 0) {
        QMetaObject::invokeMethod(this, [answer]() { answer(SharedImports::changedText()); }, Qt::QueuedConnection);
    } else {
        m_shared->hold(m_rows.at(row).seen, answer);
    }
    return id;
}

void
ImportedFilesModel::cleanUpShared() {
    if (m_shared) {
        m_shared->cleanUp([this](bool changed) { readAfter(changed); });
    }
}

} // namespace dsd_qt
