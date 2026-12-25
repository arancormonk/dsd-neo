// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief "Remember password" for the RadioReference sign-in (#1160): when to save, load and forget it.
 *
 * The platform host keeps the password, encrypted and bound to its username (DecoderHost::savePassword()); a host that
 * cannot offers nothing here. The rules:
 *
 * - The record is the setting: there is no preference beside it. A record that opened for the stored username turns
 *   Remember on, and so does the person; anything unreadable, damaged or another account's leaves it off.
 * - Only credentials RadioReference accepted are saved, and only while Remember is on.
 * - Turning Remember off, forget() and a changed username remove the record at once.
 * - Nothing here gives QML a password.
 */

#ifndef DSD_NEO_SRC_UI_QT_RR_SAVED_PASSWORD_H_
#define DSD_NEO_SRC_UI_QT_RR_SAVED_PASSWORD_H_

#include <QObject>
#include <QPointer>
#include <QString>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.

namespace dsd_qt {

class AppPrefs;
class DecoderHost;
class RadioReferenceModel;

/** @brief The `rrSavedPassword` context object; see the file comment. */
class RrSavedPassword : public QObject {
    Q_OBJECT
    /* Whether Remember can be offered: the host keeps passwords, and the settings are not on a scratch copy (#828),
     * whose username may not be the account's. */
    Q_PROPERTY(bool supported READ supported CONSTANT)
    /* An accepted sign-in will be saved, or has been. */
    Q_PROPERTY(bool remember READ remember NOTIFY changed)
    /* There is a record on the device, in use or not: what Forget password is for. */
    Q_PROPERTY(bool recordExists READ recordExists NOTIFY changed)
    /* The password held now is the saved one. */
    Q_PROPERTY(bool inUse READ inUse NOTIFY changed)
    /* What last went wrong, for the person; empty for nothing. */
    Q_PROPERTY(QString problemText READ problemText NOTIFY changed)
    /* The record could not be removed: the form stays up, and Forget password on offer, until it is. */
    Q_PROPERTY(bool notDeleted READ notDeleted NOTIFY changed)

  public:
    enum Problem {
        NoProblem = 0,
        NotSaved,  /**< The platform could not keep it safely, so it did not. */
        NotRead,   /**< It could not be opened now; it is still there. */
        NotDeleted /**< The record could not be removed: forget() again. */
    };

    /** Installs itself as @p host's saved-password sink and as a verified sink of @p model, and asks for the record. */
    RrSavedPassword(DecoderHost* host, RadioReferenceModel* model, AppPrefs* prefs, QObject* parent = nullptr);
    ~RrSavedPassword() override;

    RrSavedPassword(const RrSavedPassword&) = delete;
    RrSavedPassword& operator=(const RrSavedPassword&) = delete;

    bool
    supported() const {
        return m_supported;
    }

    bool
    remember() const {
        return m_remember;
    }

    bool
    recordExists() const {
        return m_recordExists;
    }

    bool
    inUse() const {
        return m_inUse;
    }

    Problem
    problem() const {
        return m_problem;
    }

    QString problemText() const;

    bool
    notDeleted() const {
        return m_problem == NotDeleted;
    }

    /**
     * @brief Turn Remember on or off. On saves the held credentials now if RadioReference has accepted exactly them,
     *        else the next it accepts. Off removes the record; the password stays held for this run.
     */
    Q_INVOKABLE void setRemember(bool on);

    /** @brief Remove the record, turn Remember off and drop the held password. */
    Q_INVOKABLE void forget();

    /** @brief The person has started on the sign-in form: a record still being opened no longer fills it. */
    Q_INVOKABLE void fieldTouched();

  Q_SIGNALS:
    void changed();

  private:
    void removeRecord();
    void onVerified(const QString& username, const QString& password, bool restored);
    void onAnswer(int request, int outcome, const QString& password);
    void onLoaded(int outcome, const QString& password);
    void onSaved(int outcome);
    void onPasswordChanged();
    void onUsernameChanged();

    QPointer<DecoderHost> m_host;
    QPointer<RadioReferenceModel> m_model;
    QPointer<AppPrefs> m_prefs;
    bool m_hostKeeps = false;
    bool m_supported = false;
    bool m_remember = false;
    bool m_recordExists = false;
    bool m_inUse = false;
    Problem m_problem = NoProblem;
    /* The requests whose answers still count; 0 for none. */
    int m_loadRequest = 0;
    int m_saveRequest = 0;
    /* The username the load was for, and whether its password may still be used. */
    QString m_loadUsername;
    bool m_loadWanted = false;
    /* The password being saved is still the one held. */
    bool m_savingHeld = false;
    /* restorePassword() is running: its passwordChanged() is this object's own. */
    bool m_restoring = false;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RR_SAVED_PASSWORD_H_ */
