// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The imported files that the window and the terminal program share, read and changed on a thread of its own.
 *
 * Only when the window works on the library (dsd_library::source()), which shares the files. The records beside the files
 * take the place of the window's index and journal then (<dsd-neo/app_control/import_list.h>).
 *
 * Everything that asks for the lock between the programs or reads more than one file happens on the one worker, in the
 * order it was asked for; each wait there has an end. The answers come on the Qt thread. ImportedFilesModel is the only
 * user, and what a sheet or a question is about is always a SharedImport, a file and a record as they were at one look,
 * never a place in a list.
 */

#ifndef DSD_NEO_SRC_UI_QT_SHARED_IMPORTS_H_
#define DSD_NEO_SRC_UI_QT_SHARED_IMPORTS_H_

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant> // IWYU pragma: keep -- the maps hold QVariants; some includers compare them.
#include <QVariantMap>
#include <atomic>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/runtime/import_record.h>
#include <functional>
#include <memory>

class QThreadPool;

namespace dsd_qt {

/** An import as it was at one look. */
struct SharedImport {
    dsd_app_import_entry entry = {};
    /** The file, with '/' on every system. */
    QString path;
    /** The same for every way to write the path (shared_import_key()). */
    QString key;
    /** What the user calls it. */
    QString name;
    /** Its library type; empty when the record cannot be read. */
    QString type;
    /** Which file and which record this is (shared_import_mark()). */
    QString mark;
    /** Usable rows; -1 when they could not be counted, so that nobody knows. */
    int accepted = 0;
    /** The rows that are not; at least one for a file that is none of its type. */
    int skipped = 0;

    [[nodiscard]] bool
    readable() const {
        return entry.state == DSD_APP_IMPORT_VALID;
    }
};

using SharedImportRef = std::shared_ptr<const SharedImport>;

/** @brief Whether @p a and @p b saw the same file with the same record. */
bool same_shared_import(const SharedImport& a, const SharedImport& b);

/** @brief Which file and which record @p seen is about, as a text to compare: another file or record, or the same
 * written to since, gets another one. */
QString shared_import_mark(const dsd_app_import_seen& seen);

/** @brief The same of what is at @p path now; empty when it cannot be told. Two looks and no lock. */
QString shared_import_mark_at(const QString& path);

/** @brief The name of the import at @p path below the config folder, however a saved system writes that path; empty
 * when it is no import's. */
QString shared_import_key(const QString& path);

/** @brief The import at @p path, written as a saved system may write it, as it is now, without its counts; null for
 * none. Two small reads and no lock. */
SharedImportRef shared_import_at(const QString& path);

/** What reading all imports came to. */
struct SharedListing {
    enum class Answer {
        Unchanged, /**< the folders are as they were at the last read */
        Read,
        Busy,  /**< another program holds the lock: worth another try */
        Failed /**< nobody knows what is there */
    };

    Answer answer = Answer::Failed;
    /** Only after Read, by path. */
    QList<SharedImportRef> imports;
};

/** The cancel of an import: it holds until the change begins. Asked by two threads. */
class ImportTurn {
  public:
    /** @brief Whether it is given up now, so that nothing of it happens. */
    bool
    cancel() {
        int state = kWaiting;
        return m_state.compare_exchange_strong(state, kCancelled);
    }

    /** @brief Whether the change may begin, or has: it was not given up, and cannot be any more. */
    bool
    begin() {
        int state = kWaiting;
        return m_state.compare_exchange_strong(state, kBegun) || state == kBegun;
    }

    bool
    cancelled() const {
        return m_state.load() == kCancelled;
    }

  private:
    static constexpr int kWaiting = 0;
    static constexpr int kBegun = 1;
    static constexpr int kCancelled = 2;
    std::atomic<int> m_state{kWaiting};
};

/** Who names an import that is to go, as the library said it for one question. Only SharedImports looks into it. */
struct SharedUsers;
using SharedUsersRef = std::shared_ptr<const SharedUsers>;

/** What came of asking who names an import, or of removing it. */
struct SharedAnswer {
    /**
     * "state" is one of:
     * - "ask": the question for the user, who has to agree before the import goes: "name", "path", "systems", "lists"
     *   (that take their targets from it), "fallbackLists" and "profiles", names all, "sites" (how many of the systems
     *   also stop being a RadioReference site), "places" (how many others lose the place they have from there), "held"
     *   (sentences about those who cannot let go), and "again" when others name it than those the user agreed to: "new"
     *   has their names, who also come first in each list. "otherLibrary": the whole library was replaced since.
     * - "removed".
     * - "refused": nothing goes now, or not all of it went; "message" says why.
     */
    QVariantMap answer;
    /** With "ask": who has to agree, for remove(). */
    SharedUsersRef users;
    /** Whether something went, or may have. */
    bool changed = false;
};

/** The files that a channel map or a target list names, for a new revision of its bundle, the folder
 * `imports/bundles/<bundle>/<revision>`. A revision goes in with the file that names it, and nothing in it is changed
 * afterwards: an update brings another one. The old one stays in the bundle's folder until the import is removed, which
 * takes that folder: nobody has to know who may still need a file in it. */
struct SharedCompanions {
    /** The bundle's folder: the one that the import has, or a new one. */
    QString bundle;
    /** The revision's in it, as the import names it. */
    QString revision;
    /** By their names in the revision. None: the import stands alone, or keeps the bundle it has. */
    QList<QPair<QString, QByteArray>> files;
};

/** One file to put in. */
struct SharedPut {
    QString type;
    /** What the user calls it. */
    QString name;
    QByteArray text;
    int accepted = 0;
    int skipped = 0;
    /** What the user saw and wants replaced; null for a new import. */
    SharedImportRef there;
    /** Paths nobody has yet that a new import must not take. */
    QStringList reserved;
    std::shared_ptr<ImportTurn> turn;
    /** The files that it names. With some of them a new import lies in its bundle, as @c file. */
    SharedCompanions companions;
    QString file;
    /** A refresh from RadioReference: the record that @c there is to have, whose rows are counted anew. Null for a file
     * of the user's own. */
    std::shared_ptr<const dsd_import_record> renewed;
};

/** What was made of RadioReference for one system or site: a talkgroup list, a channel map or both, which get one name
 * with one number. */
struct SharedPair {
    /** What both names begin with. */
    QString stem;
    /** Empty for none. */
    QByteArray group;
    QByteArray chan;
    dsd_import_record groupRecord = {};
    dsd_import_record chanRecord = {};
};

class SharedImports : public QObject {
    Q_OBJECT

