// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_notices.h"

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QList>
#include <algorithm>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <string>
#include <utility>

#include "json_store.h"
#include "platform_path.h"
#include "session_input_qt.h"
#include "shared_lists.h"

namespace dsd_qt {

using dsd_library::Notice;
using dsd_library::Owed;
using dsd_library::Pairing;
using dsd_library::Program;
using dsd_library::Status;

namespace {

/* Whether @p all has it: each loss of it, if it is about some. */
bool
is_in(const std::vector<Owed>& all, const Owed& one) {
    return std::all_of(one.incidents.begin(), one.incidents.end(), [&all, &one](const std::string& incident) {
        return std::any_of(all.begin(), all.end(), [&one, &incident](const Owed& other) {
            return other.what == one.what && other.mark == one.mark
                   && std::find(other.incidents.begin(), other.incidents.end(), incident) != other.incidents.end();
        });
    });
}

QStringList
rows_of(const std::vector<std::string>& rows) {
    QStringList out;
    std::transform(rows.begin(), rows.end(), std::back_inserter(out), &QString::fromStdString);
    return out;
}

QString
shown_folder(const std::string& folder) {
    return QDir::toNativeSeparators(QString::fromStdString(folder));
}

QString
sentence_of(Status status) {
    dsd_library::Saved saved;
    saved.status = status;
    return session_sentence(dsd_library::library_said(saved));
}

} // namespace

LibraryNotices::LibraryNotices(bool sharesWithVariable, QObject* parent)
    : QObject(parent), m_lists(dsd_library::source() == DSD_APP_LISTS_LIBRARY ? SharedLists::instance() : nullptr),
      m_hasVariable(sharesWithVariable) {
    if (m_lists != nullptr) {
        m_lists->whenRead(this, [this] { look(); });
        look();
    } else if (dsd_library::has_asked()) {
        const dsd_library::OwnLists own = dsd_library::own_lists_said(dsd_library::obstacle());
        QStringList said;
        std::transform(own.said.begin(), own.said.end(), std::back_inserter(said), &session_sentence);
        m_whyOwn = said.join(QLatin1Char(' '));
        m_saysWhyOwn = !m_whyOwn.isEmpty() && !own.only_on_request;
    }
}

/* By the lists as they are shown. What could not be read just now says nothing, and what is known stays. Of lists that are
   not there any more nothing is so. */
void
LibraryNotices::look() {
    const Status reading = m_lists->shown().reading();
    if (reading == Status::Absent && m_isKnown) {
        forget();
        setRefusal(sentence_of(reading));
        Q_EMIT changed();
    }
    if (reading != Status::Ok) {
        return;
    }
    const bool wasKnown = std::exchange(m_isKnown, true);
    const int lastAsked = m_asked;
    // pair_folder() is never better than its first answer in this run, so it does not know who has come there since.
    take(m_hasNewest ? m_data
                     : dsd_library::pair_folder(platform_path(json_store_root()).toStdString(),
                                                dsd_managed_config_dir(), dsd_library::WasLoaded::Yes));
    if (!wasKnown || question().isEmpty()) {
        setRefusal(QString());
    } else if (lastAsked != m_asked && !(m_isAccepted && m_damage.empty())) {
        setRefusal(sentence_of(Status::Clash)); // a sheet can be open: what it asked is asked no more
    }
    Q_EMIT changed();
}

void
LibraryNotices::forget() {
    m_isKnown = false;
    m_asked++;
    m_damage = dsd_library::Damage();
    m_shown.clear();
    m_lost.clear();
    m_leftOut.clear();
    m_paused.clear();
}

/* What goOn() accepts from now on. */
void
LibraryNotices::ask(const dsd_library::Damage& damage, const Pairing& data) {
    if (!(damage == m_damage) || data.is != m_data.is || data.others != m_data.others) {
        m_asked++;
    }
    m_damage = damage;
    m_data = data;
}

/* All of it anew: nothing is kept that is not so any more. */
void
LibraryNotices::take(const Pairing& data) {
    const dsd_library::Library& library = m_lists->shown();
    ask(library.damage(), data);
    m_lost = rows_of(dsd_library::left_rows(dsd_library::LeftOut(), m_damage));
    m_leftOut = rows_of(dsd_library::left_rows(library.left_out(), dsd_library::Damage()));
    m_paused = session_sentence(
        dsd_library::owners_said(library.owners(m_data, dsd_library::OwnerUse::SystemsAndSettings), m_data));
    m_shown = library.owed(Program::Window, m_data, m_hasVariable, m_seen);
    m_shown.erase(
        std::remove_if(m_shown.begin(), m_shown.end(), [this](const Owed& one) { return is_in(m_away, one); }),
        m_shown.end());
}

QStringList
LibraryNotices::notices() const {
    QStringList out = m_saysWhyOwn ? QStringList{m_whyOwn} : QStringList();
    std::transform(m_shown.begin(), m_shown.end(), std::back_inserter(out),
                   [](const Owed& one) { return session_sentence(one.said); });
    return out;
}

bool
LibraryNotices::leadsToLeftOut() const {
    return std::any_of(m_shown.cbegin(), m_shown.cend(), [](const Owed& one) {
        return one.what == Notice::LeftOut || one.what == Notice::FilesLeft || one.what == Notice::Lost;
    });
}

QStringList
LibraryNotices::question() const {
    QStringList out;
    if (m_isKnown && (!m_damage.empty() || m_data.is != Pairing::Is::Ours)) {
        for (const dsd_session::Message& message : dsd_library::accept_said(m_damage, m_data)) {
            out.append(session_sentence(message));
        }
    }
    return out;
}

QString
LibraryNotices::folder() const {
    return m_lists != nullptr ? shown_folder(dsd_managed_config_dir()) : QString();
}

QStringList
LibraryNotices::otherFolders() const {
    QStringList out;
    std::transform(m_data.others.begin(), m_data.others.end(), std::back_inserter(out), shown_folder);
    return out;
}

void
LibraryNotices::seen() {
    std::vector<Owed> fresh;
    std::copy_if(m_shown.begin(), m_shown.end(), std::back_inserter(fresh),
                 [this](const Owed& one) { return !is_in(m_seen, one); });
    if (fresh.empty()) {
        return;
    }
    m_seen.insert(m_seen.end(), fresh.begin(), fresh.end());
    dsd_library::Library library;
    Status status = library.load();
    if (status == Status::Ok) {
        status = library.told(Program::Window, fresh).status;
    }
    if (status != Status::Ok) {
        LOG_WARN("That a notice about the shared lists was seen could not be noted: it comes once more.\n");
    }
}

void
LibraryNotices::dismiss() {
    seen();
    m_away.insert(m_away.end(), m_shown.begin(), m_shown.end());
    m_seen.clear();
    m_shown.clear();
    m_saysWhyOwn = false;
    Q_EMIT changed();
}

bool
LibraryNotices::goOn(int shown) {
    if (!m_isKnown) {
        return false;
    }
    if (shown != m_asked) {
        setRefusal(sentence_of(Status::Clash));
        return false;
    }
    dsd_library::Library library;
    dsd_library::WentOn went = dsd_library::go_on(&library, m_damage, m_data);
    setRefusal(went.done ? QString() : session_sentence(went.said));
    m_isAccepted = went.said.id == dsd_session::MessageId::LibraryAcceptFolder;
    if (went.done || m_isAccepted) {
        ask(m_damage, went.data); // of now: who is there, should that be the next question
        m_hasNewest = !went.done;
    }
    Q_EMIT changed();
    m_lists->readAgain(); // and look()
    return went.done;
}

void
LibraryNotices::forgetRefusal() {
    setRefusal(QString());
}

void
LibraryNotices::setRefusal(const QString& said) {
    if (said != m_refusal) {
        m_refusal = said;
        Q_EMIT refusalChanged();
    }
}

} // namespace dsd_qt
