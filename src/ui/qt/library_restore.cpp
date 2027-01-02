// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_restore.h"

#include <QByteArray>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/signal_search.h>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "app_prefs.h"
#include "backup_archive_rules.h"
#include "imported_files_model.h"
#include "platform_path.h"
#include "session_input_qt.h"
#include "settings_recovery.h"
#include "shared_lists.h"

namespace dsd_qt {

using dsd_library::AddPlan;
using dsd_library::Status;
using dsd_library::Store;

namespace {

/* How often both plans are made for one question, when what is here changes between them. */
constexpr int kTries = 3;

/* How many of each kind. */
QVariantMap
counts(std::size_t systems, std::size_t scan_lists, std::size_t profiles, std::size_t files) {
    return {{QStringLiteral("systems"), static_cast<int>(systems)},
            {QStringLiteral("scanLists"), static_cast<int>(scan_lists)},
            {QStringLiteral("profiles"), static_cast<int>(profiles)},
            {QStringLiteral("files"), static_cast<int>(files)}};
}

/* The library's sentence for @p status; empty for Ok. */
QString
said(Status status) {
    dsd_library::Saved saved;
    saved.status = status;
    return session_sentence(dsd_library::library_said(saved));
}

QVariantMap
failed(const char* error, const QString& text = QString()) {
    return {
        {QStringLiteral("ok"), false}, {QStringLiteral("error"), QLatin1String(error)}, {QStringLiteral("text"), text}};
}

QStringList
shown(const std::vector<std::string>& names) {
    QStringList out;
    std::transform(names.begin(), names.end(), std::back_inserter(out),
                   [](const std::string& name) { return QString::fromStdString(name); });
    return out;
}

/* The staged file @p path, which can hold keys; null when it cannot be read whole. */
QJsonDocument
staged_json(const QString& path) {
    QFile file(path);
    QByteArray bytes = file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    const bool read = file.error() == QFileDevice::NoError;
    const QJsonDocument document = read ? QJsonDocument::fromJson(bytes) : QJsonDocument();
    if (!bytes.isEmpty()) {
        DSD_SECURE_ZERO(bytes.data(), static_cast<std::size_t>(bytes.size()));
    }
    return document;
}

} // namespace

LibraryRestore::LibraryRestore(const QString& folder, const QString& root) : m_folder(folder), m_root(root) {}

/* The settings of the backup that are the window's own, and its frequencies: read and looked through before anything is
   replaced, so that a file that cannot be read is never taken for one with nothing in it. */
bool
LibraryRestore::readWindowPart() {
    const QJsonDocument settings = staged_json(m_folder + QStringLiteral("/prefs.json"));
    const QJsonDocument avoids = staged_json(m_folder + QStringLiteral("/avoids.json"));
    if (!settings.isObject() || !avoids.isArray() || avoids.array().size() > DSD_SEARCH_MAX_AVOIDS) {
        return false;
    }
    const QVariantList frequencies = avoids.array().toVariantList();
    std::vector<std::uint32_t> read;
    for (const QVariant& frequency : frequencies) {
        bool is_number = false;
        const qlonglong hz = frequency.toLongLong(&is_number);
        if (!is_number || hz <= 0 || hz > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        read.push_back(static_cast<std::uint32_t>(hz));
    }
    const QVariantMap all = settings.object().toVariantMap();
    for (const AppPrefs::KeySpec& key : AppPrefs::keyTable()) {
        const QString name = QLatin1String(key.name);
        if (key.portable && !key.shared && all.contains(name)) {
            m_ownSettings.insert(name, all.value(name));
        }
    }
    m_avoids = std::move(read);
    return true;
}

/* What the user has to know of each system that comes in. */
void
LibraryRestore::readSystems() {
    const QJsonDocument systems = staged_json(m_folder + QStringLiteral("/stores/saved_systems.json"));
    for (const auto& value : systems.array()) {
        const QJsonObject system = value.toObject();
        m_needRecording.push_back(backup::detail::needs_recording(system));
        m_haveExtras.push_back(backup::detail::has_extra_options(system));
    }
}

int
LibraryRestore::countAdded(const std::vector<bool>& which) const {
    if (which.size() != m_add.systems.size()) {
        return -1;
    }
    int count = 0;
    for (std::size_t i = 0; i < which.size(); ++i) {
        count += which[i] && m_add.systems[i] != dsd_library::Fate::Here ? 1 : 0;
    }
    return count;
}

QVariantMap
LibraryRestore::question() const {
    constexpr std::array<Store, 4> kStores = {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings};
    const bool damaged = std::any_of(kStores.begin(), kStores.end(), [this](Store store) {
        return m_library.state(store) == dsd_library::StoredRows::State::Damaged;
    });
    return {{QStringLiteral("adds"), counts(AddPlan::added(m_add.systems), AddPlan::added(m_add.scan_lists),
                                            AddPlan::added(m_add.profiles), AddPlan::added(m_add.files))},
            {QStringLiteral("here"), counts(AddPlan::here(m_add.systems), AddPlan::here(m_add.scan_lists),
                                            AddPlan::here(m_add.profiles), AddPlan::here(m_add.files))},
            {QStringLiteral("goes"), counts(m_replace.systems, m_replace.scan_lists, m_replace.profiles, 0)},
            {QStringLiteral("versions"),
             static_cast<int>(AddPlan::versions(m_add.systems) + AddPlan::versions(m_add.scan_lists)
                              + AddPlan::versions(m_add.profiles))},
            {QStringLiteral("recordings"), countAdded(m_needRecording)},
            {QStringLiteral("extras"), countAdded(m_haveExtras)},
            {QStringLiteral("addText"), said(m_add.status)},
            {QStringLiteral("replaceText"), said(m_replace.status)},
            {QStringLiteral("settingsUnread"), !m_windowPartRead},
            {QStringLiteral("addCutOff"), shown(m_add.cut_off_lists)},
            {QStringLiteral("replaceCutOff"), shown(m_replace.cut_off_lists)},
            {QStringLiteral("damaged"), damaged}};
}

QVariantMap
LibraryRestore::ask() {
    /* Nothing that was asked before holds from here on. */
    m_add = AddPlan();
    m_replace = dsd_library::ReplacePlan();
    if (!m_backup) {
        m_backup = dsd_library::read_backup(platform_path(m_folder).toStdString(), m_root.toStdString());
        if (!m_backup) {
            return failed("StagingFailed");
        }
        readSystems();
    }
    m_windowPartRead = m_windowPartRead || readWindowPart();
    AddPlan comes;
    dsd_library::ReplacePlan goes;
    // Both are of one reading: another program can save between the two.
    bool same = false;
    for (int tries = 0; tries < kTries && !same; ++tries) {
        comes = m_library.plan_add(*m_backup);
        const std::uint64_t seen = m_library.revision();
        goes = m_library.plan_replace(*m_backup);
        same = m_library.revision() == seen;
    }
    if (!same) {
        return failed("Library", said(Status::Busy));
    }
    if (comes.status != Status::Ok && goes.status != Status::Ok) {
        return failed("Library", said(comes.status));
    }
    m_add = std::move(comes);
    m_replace = std::move(goes);
    return {{QStringLiteral("ok"), true}, {QStringLiteral("question"), question()}};
}

QVariantMap
LibraryRestore::askedAgain(QVariantMap answer) {
    const QVariantMap now = ask();
    if (now.value(QStringLiteral("ok")).toBool()) {
        answer.insert(QStringLiteral("question"), now.value(QStringLiteral("question")));
    }
    return answer;
}

QVariantMap
LibraryRestore::add() {
    if (!m_backup || m_add.status != Status::Ok) {
        return askedAgain(failed("Library", said(m_add.status)));
    }
    const dsd_library::AddedAll done = m_library.add_all(*m_backup, m_add);
    /* It has what was agreed to only once files went in, which they do first. */
    const bool began = done.status != Status::Clash && done.plan.status == Status::Ok;
    const std::size_t files = began ? AddPlan::added(done.plan.files) : 0;
    const QVariantMap in = counts(done.systems, done.scan_lists, done.profiles, files);
    switch (done.status) {
        case Status::Ok: return {{QStringLiteral("ok"), true}, {QStringLiteral("in"), in}};
        case Status::Clash:
        case Status::OtherLibrary: return askedAgain(failed("Changed"));
        default: break;
    }
    if (!began) { /* nothing is here but what could not be put back */
        QVariantMap answer = failed("Library", said(done.status));
        answer.insert(QStringLiteral("leftFiles"), static_cast<int>(done.left.count));
        return askedAgain(answer);
    }
    const std::size_t came = done.systems + done.scan_lists + done.profiles;
    const std::size_t agreed =
        AddPlan::added(done.plan.systems) + AddPlan::added(done.plan.scan_lists) + AddPlan::added(done.plan.profiles);
    QVariantMap answer = failed(done.status == Status::MaybeSaved || came == agreed ? "Uncertain" : "Partly");
    answer.insert(QStringLiteral("in"), in);
    answer.insert(QStringLiteral("leftFiles"), static_cast<int>(done.left.count));
    return askedAgain(answer);
}

QVariantMap
LibraryRestore::replace() {
    if (!m_windowPartRead) {
        return askedAgain(failed("StagingFailed"));
    }
    if (!m_backup || m_replace.status != Status::Ok) {
        return askedAgain(failed("Library", said(m_replace.status)));
    }
    const dsd_library::ReplacedAll done = m_library.replace_all(*m_backup, m_replace);
    QVariantMap answer;
    switch (done.status) {
        case Status::Ok:
            return {{QStringLiteral("ok"), true},
                    {QStringLiteral("avoidsSaved"),
                     dsd_app_signal_search_avoids_replace(m_avoids.data(), m_avoids.size()) == 0}};
        case Status::Clash:
        case Status::OtherLibrary: return askedAgain(failed("Changed"));
        case Status::InUse:
            answer = failed("InUse");
            answer.insert(QStringLiteral("usedBy"), QString::fromStdString(done.used_by));
            return askedAgain(answer);
        case Status::Failed:
        case Status::MaybeSaved:
            answer = failed("NotReplaced", said(done.status));
            answer.insert(QStringLiteral("leftFiles"), static_cast<int>(done.left.count));
            return askedAgain(answer);
        default: return askedAgain(failed("Library", said(done.status)));
    }
}

bool
take_over_restore(const QVariantMap* own, AppPrefs* prefs, ImportedFilesModel* files) {
    if (SharedLists* const lists = SharedLists::instance()) {
        lists->readAgain(); // which also makes the profiles ready that came without what a start needs
    }
    files->readAgain();
    /* On a scratch copy of the settings file (settings_recovery.h) it lasts for this run alone. */
    return own == nullptr || (prefs->adoptOwn(*own) && !settings_recovery_scratch(settings_recovery_prefs_file_name()));
}

} // namespace dsd_qt
