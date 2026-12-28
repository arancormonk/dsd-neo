// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "rr_saved_password.h"

#include "app_prefs.h"
#include "decoder_host.h"
#include "radio_reference_model.h"
#include "settings_recovery.h"
#include "ui_words.h"

namespace dsd_qt {

namespace {

/* One count for the process: an answer to an earlier engine's request, delivered to a newer one, matches nothing. */
int
next_request() {
    static int last = 0;
    return ++last;
}

} // namespace

RrSavedPassword::RrSavedPassword(DecoderHost* host, RadioReferenceModel* model, AppPrefs* prefs, QObject* parent)
    : QObject(parent), m_host(host), m_model(model), m_prefs(prefs) {
    if (host == nullptr || model == nullptr || prefs == nullptr || !host->savedPasswordSupported()) {
        return;
    }
    m_hostKeeps = true;
    m_supported = !settings_recovery_scratch(settings_recovery_prefs_file_name());
    m_recordExists = host->savedPasswordExists();
    /* Used during the call only: both scrub what they pass once it returns. */
    host->setSavedPasswordSink(
        [this](int request, int outcome, const QString& password) { onAnswer(request, outcome, password); });
    model->addVerifiedSink(this, [this](const QString& username, const QString& password, bool restored) {
        onVerified(username, password, restored);
    });
    connect(model, &RadioReferenceModel::passwordChanged, this, &RrSavedPassword::onPasswordChanged);
    connect(prefs, &AppPrefs::rrUsernameChanged, this, &RrSavedPassword::onUsernameChanged);
    if (!m_supported) {
        return;
    }
    m_loadUsername = prefs->rrUsername();
    if (m_loadUsername.isEmpty()) {
        /* No account, as after restoring a backup made without one: nothing may outlive it. */
        if (m_recordExists) {
            removeRecord();
        }
        return;
    }
    if (m_recordExists) {
        m_loadRequest = next_request();
        m_loadWanted = true;
        host->loadSavedPassword(m_loadRequest, m_loadUsername);
    }
}

RrSavedPassword::~RrSavedPassword() {
    if (!m_hostKeeps) {
        return;
    }
    if (m_host) {
        m_host->setSavedPasswordSink(nullptr);
    }
    if (m_model) {
        m_model->removeVerifiedSink(this);
    }
}

QString
RrSavedPassword::problemText() const {
    switch (m_problem) {
        case NotSaved: return tr("This device could not save the password safely, so it was not saved.");
        case NotRead: return tr("The saved password could not be read. Enter it again, or forget it.");
        case NotDeleted:
            return ui_words(tr("The saved password could not be deleted. Tap Forget password to try again."),
                            tr("The saved password could not be deleted. Click Forget password to try again."));
        case NoProblem: break;
    }
    return {};
}

void
RrSavedPassword::setRemember(bool on) {
    if (!m_hostKeeps || on == m_remember) {
        return;
    }
    if (!on) {
        m_remember = false;
        removeRecord();
        Q_EMIT changed();
        return;
    }
    if (!m_supported) {
        return;
    }
    m_remember = true;
    m_loadWanted = false;
    m_problem = NoProblem;
    if (m_model) {
        m_model->passVerifiedCredentials([this](const QString& username, const QString& password, bool restored) {
            onVerified(username, password, restored);
        });
    }
    Q_EMIT changed();
}

void
RrSavedPassword::forget() {
    if (!m_hostKeeps) {
        return;
    }
    m_remember = false;
    removeRecord();
    if (m_model) {
        m_model->clearPassword();
    }
    Q_EMIT changed();
}

void
RrSavedPassword::fieldTouched() {
    m_loadWanted = false;
}

/* The host drops the work asked for before this, so no answer to it is waited for. */
void
RrSavedPassword::removeRecord() {
    m_loadRequest = 0;
    m_saveRequest = 0;
    m_loadWanted = false;
    m_savingHeld = false;
    m_inUse = false;
    const bool gone = m_host.isNull() || m_host->forgetSavedPassword();
    m_recordExists = !gone;
    m_problem = gone ? NoProblem : NotDeleted;
}

void
RrSavedPassword::onVerified(const QString& username, const QString& password, bool restored) {
    (void)restored;
    if (!m_remember || !m_supported || m_inUse || !m_host || !m_prefs || username != m_prefs->rrUsername()) {
        return;
    }
    if (m_saveRequest != 0 && m_savingHeld) {
        return; /* this very password is on its way */
    }
    m_saveRequest = next_request();
    m_savingHeld = true;
    m_host->savePassword(m_saveRequest, username, password);
}

void
RrSavedPassword::onAnswer(int request, int outcome, const QString& password) {
    if (request == 0) {
        return;
    }
    if (request == m_loadRequest) {
        m_loadRequest = 0;
        onLoaded(outcome, password);
    } else if (request == m_saveRequest) {
        m_saveRequest = 0;
        onSaved(outcome);
    }
}

void
RrSavedPassword::onLoaded(int outcome, const QString& password) {
    const bool wanted = m_loadWanted;
    m_loadWanted = false;
    if (outcome == DecoderHost::SavedPasswordLoaded) {
        if (wanted && m_model) {
            m_restoring = true;
            const bool restored = m_model->restorePassword(m_loadUsername, password);
            m_restoring = false;
            /* Asked of the model again: what restoring set off may already have forgotten or replaced it. */
            if (restored && m_model && m_model->passwordRestored()) {
                m_inUse = true;
                m_remember = true;
            }
        }
    } else if (outcome == DecoderHost::SavedPasswordUnavailable) {
        m_problem = NotRead;
    } else if (outcome == DecoderHost::SavedPasswordNotRemoved) {
        m_problem = NotDeleted;
    } else {
        m_recordExists = m_host && m_host->savedPasswordExists();
    }
    Q_EMIT changed();
}

void
RrSavedPassword::onSaved(int outcome) {
    if (outcome == DecoderHost::SavedPasswordSaved) {
        m_recordExists = true;
        m_inUse = m_savingHeld;
        m_problem = NoProblem;
    } else {
        m_recordExists = m_host && m_host->savedPasswordExists();
        m_problem = NotSaved;
    }
    m_savingHeld = false;
    Q_EMIT changed();
}

void
RrSavedPassword::onPasswordChanged() {
    if (m_restoring) {
        return;
    }
    m_loadWanted = false;
    m_savingHeld = false;
    if (m_inUse) {
        m_inUse = false;
        Q_EMIT changed();
    }
}

void
RrSavedPassword::onUsernameChanged() {
    if (!m_supported) {
        /* Typed into a scratch copy of the settings (#828): the account the record is for has not changed. */
        return;
    }
    /* Asked of the host even with no record known: a save may be on its way. */
    removeRecord();
    Q_EMIT changed();
}

} // namespace dsd_qt
