// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Library of imported CSV files (channel maps, talkgroups, keys, P25 band plans, radio IDs), persisted as JSON.
 *
 * The wizard's pickers and the imports screen share this model: importing copies
 * the picked document into a private staging folder on the import worker
 * (ImportService), dry-run validates it there for row counts, then publishes it
 * into durable app storage on the Qt thread and records one library row per
 * stored file. Saved systems reference stored paths, so one file can serve
 * several systems.
 *
 * While the window shares its files with the terminal program (shared()), the rows are the records beside the files in
 * `<config dir>/imports`, and there is neither an index nor a journal. The two ways part in load, commit and remove;
 * the shared one is in imported_files_shared.cpp, over SharedImports.
 */

#ifndef DSD_NEO_SRC_UI_QT_IMPORTED_FILES_MODEL_H_
#define DSD_NEO_SRC_UI_QT_IMPORTED_FILES_MODEL_H_

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <functional>
#include <memory>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>

class QByteArray;
class QTimer;

namespace dsd_qt {
struct BundleRevisions;
struct LibraryFile;

class DecoderHost;
class ImportService;
class ImportTurn;
class SharedImports;
struct ImportJob;
struct ImportProbe;
struct SharedAnswer;
struct SharedImport;
struct SharedListing;
struct SharedPair;
struct SharedPut;
struct SharedUsers;

class ImportedFilesModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /** Whether an import this model began has not finished yet. */
    Q_PROPERTY(bool importing READ importing NOTIFY importingChanged)
    /** Changes with every change to the library, a replaced file's counts included; bind entriesForType() to it. */
    Q_PROPERTY(int revision READ revision NOTIFY entriesChanged)
    /** Whether the terminal program has the same files. For as long as the program runs. */
    Q_PROPERTY(bool shared READ shared CONSTANT)
    /** Whether the rows are known: they are not until shared files were read for the first time. */
    Q_PROPERTY(bool listed READ isListed NOTIFY readStateChanged)
    /** Why shared files could not be read the last time, as a sentence; the rows are those of before. Else empty. */
    Q_PROPERTY(QString readError READ readError NOTIFY readStateChanged)
    /** What a list with no rows says of itself: readError, or that it is being read for the first time. Else empty. */
    Q_PROPERTY(QString listNote READ listNote NOTIFY readStateChanged)
    /** What the user is told about a shared file that is not the one they saw any more. */
    Q_PROPERTY(QString changedText READ changedText CONSTANT)

  public:
    /* Append new roles; never insert. A delegate that binds by number would
     * silently start reading a different column. */
    enum Roles {
        NameRole = Qt::UserRole + 1,
        PathRole,       // absolute stored path; the row's identity
        TypeRole,       // "chan" | "group" | "keysDec" | "keysHex" | "p25Bandplan" | "src"
        ImportedAtRole, // seconds since epoch
        AcceptedRole,   // usable rows at the last validation
        SkippedRole,    // malformed rows at the last validation
        OriginRole,     // "" for a picked file, "radioreference" for a generated one
        RrSidRole,      // RadioReference system id
        RrKindRole,     // "group" | "chan"
        RrSiteIdsRole,  // every selected siteId, comma-joined - what a refresh matches on
        UnreadableRole  // a shared file whose record cannot be read: it has no type, and can only be removed
    };

    /**
     * @brief The library, importing through @p imports, the app's one import worker.
     *
     * The service may be destroyed first (the app's is); the model never calls it from its destructor.
     */
    ImportedFilesModel(DecoderHost* host, ImportService* imports, QObject* parent = nullptr);
    /** @brief The library with an import worker of its own, copying through @p host's transport (tests, fixtures). */
    explicit ImportedFilesModel(DecoderHost* host, QObject* parent = nullptr);
    ~ImportedFilesModel() override;

    /** How a replace moves its staged copy over the stored file: 0, else -1 with errno set. */
    using ReplaceFile = std::function<int(const QString& staged, const QString& path)>;
    /** @brief Replace how a replace moves its file (tests: a move that fails, or does something first). */
    void setReplaceFile(ReplaceFile replaceFile);

    /** How a failed batch adopt takes back a file it published: true once the file is gone. */
    using RemoveFile = std::function<bool(const QString& path)>;
    /** @brief Replace how a failed batch adopt removes its files (tests: a removal that fails). */
    void setRemoveFile(RemoveFile removeFile);

    /** What must let go of a library file's old meaning once the user's own bytes replaced it; false: it could not. */
    using AfterUserReplace = std::function<bool(const QString& path)>;
    /**
     * @brief Run @p hook with the stored path after an update (Update from file) of a RadioReference file installed the
     * user's bytes, or may have (`untold`); never for a refresh, for a file without RadioReference provenance, nor for
     * an update that left the file as it was, whatever refused it. False leaves the update in place and is told in its
     * result: `sitesKept`, or in an untold one's detail. A program that ends between the move and the hook leaves the
     * file marked as the user's own and what names it as it was, until an edit of its tuning or files. Nothing tries
     * again at a start: a system can name a user's own file and have its site all the same (its key list, a talkgroup
     * list saved from a session), and no store tells the two apart. qt_ui.cpp points it at
     * SavedSystemsModel::invalidatePathProvenance(). Not run for shared files, whose systems are the library's:
     * SharedImports::put() has those let go.
     */
    void setAfterUserReplace(AfterUserReplace hook);

