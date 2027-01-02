// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the window says once about the lists that the programs share, and what was left out of them or lost
 * (<dsd-neo/app_control/library_notices.h>). On the window's own lists it says why they are not shared, when the program
 * asked for the library and there is a reason: that is so in this run, so it is not noted as told and comes at each start.
 *
 * For the window's thread. To note what was told, and to go on, wait for the lock between the programs as a save does.
 */
#ifndef DSD_NEO_SRC_UI_QT_LIBRARY_NOTICES_H_
#define DSD_NEO_SRC_UI_QT_LIBRARY_NOTICES_H_

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <vector>

namespace dsd_qt {

class SharedLists;

class LibraryNotices : public QObject {
    Q_OBJECT
    /** Whether the window works on the lists that the programs share. */
    Q_PROPERTY(bool shared READ shared CONSTANT)
    /** What the user has not seen in an earlier run, and has not put away in this one: a sentence each. */
    Q_PROPERTY(QStringList notices READ notices NOTIFY changed)
    /** Why the window works on its own lists, and what to do about it, also once it was dismissed; empty on the library,
     * and for no reason. */
    Q_PROPERTY(QString whyOwn READ whyOwn CONSTANT)
    /** Whether one of them is about something that lost or leftOut has. */
    Q_PROPERTY(bool leadsToLeftOut READ leadsToLeftOut NOTIFY changed)
    /** What was lost, a row each: what goOn() accepts. */
    Q_PROPERTY(QStringList lost READ lost NOTIFY changed)
    /** What was left out, a row each. */
    Q_PROPERTY(QStringList leftOut READ leftOut NOTIFY changed)
    /** What going on with what is here means, a sentence each; empty when there is nothing to go on from. */
    Q_PROPERTY(QStringList question READ question NOTIFY changed)
    /** The number of the question: another one each time that goOn() would accept something else. */
    Q_PROPERTY(int asked READ asked NOTIFY changed)
    /** That nothing is cleaned up meanwhile, and why; empty when it is. */
    Q_PROPERTY(QString paused READ paused NOTIFY changed)
    /** Why the last goOn() did not do all of it, or that the question became another one or the lists went; else empty. */
    Q_PROPERTY(QString refusal READ refusal NOTIFY refusalChanged)
    /** The folder of the lists, and those of the other lists that the recordings' folder is used with. */
    Q_PROPERTY(QString folder READ folder CONSTANT)
    Q_PROPERTY(QStringList otherFolders READ otherFolders NOTIFY changed)

  public:
    /** @param sharesWithVariable Whether DSD_NEO_CONFIG names the settings of this run. */
    explicit LibraryNotices(bool sharesWithVariable, QObject* parent = nullptr);

    bool
    shared() const {
        return m_lists != nullptr;
    }

    QStringList notices() const;

    QString
    whyOwn() const {
        return m_whyOwn;
    }

    bool leadsToLeftOut() const;

    QStringList
    lost() const {
        return m_lost;
    }

    QStringList
    leftOut() const {
        return m_leftOut;
    }

    QStringList question() const;

    int
    asked() const {
        return m_asked;
    }

    QString
    paused() const {
        return m_paused;
    }

    QString
    refusal() const {
        return m_refusal;
    }

    QString folder() const;
    QStringList otherFolders() const;

    /** @brief The user has seen all of notices: none comes again in a later run. They stay until dismiss(). When that
     * cannot be noted now they come once more then. */
    Q_INVOKABLE void seen();

    /** @brief seen(), and they go. */
    Q_INVOKABLE void dismiss();

    /** @brief Goes on with what is here, as question said it to the user, whose number was @p shown. Another one is not
     * agreed to. @return False with refusal; question is anew then. */
    Q_INVOKABLE bool goOn(int shown);

    /** @brief A new look at the sheet of leftOut: what was refused before is not said any more. */
    Q_INVOKABLE void forgetRefusal();

  Q_SIGNALS:
    void changed();
    void refusalChanged();

  private:
    void look();
    void take(const dsd_library::Pairing& data);
    void ask(const dsd_library::Damage& damage, const dsd_library::Pairing& data);
    void forget();
    void setRefusal(const QString& said);

    SharedLists* const m_lists; /* null on no library */
    const bool m_hasVariable;
    QString m_whyOwn;
    bool m_saysWhyOwn = false; /* among the notices, until it is dismissed */
    bool m_isKnown = false;    /* the lists were read once, so that the rest says something */
    std::vector<dsd_library::Owed> m_shown;
    std::vector<dsd_library::Owed> m_seen; /* in this run, and still on the screen */
    std::vector<dsd_library::Owed> m_away; /* put away in this run, also when that could not be noted */
    dsd_library::Pairing m_data;
    bool m_hasNewest = false; /* m_data is the answer of a goOn() that did not get the folder */
    dsd_library::Damage m_damage;
    int m_asked = 0;
    bool m_isAccepted = false; /* the losses were, by a goOn() that did not get the folder */
    QStringList m_lost;
    QStringList m_leftOut;
    QString m_paused;
    QString m_refusal;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_LIBRARY_NOTICES_H_ */
