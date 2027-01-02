// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A start of the window from records of the library that the programs share: no file of it becomes another one from
 * before anything is made for it, and the records are looked at again right before the host gets it.
 */
#ifndef DSD_NEO_SRC_UI_QT_SHARED_START_H_
#define DSD_NEO_SRC_UI_QT_SHARED_START_H_

#include <QHash>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace dsd_library {
enum class Store;
struct Saved;
struct UsedRecord;
} // namespace dsd_library

namespace dsd_qt {

class DecoderHost;

/** Why a start is refused, for the user; empty for none. */
struct StartRefusal {
    QString text;
    /** The system, or the list, that it is about: for a system in a list, that list. Empty when it is about all. */
    QString uid;
    /** One of the records is another one now, or is gone: nothing is wrong with the lists. */
    bool changed = false;

    /** @brief The text for a start of @p lists: with the name of the one that it is about when there are several. */
    QString saidOf(const QVariantList& lists) const;
};

/**
 * For one start, on the window's thread, and one at a time: what hears of a start can ask for another before it is over.
 * On the window's own lists it does nothing and refuses nothing. A start without a record (Explore, a search) is refused
 * for another start alone.
 *
 *     auto shared = SharedStart::ofSystem(system);                 each record that the start is made from
 *     if (!shared->begin(host, &refusal)) ...                      before anything else about the start is decided
 *     if (!(refusal = shared->holds()).text.isEmpty()) ...         once all is known that the recording folder needs
 *     shared->end(started);                                        without it, its own end gives the files back
 *
 * The screens begin a start before they look at it: it lies here (keep()) until the start itself takes it (take()).
 */
class SharedStart {
  public:
    SharedStart();
    ~SharedStart();
    SharedStart(const SharedStart&) = delete;
    SharedStart& operator=(const SharedStart&) = delete;

    /** @brief A start of the saved system @p record, as its model gave it ("opened"). One without that is refused, for
     * nobody can tell whether it is still so; one without an id is no record. */
    static std::unique_ptr<SharedStart> ofSystem(const QVariantMap& record);
    /** One that gives the record with an id as its model has it, empty for none. */
    using RecordOf = std::function<QVariantMap(const QString& uid)>;
    /** @brief A start of @p lists with what their entries name that are switched on, each once: the systems, and the
     * decryption profiles that are used for them. What there is no @p system_of or @p profile_of for is left out. */
    static std::unique_ptr<SharedStart> ofLists(const QVariantList& lists, const RecordOf& system_of,
                                                const RecordOf& profile_of);

    /**
     * @brief The start is made from @p record of @p store too, which another one of them names: @p owner is
     * StartRefusal::uid for it. Each record counts once; one without an id is none, and one that no model gave is refused.
     *
     * Before begin(), or after it for one that is found only then: look() says at once whether it is still so, and nothing
     * is to be decided by it before. holds() looks at it with the others.
     */
    void use(dsd_library::Store store, const QVariantMap& record, const QString& owner);
    /** @brief use() of the one with the id @p uid, empty for none. @p record gives it; when its model has none, the start
     * is refused if the library has one. The lists are read again first when not all profiles could be read before. */
    void useNamed(dsd_library::Store store, const QString& uid, const RecordOf& record, const QString& owner);

    /**
     * @brief Once the host takes a start, every shared file counts as used by the session from here on, and the records are
     * looked at. It waits a quarter of a second for other programs, and as long again for the look. A start without a
     * record asks the host alone.
     *
     * @return False when it does not start, and @p refusal says why. Empty is busy: @p host has a session that has not
     * ended, which keeps its files, or another start is under way. It is told as a start that the host did not take, and
     * the host can be gone by then.
     */
    bool begin(DecoderHost* host, StartRefusal* refusal);

    /** @brief Whether each record is still what the start was made from. @return Why not; else empty. */
    StartRefusal holds() const;

    /** @brief The same at any other time: after a use() that came late, and for a start that has not begun, since a session
     * runs that it would take the place of. */
    StartRefusal look() const;

    /** @brief The host was asked. What it @p started has the files then and gives them back when it ends. */
    void end(bool started);

    /** @brief Keeps @p begun for the start that comes next; null lets go of one that none has taken. */
    static void keep(std::unique_ptr<SharedStart> begun);
    /** @brief The one that was kept, once, when it is for the same as @p asked, by the ids of what is started; else null. */
    static std::unique_ptr<SharedStart> take(const SharedStart& asked);

  private:
    /* Notes @p owner for the record @p uid of @p store. False when that is counted already. */
    bool isNew(dsd_library::Store store, const QString& uid, const QString& owner);
    dsd_library::Saved lookAtRecords() const;

    QStringList m_subject; /* the ids of the system or the lists that it starts */
    std::vector<dsd_library::UsedRecord> m_used;
    /* By the store and the id of a record, StartRefusal::uid for it: of those that are named and the window does not show
       too. */
    QHash<QString, QString> m_owners;
    std::vector<std::pair<dsd_library::Store, QString>> m_missing; /* those */
    bool m_hasRead = false;                                        /* the lists, for the profiles */
    bool m_underWay = false;                                       /* this is the start that others wait for */
    bool m_begun = false;                                          /* and it has the files */
};

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Called right before holds() looks, for what another program does meanwhile; empty for none. */
void shared_start_before_last_look_for_test(std::function<void()> hook);
#endif

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_START_H_ */