    /** @brief What is added when nobody can tell whether a file was replaced and its systems could not be saved. */
    static QString sitesKeptText();

    /** @brief Every library row type the model can validate; a row of any other type cannot be used. */
    static QStringList knownTypes();

    /** @brief The folder the library stores its copies in; every row's file, bundles included, lies below it. Empty when
     * this run has no lists at all (DSD_APP_LISTS_NONE). */
    static QString libraryRoot();

    /**
     * @brief Dry-run validate @p path as @p type; false when it cannot be parsed.
     *
     * The rule every library row passed when it was imported (a file with no usable row still passes, with
     * @p accepted 0, except a key file, which its loader refuses: dsd_csv_admit_key_file()). A backup restore runs it
     * on each staged library file before staging is accepted.
     */
    static bool validate(const QString& path, const QString& type, int* accepted, int* skipped,
                         QString* detail = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int
    count() const {
        return static_cast<int>(m_rows.size());
    }

    bool
    importing() const {
        return !m_inFlight.isEmpty();
    }

    int
    revision() const {
        return static_cast<int>(m_revision & 0x7fffffffU);
    }

    /** @brief Whether these are the files that the programs share: whether this run works on the library
     *         (dsd_library::source() as this was made). One can share and work on its own lists all the same, when it
     *         could not make the library. One without lists of either kind has no imports: none is shown, which readError()
     *         says, and none is changed, those of its own included. */
    bool
    shared() const {
        return m_shared != nullptr;
    }

    bool
    isListed() const {
        return m_listed;
    }

    QString
    readError() const {
        return m_readError;
    }

    QString listNote() const;
    static QString changedText();

    /**
     * @brief Whether at @p path is still the file with the record that @p mark is of, which get(), entriesForType() and
     * an import's result have as "mark". Asked of the disk, not of the list, which is read again when it is not. An
     * empty mark is of no file. Always true for files that are not shared.
     */
    Q_INVOKABLE bool isStill(const QString& path, const QString& mark);
    /** @brief Shared files: the row that has @p path and @p mark if that isStill(); else -1. */
    Q_INVOKABLE int rowStill(const QString& path, const QString& mark);
    /** @brief isStill() of all that was picked in a form: @p picked has a map with "path" and "mark" for each field
     * that the user chose a file for. */
    Q_INVOKABLE bool arePicked(const QVariantMap& picked);
    /** @brief The mark of the shared file at @p path as it is listed; empty for none. */
    Q_INVOKABLE QString markOf(const QString& path) const;
    /** @brief The shared import at @p path as it is on the disk now, as arePicked() takes it: a map with "path" and
     * "mark", and with its "type" and "origin" as get() has them. Empty for none. */
    Q_INVOKABLE QVariantMap pickNow(const QString& path) const;

    /**
     * @brief Shared files: @p viewer shows them from now on, or with @p on false not any more. They are read then, and
     * again once a second when something changed, until the last viewer is done or gone. Else nothing: no other program
     * changes them.
     */
    Q_INVOKABLE void watch(QObject* viewer, bool on);

    /** @brief Shared files: other ones are there by now. What is shown is out of date until they are read, which begins
     * here. Else nothing. */
    void
    readAgain() {
        if (m_shared) {
            readAfter(true);
        }
    }

    /**
     * WP-D1: generate an app-owned destination without registering or writing a file. The path stays reserved while
     * its Save talkgroup list request lasts, so no import takes its name: until registerTalkgroupList() hands the name
     * to its row or releaseTalkgroupListPath() gives it back when the request ends.
     */
    Q_INVOKABLE QString newTalkgroupListPath() const;
    /**
     * Register a successfully exported list in place; the engine keeps writing this path. False, with no row added,
     * when the library cannot be saved; the file stays where it is. A registered path is no longer reserved: its row
     * holds the name from then on. False for shared files, which describeTalkgroupList() registers.
     */
    Q_INVOKABLE bool registerTalkgroupList(const QString& path);
    /**
     * registerTalkgroupList() for shared files, which can have to wait for another program: writes the record beside
     * the list that the decoder wrote. talkgroupListDescribed() answers it once.
     */
    Q_INVOKABLE void describeTalkgroupList(const QString& path);
    /** @brief SharedImports::besideForTest(). */
    void besideForTest(const std::function<void()>& job);
    /**
     * Give back a newTalkgroupListPath() name whose request ended with no row for it (issue #903): its export failed
     * or was never queued, its result was not received, a new request replaced it, or Imports could not record it.
     */
    Q_INVOKABLE void releaseTalkgroupListPath(const QString& path);
    /**
     * Whether row @p row's file came from RadioReference (its origin, or a RadioReference system id): the one rule an
     * update in place and a removal read. False for a row out of range.
     */
    Q_INVOKABLE bool fromRadioReference(int row) const;

    /**
     * @brief Import a picked document: copied and checked on the import worker, published on the Qt thread.
     *
     * @param reference   The picker's reference (a file:// URL, a path, or an Android content URI).
     * @param fileName    The picker's name hint; the provider's own name for the document wins over it.
     * @param type        The library type to import it as.
     * @param companions  A bundle's companion choices (channel maps and target lists).
     * @param replacePath The stored path of the row to replace, or empty for a new row. It is taken when the pick
     *                    is asked for, never a row index: rows can go while a picker is up (issue #829), and a path
     *                    no row holds any more is refused at once ("changed", with detail). A replace commits only
     *                    when that row is still there unchanged (else "stale"); replacing a target list is refused
     *                    while the decoder runs ("busy"), at the start and again at the commit. A talkgroup list or
     *                    channel map is replaced while it runs, its move under the managed-file lock
     *                    (<dsd-neo/core/managed_file.h>), and the caller asks a running session to reload it.
     * @return The request id (> 0); importFinished() answers it exactly once, queued, a refusal included. Result keys:
     *         ok, error, detail, path, name, type, accepted, skipped, limitBytes, noSpace. error is "" or "empty"
     *         (ok, no usable row) on success, with sitesKept true when the systems naming a replaced RadioReference
     *         file could not be saved without its site (setAfterUserReplace()), else too_large (limitBytes), read,
     *         local (noSpace), format (detail), changed (detail), stale, busy, save (detail), path or cancelled.
     *
     * Shared files: @p replaceMark is the row's "mark" as the user saw it (get()), and only that very file with that
     * very record is replaced; any other one, or no mark, is "changed". The commit runs beside the Qt thread, and a
     * cancel holds until it begins: one that came too late has no answer of its own, the import's follows. Companions
     * go in with the file, in a new revision of its bundle; earlier ones stay until the import is removed.
     * @p companionMarks has the "mark" of each one that was
     * chosen among the imports, by the key it has in @p companions: another one by now is "changed" as well. An import
     * that could not be undone is "untold", its detail naming where the old file is.
     */
    Q_INVOKABLE int beginImport(const QString& reference, const QString& fileName, const QString& type,
                                const QVariantMap& companions, const QString& replacePath,
                                const QString& replaceMark = QString(),
                                const QVariantMap& companionMarks = QVariantMap());
    /**
     * @brief Cancel import @p id. One whose commit has not run is answered "cancelled" at once (queued), without
     * waiting for its copy to stop: a provider that ignores the cancel cannot hold the caller. The copy is still told
     * to stop, and its commit, whenever the copy returns, publishes nothing and is not answered again. Once the commit
     * ran, or for an unknown id, it does nothing.
     */
    Q_INVOKABLE void cancelImport(int id);

    /**
     * @brief Tell what the document @p reference names is (#831, a document opened from another app) before anything
     * is asked of the user: its start is read on the import worker (ImportService::probeDocument()), and its whole
     * length only when it starts like a backup (up to backup::kMaxSealedBytes + 1).
     *
     * Probes are not imports: importing() never counts them, and cancelImport() never reaches them.
     *
     * @return The request id (> 0); documentInspected() answers it exactly once, queued. Result keys: kind, name.
     *         kind is "backup", "newerBackup", "damagedBackup" or "tooLargeBackup" (backup::classify_incoming()),
     *         "other" for anything that is no backup, "unreadable" when the document could not be read, or
     *         "cancelled"; name is the document's name, empty when unknown.
     */
    Q_INVOKABLE int inspectDocument(const QString& reference);
    /**
     * @brief Cancel probe @p id: one not answered yet is answered "cancelled" at once (queued), and its read is told to
     * stop; its result, whenever the read returns, is dropped. Once answered, or for an unknown id, it does nothing.
     */
    Q_INVOKABLE void cancelInspect(int id);

    /**
     * @brief Adopt a file this process generated, recording where it came from.
     *
     * beginImport()'s stage and commit, run at once on the calling thread: the source is a plain path we wrote
     * rather than a picker reference, and @p fileName names the copy.
     *
     * @param sourcePath Absolute path of the generated file.
     * @param fileName   Display name to store it under.
     * @param type       "chan" | "group" | "keysDec" | "keysHex" | "p25Bandplan" | "src".
     * @param origin     Provenance: {origin, rrSid, rrSiteIds, rrKind, rrPartialEnc}.
     * @return beginImport()'s result.
     */
    Q_INVOKABLE QVariantMap importGeneratedFile(const QString& sourcePath, const QString& fileName, const QString& type,
                                                const QVariantMap& origin);

    /**
     * @brief Adopt several generated files at once, all or none: importGeneratedFile() for each, with one index save.
     *
     * Every file is staged, checked and published in order under a free name (one the files before it in the call
     * have not taken), then the index is saved once with a row for each. A file that fails, or the save, fails the
     * call: every file it published is removed again and no row is added. A file that cleanup cannot remove is
     * recorded in the commit journal, and the next load removes it unless something names it by then.
     *
     * Not for shared files, as importGeneratedFile() and refreshGeneratedFile() are not: "local" then. They have
     * beginPairs() and beginRenewal().
     *
     * @param files Each a map {sourcePath, fileName, type, origin}, as importGeneratedFile()'s parameters.
     * @return {ok: true, rows: [importGeneratedFile()'s result for each file, in order], paths: [each stored path]},
     *         or {ok: false, error, cleanupFailed} with error as importGeneratedFile()'s (the failing file's name, type
     *         and detail included when one failed, "save" when the index could not be saved); cleanupFailed is true
     *         when a published file could not be removed.
     */
    Q_INVOKABLE QVariantMap importGeneratedFiles(const QVariantList& files);

    /**
     * @brief Shared files: put all files of @p pairs in with one change, or none, under free names.
     *
     * @return The request id (> 0); importFinished() answers it once: ok with "files", a map with "path" and "mark" for
     * each in the order of @p pairs, a list before its map; else error, and detail where there is a sentence. Before
     * the change begins cancelImport() ends it with nothing put in. What went in stays, whoever gave it up.
     */
    int beginPairs(const QList<SharedPair>& pairs);
    /**
     * @brief Shared files: put @p text in place of the file @p there with @p record, which a refresh from
     * RadioReference gave, if both are still what was seen.
     *
     * @return The request id (> 0); importFinished() answers it once, as an update of a file, and with "unusable" when
     * no row of @p text can be used. The systems that name the file keep their site.
     */
    int beginRenewal(const std::shared_ptr<const SharedImport>& there, const QByteArray& text,
                     const dsd_import_record& record);
    /** @brief Shared files: the file of row @p row as it is listed; null for none. */
    std::shared_ptr<const SharedImport> seenAt(int row) const;

    /**
     * @brief Replace a generated row's file in place, keeping its stored path.
     *
     * The path is preserved so saved systems pointing at it stay valid, and the
     * staging file is validated before the stored copy is touched: a refresh that
     * fetched a fault page or a truncated body must not destroy working local
     * data.
     *
     * @param row        Library row.
     * @param sourcePath Absolute path of the freshly generated file.
     * @return beginImport()'s result.
     */
    Q_INVOKABLE QVariantMap refreshGeneratedFile(int row, const QString& sourcePath);

    /**
     * @brief Row @p row as a later refreshGeneratedFile() must still find it: its stored path, revision and
     * RadioReference provenance, and its file's identity (dsd_path_file_identity(): size and modification time).
     *
     * A refresh fetches for a while, and meanwhile the row can be updated from a file, removed and its name taken by
     * another import, or its file rewritten by a running session's talkgroup edit. Taken when the refresh starts.
     *
     * @return {path, revision, origin, rrSid, rrKind, identity}; empty for a row out of range.
     */
    QVariantMap refreshSnapshot(int row) const;

    /**
     * @brief refreshGeneratedFile() for the row @p snapshot (refreshSnapshot()) describes, only while it is still that:
     * the row at its path has the same revision and RadioReference provenance, and its file the same identity, checked
     * again under the managed-file lock just before the move. Otherwise nothing changes and the result is
     * {ok: false, error: "changed"}; "path" when no row holds the path any more.
     */
    QVariantMap refreshGeneratedFile(const QVariantMap& snapshot, const QString& sourcePath);

    Q_INVOKABLE QVariantMap channelProfiles(int row) const;
    /**
     * @brief Delete the stored file and its bundle folder, then the row. Persists immediately.
     *
     * Returns false, keeping the row, when removal is refused (canRemove()), the file will not delete, or the index
     * cannot be saved; calling it again finishes the removal, and a file already gone counts as deleted. An index save
     * that fails after the delete leaves the row listed, naming a missing file, until a retry or the next load prunes
     * it (the startup cleanup then clears what names it). The bundle folder's delete is best effort: a failure there
     * is neither reported nor retried, and the row goes once the file has. References to the path are the caller's
     * to clear, before this call.
     */
    Q_INVOKABLE bool remove(int row);
    /**
     * @brief Shared files: ask who names the file at @p path, which had @p mark when the user saw it (get()), before it
     * is removed. Nothing is changed.
     *
     * @return The request id (> 0); removalAnswered() answers it once. The answer has a "state": "ask" with the
     * question and its "id" for confirmRemoval(), or "refused" with a "message" (SharedAnswer).
     */
    Q_INVOKABLE int askRemoval(const QString& path, const QString& mark);
    /**
     * @brief Shared files: remove the file of the last question, @p question its id, with exactly what that said: the
     * systems and scan lists it named let go of the file in the same step.
     *
     * @return The request id; removalAnswered() answers it once: "removed", "refused", or "ask" when others name the
     * file by now, or in another way, and nothing was changed.
     */
    Q_INVOKABLE int confirmRemoval(int question);
    /**
     * @brief Shared files: have the running session protect the file at @p path, which had @p mark when the user saw
     * it, for a command that is to name it. That can have to wait for another program, which a command must not do
     * here.
     *
     * @return The request id (> 0); sessionFileHeld() answers it once.
     */
    Q_INVOKABLE int holdForSession(const QString& path, const QString& mark);
    /** @brief Shared files: SharedImports::cleanUp(), once after the start. */
    void cleanUpShared();
    /**
     * @brief Take back the rows an import adopted moments ago (@p paths, as it returned them), when the caller's own
     * save then failed (#962); not for shared files. remove() without its guards: no saved system or
     * session names such a file yet. The rows whose files went leave with one index save and one change notice. False
     * when a file would not go (it then stays listed in Imports) or the index would not save (every row stays listed
     * until a retry or the next load).
     */
    bool takeBackAdopted(const QStringList& paths);
    /**
     * @brief Whether row @p row can be removed now: not a target list while the decoder runs, nor a talkgroup list or
     * channel map while a session runs (usedBySession()).
     */
    Q_INVOKABLE bool canRemove(int row) const;

    /** @brief Why no file of the window's own lists is removed now (own_lists_refusal()); empty when one can be, and on
     * the library. To be asked before the systems and lists let go of the file. */
    Q_INVOKABLE QString changeRefusal() const;

    /** @brief Why an import, a refresh or an update with the answer @p result did not come to anything, in the words that
     * are for the user ("detail"); empty when there are none, and the caller has its own. */
    static QString sentenceOf(const QVariantMap& result);
    /**
     * @brief Whether row @p row is a talkgroup list or channel map held from removal because a session runs, starts or
     * stops, or the host does not know the session state yet (#962). The decoder writes its talkgroup list as it goes,
     * and a scan keeps other targets' lists to come back to; a removed one would come back outside the library. Update
     * from file stays allowed: it replaces the file in place for the session to reload. False for any other row.
     */
    Q_INVOKABLE bool usedBySession(int row) const;
    /** @brief Whether @p path is a library row whose file can be read now (#962: Add sites reuses one). */
    Q_INVOKABLE bool rowFileReadable(const QString& path) const;
    Q_INVOKABLE QVariantMap targetPreview(const QString& path) const;

    /** @brief Whether @p path is an imported target list. Shared files: as its record says now. */
    bool isTargetList(const QString& path) const;
    /** @brief How many rows the imported file at @p path has, 0 when there is none; -1 when nobody knows: they could
     * not be counted, its record cannot be read, or shared files were not read yet. */
    Q_INVOKABLE int countedRows(const QString& path) const;
    /** @brief The sentence for a shared file whose record cannot be read now, so that nobody knows what it is; empty
     * for any other. */
    QString unreadableText(const QString& path) const;

    /**
     * @brief One library row as a field map. Of a shared file also "mark", which is another one once the file or its
     * record is another one, and "unreadable".
     */
    Q_INVOKABLE QVariantMap get(int row) const;

    /** @brief Rows of one type, for the wizard's picker sheets. */
    Q_INVOKABLE QVariantList entriesForType(const QString& type) const;

    /** @brief Row index whose stored path matches, or -1. */
    Q_INVOKABLE int rowForPath(const QString& path) const;

    /**
     * @brief The rows the file at @p path holds now, read as a talkgroup list: {ok, accepted, skipped}, with ok false
     *        when @p path is empty or its file cannot be read. Any path, in the library or not.
     *
     * Read from the file, not a library row's import counts: the decoder rewrites a talkgroup list in place as the
     * user edits it, and a file can be updated, so what it held at its import says little about it now.
     */
    Q_INVOKABLE QVariantMap groupListCounts(const QString& path) const;

    /**
     * @brief Stored paths dropped by load() because the file was gone, then forgets them.
     *
     * Pruning a ghost row is only half the repair: saved systems reference stored
     * paths, and one left pointing at a deleted file makes the session fail to
     * start on `-G <missing>` with a parse error that names the input settings
     * rather than the CSV. The owner has to hand these to
     * SavedSystemsModel::clearCsvPath(), which is what the library's own remove
     * flow does. A signal cannot carry them: load() runs from the constructor,
     * before anything could have connected to one.
     */
    Q_INVOKABLE QStringList takePrunedPaths();
    /**
     * @brief Issue #903: whether this launch's load() pruned a row at @p path whose file was the user's own (not
     * fromRadioReference()): a saved system naming it as its group list keeps its site (SavedSystemsModel::
     * clearCsvPath()). The prune is saved at once, so only this launch knows: false for a path no pruned row held,
     * whose origin is not known.
     */
    bool prunedUserFile(const QString& path) const;

  Q_SIGNALS:
    void countChanged();
    /** Every library change: a row added, removed or replaced. */
    void entriesChanged();
    void importingChanged();
    void importFinished(int id, const QVariantMap& result);
    /** inspectDocument()'s answer, exactly once per id. */
    void documentInspected(int id, const QVariantMap& result);
    /** isListed() or readError() changed. */
    void readStateChanged();
    /** describeTalkgroupList()'s answer, once for each call. */
    void talkgroupListDescribed(const QString& path, bool ok);
    /** askRemoval()'s or confirmRemoval()'s answer, once for each. */
    void removalAnswered(int id, const QVariantMap& answer);
    /** holdForSession()'s answer: with an empty @p refusal the file is protected while this is handled, which is when
     * the command is sent; else why it is not. */
    void sessionFileHeld(int id, const QString& refusal);

  private:
    /** What a request imports into: a new row of a type, or the row a replace began against (its commit needs that row
     * still there, unchanged). */
    struct ImportTarget {
        QString path; // empty for a new row
        quint64 revision = 0;
        QString type;
        /* A RadioReference refresh: it keeps the row's provenance, and the decoder running does not hold it back. */
        bool refresh = false;
        /* A channel map or target list: built with its companions, as a bundle. */
        bool bundle = false;
        /* A guarded refresh: the file's identity (refreshSnapshot()) its move must still find; empty for none. */
        QVariantMap identity = {};
        /* A shared file: what the user saw, which the commit must still find. */
        std::shared_ptr<const SharedImport> seen = {};
    };

    QVariantMap companionDetails(const QVariantMap& requiredDetails) const;
    QVariantMap companionChoices(const QVariantMap& requirement) const;
    /** What a bundle stage needs from the library, taken on the Qt thread: its rows' types and the replaced row. */
    QVariantMap bundleRequest(const QString& reference, const QString& fileName, const QString& type,
                              const QVariantMap& companions, const ImportTarget& target) const;
    bool decoderBusy() const;
    /** remove()'s work on row @p row, without its guards. */
    bool removeRow(int row);
    bool removeListedRows(const QSet<int>& rows);
    /** The paths a new file must not take: every talkgroup-export reservation and every path a row names. */
    QSet<QString> takenPaths() const;
    /**
     * Whether a cleanup must delete nothing: no host, or a decoder this UI sees or the host's live answer says is
     * starting or running. The live answer matters at startup, where Android's cached phase reads Idle until its first
     * refresh() even while the service runs a session that may still read an older revision.
     */
    bool cleanupBlocked() const;
    /** Whether replacing a row of @p type must wait: the running engine writes talkgroup lists, reads target lists. */
    bool replacementBusy(const QString& type) const;
    /** Why the user's own bytes cannot replace row @p row now ("busy", a target list while the engine runs), else empty. */
    QVariantMap userReplaceRefusal(int row) const;
    /** beginImport()'s answer when it refuses at once, else empty with @p target filled. */
    QVariantMap importRefusal(const QString& type, const QString& replacePath, ImportTarget* target) const;
    /** Answer a request at once, through a queued importFinished(), under a fresh id. */
    int answerLater(const QVariantMap& result);
    /** Emit importFinished(@p id, @p result) later, from the event loop. */
    void answerQueued(int id, const QVariantMap& result);
    /** Run a single-file stage and its commit at once on the calling thread; the commit's result. */
    QVariantMap importNow(const QString& reference, const QString& providerName, const QString& hint,
                          const QString& type, const ImportTarget& target, const QVariantMap& origin);
    void finishImport(qint64 id, const QVariantMap& staged, bool cancelled, const ImportTarget& target);
    /** A probe's commit: answer it, unless its cancel already did. */
    void finishInspect(qint64 id, int probed, const ImportProbe& probe);
    /** Emit documentInspected(@p id, @p result) later, from the event loop. */
    void answerInspection(int id, const QVariantMap& result);
    QVariantMap commitStaged(const QVariantMap& staged, bool cancelled, const ImportTarget& target,
                             const QVariantMap& origin);
    QVariantMap commitNewFile(const QVariantMap& staged, const QVariantMap& origin);
    QVariantMap commitReplacement(const QVariantMap& staged, const ImportTarget& target);
    /** The row @p target began against, or -1 when it is gone or changed since. */
    int currentRow(const ImportTarget& target) const;
    /** A bundle's commit: its new directories journaled, made and filled, then the primary published or replaced. */
    QVariantMap commitBundle(const QVariantMap& staged, const ImportTarget& target);
    /** Record a new bundle whose directories @p created are filled: publish the primary, then save the row. */
    QVariantMap publishBundle(const QVariantMap& staged, const QStringList& created);
    QVariantMap replaceBundleRow(int row, const QVariantMap& staged, const QStringList& created);
    /**
     * Replace row @p row's file with the staged copy: the index saved first, then the file moved over. @p created are
     * the journaled directories the commit made for it: removed when nothing was published, dropped from the journal
     * once the file is in place, and left journaled when neither the move nor the rollback could be saved.
     */
    QVariantMap replaceRowFile(int row, const QVariantMap& staged, bool refresh, const QStringList& created = {});
    /**
     * Reclaim @p bundles' unreached revisions on the import worker, keeping any file another row's CSV reaches;
     * nothing while cleanupBlocked().
     */
    void reclaimRevisions(const QList<BundleRevisions>& bundles);
    void updateImporting(bool before);

    struct Row {
        QString name;
        QString path;
        QString type;
        qint64 importedAt = 0;
        int accepted = 0;
        int skipped = 0;
        /* Provenance, absent on a picked file. Stores written before this existed
         * load unchanged: rowFromMap reads through QVariantMap::value, which
         * default-constructs a missing key. */
        QString origin;
        int rrSid = 0;
        QString rrKind;
        /* Every selected site as TrsSite.siteId, comma-joined in selection order
         * — a conventional import selects several repeaters, and a refresh driven
         * by only the first would silently shrink the scan list to one row.
         * siteId and never the RF site number: the number is NOT unique within a
         * system (the captured SARA network numbers its 35 sites
         * 1,1,10,10,10,10,10,20,…), so matching by it can regenerate from the
         * wrong tower. */
        QString rrSiteIds;
        /* The answer the original import was given, so a refresh reproduces it
         * rather than substituting the UI default. Without it a user who turned
         * this OFF gets every partly-encrypted talkgroup silently re-marked DE
         * — blocked from tuning — the first time they refresh. Defaults to true,
         * which is what a row written before this existed was generated with. */
        bool rrPartialEnc = true;
        int rrEncryptionPolicy = 0;
        QString bundleRoot;
        /* In memory only: the library revision of the row's last change (added, replaced, refreshed). A replace
         * commits only over the revision it began against. */
        quint64 revision = 0;
        /* In memory only: the file as it was staged, for a batch that is taken back (discardPublished()). */
        dsd_file_mark_t staged{};
        /* In memory only: a shared file as it was read. */
        std::shared_ptr<const SharedImport> seen;
    };

    static Row rowFromMap(const QVariantMap& map);
    static QVariantMap mapFromRow(const Row& row);

    /**
     * @brief The RadioReference provenance roles.
     *
     * Split out of data() only to keep that switch under the project's
     * complexity ceiling; the roles have no behaviour of their own.
     */
    static QVariant provenanceRole(const Row& row, int role);
    /** @brief fromRadioReference() for one row. */
    static bool rowFromRadioReference(const Row& row);

    /** @brief Append @p row, saved first: false, with nothing changed, when the index cannot be saved. */
    bool appendRow(Row row);
    /** @brief Append @p rows with one index save, all or none, as appendRow(). */
    bool appendRows(QList<Row> rows);
    /**
     * Stage the generated file @p file ({sourcePath, fileName, type, origin}) and publish it under a name outside
     * @p taken, at once on the calling thread: {ok, path} with @p row filled (not yet listed), else the failure.
     */
    QVariantMap publishGenerated(const QVariantMap& file, const QSet<QString>& taken, Row* row);
    /** Remove the files of @p rows a failed batch adopt published, each only while it is what was staged; false when one
        would not go (it is then journaled). */
    bool discardPublished(const QList<Row>& rows) const;
    /** @brief Make @p row that of the file @p staged describes: the user's own, unless it is a @p refresh. */
    static void describeReplacement(Row* row, const QVariantMap& staged, bool refresh);
    /** @brief Take @p next, which replaced row @p row, as the library, and notify. */
    void applyReplacement(int row, QList<Row> next);
    /* The answer for a replacement that did not go in: @p refused with the index put back as it was, when @p untouched says
       that the file is the old one for certain. The rows stay as they are then, also when the index cannot be put back:
       its next save writes them. When nobody can tell and the update @p endsSite, what names the file lets go of its site
       (letGoOfSite()). */
    QVariantMap replacementFailed(int row, QList<Row> next, const QStringList& created, const QVariantMap& refused,
                                  bool untouched, bool endsSite);
    /** @brief Have what names row @p row's file let go of its site (setAfterUserReplace()); false when it could not. */
    bool letGoOfSite(int row) const;
    static Row newRow(const QString& path, const QString& type, int accepted, int skipped, const QVariantMap& origin);
    /** @brief A successful import's result for @p row. */
    static QVariantMap rowResult(const Row& row);

    void load();
    /**
     * @brief Settle the commit journal a crash left (load() only, before the prune): remove each journaled directory
     * that @p rows do not reference (a row's bundle root, or a revision its primary reaches), that holds no file
     * kept_library_files() keeps (a typed path field names it, or any row's stored CSV reaches it), and that lies
     * under imports/bundles/ with an owned name. A journaled file directly in the library folder, one a failed
     * importGeneratedFiles() could not take back, is removed unless a row or a kept reference names it, and stays
     * journaled when it will not delete. A journal that cannot be read deletes nothing and is set aside; a
     * store or stored file that cannot be read deletes nothing and keeps the journal. load() skips it while
     * cleanupBlocked(), which keeps the journal for the next start.
     */
    static void recoverJournal(const QList<Row>& rows);
    /** The stored file and type of each of @p rows, for kept_library_files(). */
    static QList<LibraryFile> libraryFiles(const QList<Row>& rows);
    bool save() const;
    bool saveRows(const QList<Row>& rows) const;

    /* Shared files, imported_files_shared.cpp. */

    /** Makes the worker and asks for the list for the first time. */
    void startShared();
    /** Reads the list, not twice at a time; unless @p always, only if the folders changed. */
    void readShared(bool always);
    /** Takes what was read: rows are matched by their path, so that a list on the screen keeps its place. */
    void takeListing(const SharedListing& now);
    /** takeListing() of what was read after a change: @p changed when the folder is, or may be, another one than
     * before. */
    void takeListingAfter(bool changed, const SharedListing& now);
    /** Has the list read after something that was answered already, @p changed as for takeListingAfter(). */
    void readAfter(bool changed);
    /** The rows as @p next has them. False when nothing changed. */
    bool mergeRows(const QList<Row>& next);
    void setReadState(bool known, const QString& error);
    void updateSharedTimer();
    static Row rowFromShared(const std::shared_ptr<const SharedImport>& import);
    /** mapFromRow() with what a screen has to know of a shared file. */
    QVariantMap shownMap(const Row& row) const;
    /** The row at @p path that is still what @p mark was given for; -1 when there is none. */
    int rowSeen(const QString& path, const QString& mark) const;
    int sharedRowForPath(const QString& path) const;
    /** Copies and checks a file with those it names. Its bytes are "text" then, and with "companions" (each a map with
     * "name" and "bytes") there are its "bundle", its "revision" in that and the "file" it is there. On the import
     * worker. */
    static QVariantMap stageShared(const ImportJob& job, const QVariantMap& request);
    /** Whether the imports that @p request has for the companions @p chosen are the ones that were shown. */
    static bool companionsStay(const QVariantMap& request, const QStringList& chosen);
    int beginShared(const QVariantMap& request, const QString& replacePath, const QString& replaceMark);
    QVariantMap sharedRefusal(const QString& type, const QString& replacePath, const QString& replaceMark,
                              ImportTarget* target) const;
    void commitShared(qint64 id, const QVariantMap& staged, bool cancelled, const ImportTarget& target);
    void answerShared(qint64 id, const QVariantMap& result);
    /** Hands @p what to the worker as the request @p id. */
    void putShared(qint64 id, const SharedPut& what);
    /** Begins a request that has nothing to copy first, about files of @p type. */
    int beginOnWorker(const QString& name, const QString& type);
    /** The end of the request @p id: the list as it is @p now, then the answer, unless its cancel was that. */
    void finishShared(qint64 id, const QVariantMap& put, const SharedListing& now);
    void answerRemoval(int id, const SharedAnswer& answer);
    /** Refuses a removal before anybody was asked: the file is another one by now. */
    int refuseRemoval();

    DecoderHost* m_host = nullptr;
    QPointer<ImportService> m_imports;
    ReplaceFile m_replaceFile;
    RemoveFile m_removeFile;
    AfterUserReplace m_afterUserReplace;
    QList<Row> m_rows;
    QStringList m_pruned_paths;
    /* The paths of m_pruned_paths whose rows were the user's own files (prunedUserFile()). */
    QStringList m_pruned_user_paths;
    /* The library revision: every change takes the next one. */
    quint64 m_revision = 0;

    /* What a request in flight answers when it is cancelled. */
    struct InFlight {
        QString name;
        QString type;
    };

    /* Imports begun through the worker that are not answered yet. */
    QHash<qint64, InFlight> m_inFlight;
    /* Imports answered at their cancel whose commit has not run yet: it publishes nothing and answers nothing. */
    QSet<qint64> m_dropped;
    /* Shared files: the cancel of each import whose commit was begun beside this thread. */
    QHash<qint64, std::shared_ptr<ImportTurn>> m_committing;
    std::unique_ptr<SharedImports> m_shared;
    /* The last question about a removal, by its request, and who has to agree. */
    std::shared_ptr<const SharedUsers> m_questionUsers;
    int m_question = 0;
    QTimer* m_sharedTimer = nullptr;
    QSet<QObject*> m_viewers;
    QString m_readError;
    bool m_listed = true;
    /* A change worked and the list was not read since: the rows are not those of now. */
    bool m_outdated = false;
    bool m_reading = false;
    /* A whole read was asked for while one ran. */
    bool m_readAgain = false;
    /* The last one found the lock busy: it is tried again. */
    bool m_readBusy = false;
    /* Probes not answered yet; apart from m_inFlight, so a probe is never an import (importing(), cancelImport()). */
    QSet<qint64> m_probes;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_IMPORTED_FILES_MODEL_H_ */