  public:
    /** Called on the Qt thread, once, unless this is destroyed before. */
    using Listed = std::function<void(const SharedListing& now)>;
    /** The same, with the import's answer (ImportedFilesModel::beginImport()) and the list as it is after it. */
    using Changed = std::function<void(const QVariantMap& result, const SharedListing& now)>;
    using Answered = std::function<void(const SharedAnswer& answer)>;
    using Tidied = std::function<void(bool changed)>;

    /** How long the destructor waits for what is under way. A change that is stopped leaves whole files. */
    static constexpr int kStopWaitMs = 2000;

    explicit SharedImports(QObject* parent = nullptr);
    ~SharedImports() override;
    SharedImports(const SharedImports&) = delete;
    SharedImports& operator=(const SharedImports&) = delete;

    /** @brief Read the list; unless @p always, only when the folders' times are others than at the last read. */
    void read(bool always, Listed done);

    /** @brief Put @p what in with one change, over the import the user saw or under a free name. When the user's own
     * file went over one from RadioReference, or may have, the saved systems that named it before let go of its site;
     * one that could not be saved, or changed meanwhile, is "sitesKept" in the result. After a refresh they keep it, and
     * a text without a row that can be used is "unusable". */
    void put(const SharedPut& what, Changed done);

    /** @brief Put all of @p pairs in with one change, under free names, or nothing. "files" in the result has a map
     * with "path" and "mark" for each, in the order of @p pairs, a list before its map. */
    void putPairs(const QList<SharedPair>& pairs, const QStringList& reserved, const std::shared_ptr<ImportTurn>& turn,
                  Changed done);

    /** @brief Write the record of the talkgroup list that the decoder wrote at @p path. */
    void describe(const QString& path, Changed done);

    /** @brief Has the worker do @p job in its turn, for a test: something that takes as long as the test needs. */
    void besideForTest(const std::function<void()>& job);

    /** @brief Ask who names @p import. Nothing is changed. */
    void ask(const SharedImportRef& import, Answered done);

    /** @brief Remove the import of a question, with those of its users who can let go, if all is as that question said.
     * Else nothing is changed, and when it is about who names the file the answer is the next question. */
    void remove(const SharedUsersRef& agreed, Answered done);

    /** @brief Once after the start: the saved systems and scan lists let go of the imports it finds that they name and
     * whose files are certainly gone, and the records that nobody names go. All of what it finds or nothing until the
     * next start: when the imports or one of the stores cannot be read whole, when it cannot be told which file
     * somebody names, or when one that is gone is named by somebody who cannot let go. An import whose bundle is still
     * there is left alone. */
    void cleanUp(Tidied done);

    using Held = std::function<void(const QString& refusal)>;

    /** @brief Put @p import on the lease of the session that runs, if it is still what was seen. @p done has "" then,
     * and sends the command that names it, which finds it there and waits for nobody; else why nothing may be sent. It
     * is let go of when @p done returns, but for what the command holds by then. */
    void hold(const SharedImportRef& import, Held done);

    /** @brief What the user is told when the list cannot be read. */
    static QString readError();
    /** @brief The same after a change that worked: what is shown is the list of before. */
    static QString outdatedText();
    /** @brief What the user is told about a file that is not the one they saw any more. */
    static QString changedText();

  private:
    struct Worker;
    struct Link;

    template <class Job, class Done>
    void run(Job job, Done done);
    /** run() of what changes the imports, with the list as it is after it. */
    template <class Work>
    void change(Work work, Changed done);

    std::shared_ptr<Worker> m_worker;
    std::shared_ptr<Link> m_link;
    std::unique_ptr<QThreadPool> m_pool;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SHARED_IMPORTS_H_ */
