// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_owners.h"

#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QList>
#include <QString>
#include <QtGlobal>
#include <array>
#include <cerrno>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "json_store.h"
#include "platform_path.h"
#include "recording_store.h"
#include "session_input_qt.h"
#include "shared_lists.h"

namespace dsd_qt {

namespace {

using dsd_library::OwnerUse;

constexpr OwnerUse kUse = OwnerUse::SystemsAndSettings;

/* Whose the window's data folder is now: another program can have noted itself there since the last pass. The library
   notes it there, so this is asked only on it. */
dsd_library::Pairing
data_folder() {
    const QString folder = QFileInfo(json_store_path(QStringLiteral("shared-with"))).path();
    return dsd_library::pair_folder(platform_path(folder).toStdString(), dsd_managed_config_dir(),
                                    dsd_library::WasLoaded::No, std::uint64_t{dsd_library::Library::kWaitMs} * 1000000);
}

/* Says once in a run for each file why nothing is cleaned up. */
void
say_once(const std::string& path, int error) {
    static std::mutex mutex;
    static std::set<std::string> said;
    const std::lock_guard<std::mutex> lock(mutex);
    if (said.insert(path).second) {
        LOG_ERROR(
            "No recording over the storage limit and no unused replay copy is removed: a file that is played cannot "
            "be looked at: %s: %s\n",
            path.c_str(), std::strerror(error));
    }
}

using Hold = std::shared_ptr<void>;

/* What keeps the other programs away while what @p library had at @p seen holds; null when it does not. */
Hold
hold_owners(const dsd_library::Library& library, const dsd_library::Pairing& data, std::uint64_t seen) {
    auto lock = std::make_shared<dsd_library::OwnersLock>();
    return library.owners_hold(data, kUse, seen, lock.get()) ? Hold(std::move(lock)) : Hold();
}

class SharedRecordingLimit : public RecordingLimitOwner {
  public:
    bool
    read() override {
        m_data = data_folder();
        const bool told = m_library.recording_protection(m_data, &m_protection);
        m_seen = m_library.revision();
        m_loose.clear();
        if (told) {
            dsd_library::RecordingProtection composed = m_protection;
            for (std::string& path : composed.played) {
                path = composed_path(QString::fromStdString(path)).toStdString();
            }
            m_loose = dsd_library::loose_names(composed);
        }
        return told;
    }

    bool
    changed() const override {
        return m_library.changed(false);
    }

    qint64
    bytes() const override {
        return m_protection.limit;
    }

    bool
    look(QList<dsd_file_object_t>* files) const override {
        for (const std::string& path : m_protection.played) {
            std::array<char, 4096> opened = {};
            if (dsd_path_expand_user(path.c_str(), opened.data(), opened.size()) != 0) {
                say_once(path, ENAMETOOLONG);
                return false;
            }
            for (const char* const form : {path.c_str(), static_cast<const char*>(opened.data())}) {
                dsd_file_object_t file = {};
                if (dsd_path_object(form, &file) == 0) {
                    files->append(file);
                } else if (errno != ENOENT && errno != ENOTDIR) {
                    say_once(path, errno);
                    return false;
                }
            }
        }
        return true;
    }

    bool
    keepsName(const QString& path) const override {
        return !m_loose.empty() && m_loose.count(dsd_library::loose_name(composed_path(path).toStdString())) != 0;
    }

    Hold
    hold() const override {
        return hold_owners(m_library, m_data, m_seen);
    }

  private:
    dsd_library::Library m_library; /* its own: this is for another thread than the window's */
    dsd_library::Pairing m_data;
    dsd_library::RecordingProtection m_protection;
    std::set<std::string> m_loose;
    std::uint64_t m_seen = 0;
};

} // namespace

SharedOwners::SharedOwners(bool saved) {
    if (const SharedLists* const lists = SharedLists::instance()) {
        m_library = saved ? &lists->saves() : &lists->shown();
        m_data = data_folder();
        m_certain = m_library->owners(m_data, kUse) == dsd_library::Owners::Certain;
        m_seen = m_library->revision();
    } else if (!saved) {
        m_certain = own_systems_are_complete();
    }
}

bool
SharedOwners::remove(const QString& uid, const std::function<void()>& removal) const {
    const Hold hold = m_library != nullptr && m_certain ? hold_owners(*m_library, m_data, m_seen) : Hold();
    // By the very records that are held now: another change can have brought it back since it was removed.
    if (m_library != nullptr && (!hold || m_library->find(dsd_library::Store::Systems, to_text(uid)) != nullptr)) {
        return false;
    }
    removal();
    return true;
}

bool
own_systems_are_complete() {
    if (!dsd_library::has_asked() || SharedLists::instance() != nullptr) {
        return true;
    }
    constexpr int kMost = 99; // as many as the store keeps
    for (int n = 1; n <= kMost; n++) {
        const QString kept = json_store_path(QStringLiteral("saved_systems.json.unreadable-%1").arg(n));
        if (dsd_path_exists_nofollow(platform_path(kept).constData()) != 0) { // or nobody can tell
            LOG_WARN("Nothing that seems to belong to no saved system is removed while there may be %s.\n",
                     qUtf8Printable(QDir::toNativeSeparators(kept)));
            return false;
        }
    }
    return true;
}

std::unique_ptr<RecordingLimitOwner>
shared_recording_limit() {
    return SharedLists::instance() != nullptr ? std::make_unique<SharedRecordingLimit>() : nullptr;
}

} // namespace dsd_qt
