// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The plaintext archive a configuration backup seals (issue #580), and its validation.
 *
 * Layout, inside the sealed envelope and not compressed: ASCII "DNBA", the manifest length as a big-endian u32, the
 * manifest JSON (UTF-8), then the bytes of every carried file concatenated in manifest order. The manifest holds the
 * format and version, the app tag, the creation time, the source roots the stores' paths lie below, the portable
 * settings, the five JSON stores, the signal-search avoid list, the export's "not included" list and the file table
 * (path, size, sha256).
 *
 * Source roots: an export writes the one root "/dsd-neo", whatever its data root is. Older exports wrote that data root
 * (and its real path), so a restore takes the full path of any system: "/x", "X:/x" or "//server/share", the last two
 * without regard to case.
 *
 * Compatibility (#832, no format bump): a backup carries a stored file whatever it is called, and the restore accepts
 * any such name. This reader accepts every older archive. An app version from before #832 refuses an archive that
 * carries a name it used to leave out (".staged-*", ".import*"), and an older archive that left such a file out cannot
 * bring it back.
 *
 * A restored archive is untrusted: anyone can hand a user a crafted backup and its passphrase. backup_parse_archive()
 * therefore validates everything before anything is written, and the stores it returns name only files the archive
 * carries, under the restoring root's imports/ directory. backup_build_archive() sanitizes its copy of the stores so
 * every backup passes that same validation, and checks that it does before returning.
 *
 * Source: a program that works on its own lists (dsd_library::source()) backs up its five stores and the imports below
 * its data root. One that works on the library backs up that, with a row of imported_files.json made from each import's
 * record; its root is the config folder. The archive has one form for both, and older versions read either.
 *
 * Only backup_take_snapshot() touches app state (settings, stores, the in-memory avoid list) and must run on the UI
 * thread. Every other function is free of shared state and safe to call from a worker thread.
 */

#ifndef DSD_NEO_SRC_UI_QT_BACKUP_ARCHIVE_H_
#define DSD_NEO_SRC_UI_QT_BACKUP_ARCHIVE_H_

#include <QByteArray>
#include <QJsonArray>
#include <QList>
#include <QMap>
#include <QSharedPointer>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <atomic>
#include <dsd-neo/crypto/backup_seal.h>
#include <functional>

namespace dsd_qt {
namespace backup {

constexpr int kFormatVersion = 1;
/** Largest sealed backup a restore reads. An archive must fit with the envelope's header and tag. */
constexpr qint64 kMaxSealedBytes = 64LL * 1024 * 1024;
constexpr int kMaxFiles = 4096;
constexpr qint64 kMaxFileBytes = 32LL * 1024 * 1024;
constexpr int kMaxRowsPerStore = 4096;
constexpr qint64 kMaxManifestBytes = 4LL * 1024 * 1024;
constexpr int kMinPassphraseChars = 8;
/** Largest archive: a sealed file of kMaxSealedBytes minus the envelope's header and tag. */
constexpr qint64 kMaxArchiveBytes = kMaxSealedBytes - DSD_BACKUP_HEADER_BYTES - DSD_BACKUP_TAG_BYTES;

constexpr const char kSavedSystemsStore[] = "saved_systems.json";
constexpr const char kScanListsStore[] = "scan_lists.json";
constexpr const char kImportedFilesStore[] = "imported_files.json";
constexpr const char kDecryptionProfilesStore[] = "decryption_profiles.json";
constexpr const char kSignalSearchRangesStore[] = "signal-search-ranges.json";
/** The native signal-search avoid list, beside the stores (signal_search_store.cpp writes it). */
constexpr const char kAvoidsFileName[] = "signal-search-history.v1.avoids.json";

/** The five JSON stores a backup carries, in manifest order. */
QStringList backup_store_names();

/** Why a backup step failed. Shared by the export, restore staging, apply and model layers. */
enum class BackupError {
    None,
    NotBackup,
    NewerVersion,
    WrongPassphrase,
    TooLarge,
    Damaged,
    NoSpace,
    SessionActive,
    Io,
    /** A carried file changed while the export read it (a session appends to its talkgroup lists, say). */
    SourceChanged,
    /** A restore could not be prepared on this phone (its cache, staging or promotion failed), whatever the file. */
    StagingFailed,
    /** A file the backup reads could not be read (Snapshot::unreadable): no archive is built (issue #828). */
    Unreadable
};

/** The enumerator's name ("None", "NotBackup", …), for result maps handed to QML. */
QString backup_error_name(BackupError error);

/**
 * The BackupError for a ::dsd_backup_status: NOT_BACKUP → NotBackup, VERSION → NewerVersion, AUTH → WrongPassphrase,
 * TOO_LARGE → TooLarge, FORMAT and PARAMS → Damaged (a file that starts like a backup but is cut short, malformed or
 * sealed with parameters this build cannot open is not something the user can fix by retyping), ARGS and INTERNAL →
 * Io.
 */
BackupError backup_error_from_seal_status(int status);

/**
 * The BackupError a restore reports for a backup_open() status: backup_error_from_seal_status(), except ARGS and
 * INTERNAL. The open reaches those only once the header has parsed, so they are this phone's crypto library or memory
 * failing, not the file: StagingFailed. (An empty passphrase, the other ARGS, is the caller's to tell apart.)
 */
BackupError backup_error_from_open_status(int status);

/** What a document handed to the app is, judged from its first bytes and its length, before any passphrase. */
enum class IncomingKind {
    Backup,         /**< A sealed backup this build can try to open. */
    NewerBackup,    /**< A sealed backup of a newer format version. */
    DamagedBackup,  /**< Starts like a backup but is cut short, malformed or sealed with unusable parameters. */
    TooLargeBackup, /**< Starts like a backup but is larger than a restore reads (kMaxSealedBytes). */
    NotBackup,      /**< Anything else: no backup magic. */
};

/**
 * Classify a document from @p header, its first bytes (only the first DSD_BACKUP_HEADER_BYTES are read), and @p total,
 * its whole length in bytes, through dsd_backup_check_header(), in this order: NOT_BACKUP → NotBackup; @p total above
 * kMaxSealedBytes → TooLargeBackup, whatever the header says next (Restore refuses such a file as TooLarge before it
 * reads the header, so a newer backup that large is TooLargeBackup too); VERSION → NewerBackup; TOO_LARGE (the
 * header's payload length) → TooLargeBackup; FORMAT and PARAMS → DamagedBackup; OK → Backup.
 *
 * A negative @p total means the length is unknown. The checks that need no length still decide (NotBackup,
 * NewerBackup, TooLargeBackup from the header's payload length), and a header that passes them is DamagedBackup: an
 * unknown length is never taken for a whole backup. Pure and worker-safe.
 */
IncomingKind classify_incoming(const QByteArray& header, qint64 total);

/** The name a result map carries for @p kind: "backup", "newerBackup", "damagedBackup", "tooLargeBackup", "other". */
QString incoming_kind_name(IncomingKind kind);

/** What a typed path field holds. */
enum class PathKind {
    File,       /**< A carried file under the data root's imports/, or empty. */
    Recording,  /**< A replay recording: never carried, always exported and restored empty. */
    BundleRoot, /**< An imported bundle's directory, imports/bundles/<id>, or empty. */
};

/** One store field that names a filesystem path. */
struct TypedPathField {
    const char* store;
    const char* field;
    PathKind kind;
};

/** Every typed path field of every store. The one table export, restore validation and apply share. */
QList<TypedPathField> typed_path_fields();

/** One present, non-empty string value of a typed path field. */
struct TypedPathValue {
    int row = 0;
    TypedPathField field{nullptr, nullptr, PathKind::File};
    QString value;
};

/** The typed path values in @p rows of @p store (rows that are not objects and non-string values are skipped). */
QList<TypedPathValue> typed_path_values(const QString& store, const QJsonArray& rows);

/** @p rows with every typed path value (as typed_path_values() lists them) replaced by what @p map returns for it. */
QJsonArray map_typed_path_values(const QString& store, const QJsonArray& rows,
                                 const std::function<QString(const TypedPathValue&)>& map);

/**
 * Every File value of a typed path field in the stores on disk, clean and absolute paths as stored. @p ok is false,
 * and the list incomplete, when a store cannot be read: a caller then deletes nothing on the strength of it. Reads the
 * files, not the models, so it is safe on a worker thread.
 */
QStringList typed_file_paths(bool* ok);

/** Counts shown before a restore and after an export. */
struct Summary {
    int systems = 0;
    int scanLists = 0;
    int libraryFiles = 0;
    int profiles = 0;
    int ranges = 0;
    int avoids = 0;
    /** Replay systems: a backup never carries recordings, so each needs its recording chosen again. */
    int recordingsToChoose = 0;
    /** Saved systems that pass decoder options of their own: extra arguments, or a decode flag with a token the app
        itself never writes (decode_flag_is_standard()), since both are split into the decoder's arguments. */
    int systemsWithExtraArgs = 0;
    /** Whether the app-wide extra decoder options are not empty. */
    bool appExtraArgs = false;
    /** Display lines for references the export could not carry. */
    QStringList notIncluded;
    qint64 createdAt = 0;
    QString app;
};

/** @p summary as a QVariantMap with the field names above. */
QVariantMap summary_to_map(const Summary& summary);

/** The library and the imports as they were at one look (backup_library.cpp). */
struct LibraryLook;

/** Everything a backup is built from, read on the UI thread. */
struct Snapshot {
    QString root;          /**< json_store_root(); of a library its config folder. */
    QString canonicalRoot; /**< The root with symlinks resolved; empty when it does not exist. */
    /** Where root + "/imports" leads, which can be a link beside a library. Empty for a program's own lists, whose
        imports are never behind one. */
    QString canonicalImports;
    QVariantMap prefs; /**< AppPrefs::readPortable(); with a library, the shared ones of it from there. */
    QMap<QString, QJsonArray> stores;
    QList<quint32> avoids; /**< The in-memory permanent avoid list. */
    QString app;           /**< GIT_TAG. */
    qint64 createdAt = 0;  /**< realtimeSecsSinceEpoch(). */
    /** The files whose content the backup would carry but could not read (issue #828), by file name: a store
        json_store_read() finds Unreadable now, kAvoidsFileName while the signal-search store reports it Unreadable,
        and settings_recovery_prefs_file_name() while the settings run on their scratch copy. Each would otherwise go
        into the backup as an empty or partial list, and its restore would replace the file with that. With a library
        "library/saved_systems.json" and the like, "library" for all of it, and "imports". */
    QStringList unreadable;
    /** Null for a program's own lists. */
    QSharedPointer<LibraryLook> library;
};

/**
 * Read the current configuration. UI thread only.
 *
 * Every store is read as it is on disk now, without marking it. A store whose original was kept aside earlier in the
 * run is read from the clean file now at its path, and the avoid list once its unreadable file was kept aside (the
 * in-memory list is then what the store saves): neither is listed in Snapshot::unreadable. A kept
 * "<name>.unreadable-N" file is never part of a backup.
 *
 * With a library it waits up to a quarter of a second, twice, for another program that changes something. When that was
 * not enough the snapshot has no lists yet, and backup_build_archive() reads them.
 */
Snapshot backup_take_snapshot();

/**
 * The file names backup_take_snapshot() would list in Snapshot::unreadable now, without reading the rest of the
 * configuration: the check an export runs before it asks for a passphrase. UI thread only.
 */
QStringList backup_unreadable_files();

struct BuildResult {
    BackupError error = BackupError::None;
    /** Set when @c cancel was raised; nothing else is meaningful then. */
    bool cancelled = false;
    /** Holds key material in the clear: seal it, then wipe it with DSD_SECURE_ZERO. */
    QByteArray archive;
    Summary summary;
    /** With BackupError::Unreadable: what could not be read (Snapshot::unreadable). */
    QStringList unreadable;
    /** Why a build failed, for logs; never key material. */
    QString detail;
};

/**
 * Build the archive for @p snapshot. Worker-safe: it reads only the filesystem. A snapshot that lists any unreadable
 * file fails with Unreadable before anything is read. Each carried file is read twice
 * (sized and hashed, then copied straight into the archive and checked again), so the archive is the only large
 * buffer it holds.
 *
 * The snapshot's stores are copied and sanitized: a typed File value that is not a regular, non-symlink file whose
 * real path lies inside the root's imports/ is cleared and listed in notIncluded, and one that is is carried whatever
 * the file is called; a library row whose file is not carried is dropped and listed; a bundle root that is not owned
 * is cleared and its row's file carried alone, while an owned one carries its subtree (regular, non-symlink files
 * only): first every file the row's file reaches or a typed value names, then every other file except an unreferenced
 * leftover of an import's own temp files (exact names, detail::leftover_name()); every Recording value is cleared;
 * profiles lose their compiled form and runtime references; rows the models' loaders would drop are dropped and
 * identities they would regenerate are regenerated. A file no kept value names and no kept row's bundle holds is not
 * carried. Carried channel maps that name companion files by absolute path are listed too. Exceeding a cap fails with
 * TooLarge.
 *
 * A snapshot of a library is looked at again once the archive is built. When the library, an import or a file of a bundle
 * is new, gone or another one, all is read again and built anew, three times at most, then it fails with SourceChanged.
 *
 * @param cancel Optional; checked between files. A raised flag ends the build with BuildResult::cancelled set.
 * @param built  Optional, for tests: called for a library with each archive that is built, before it is looked at again.
 */
BuildResult backup_build_archive(const Snapshot& snapshot, const std::atomic<bool>* cancel = nullptr,
                                 const std::function<void(const BuildResult& result)>& built = {});

/** One carried file inside an archive. */
struct ArchiveFile {
    QString path; /**< Relative archive path, "imports/…". */
    qint64 offset = 0;
    qint64 size = 0;
    QString sha256; /**< Lower-case hex. */
};

struct ParseResult {
    BackupError error = BackupError::None;
    /** The stores present in the archive, rebased onto the target root, by file name. Profiles carry definitions
        only; signal-search ranges are in the model's stored shape. */
    QMap<QString, QJsonArray> stores;
    /** Portable settings, unknown keys dropped. */
    QVariantMap prefs;
    QList<quint32> avoids;
    QList<ArchiveFile> files;
    Summary summary;
    /** Why a parse failed, prefixed with the rule's area ("archive:", "manifest:", "files:", "path:", "store:",
        "prefs:", "avoids:", "typed:"); for logs and tests, never shown as is. */
    QString detail;
};

/**
 * Validate @p archive and rebase it onto @p targetRoot, before anything is written. Pure: it reads no files.
 *
 * Any failure returns only an error and a detail. On success every File value of the returned stores is empty or
 * names a carried file (targetRoot + "/" + path); every bundle root is empty or an owned imports/bundles/<id> that
 * holds carried files and that no other row's root or file lies in; a row's file under imports/bundles/ lies in its
 * own bundle (a channel map updated in place keeps its file in imports/, beside its bundle); every Recording is
 * empty; and every carried file is named exactly by a File value or lies, exactly, inside a claimed bundle root - the
 * files a later restore counts as this configuration and replaces. @p targetRoot must be a clean absolute path (else
 * Io).
 */
ParseResult backup_parse_archive(const QByteArray& archive, const QString& targetRoot);

/** The passphrase as NFC-normalized UTF-8; the caller wipes it with DSD_SECURE_ZERO. */
QByteArray backup_passphrase_bytes(const QString& passphrase);

/** Whether @p passphrase has at least kMinPassphraseChars code points after NFC normalization. */
bool backup_passphrase_ok(const QString& passphrase);

/**
 * Seal @p archive under @p passphrase. Returns the sealed bytes, or empty on failure; @p status (optional) receives
 * the ::dsd_backup_status. The passphrase bytes are wiped before returning.
 */
QByteArray backup_seal(const QByteArray& archive, const QString& passphrase, const dsd_backup_kdf_params& kdf,
                       int* status);

/**
 * Open @p sealed with @p passphrase. Returns the archive, or empty on failure (any partial output wiped); @p status
 * (optional) receives the ::dsd_backup_status, with the header judged by dsd_backup_check_header(): ERR_NOT_BACKUP
 * when the magic is missing, ERR_FORMAT for a backup cut short or malformed. The passphrase bytes are wiped before
 * returning.
 */
QByteArray backup_open(const QByteArray& sealed, const QString& passphrase, int* status);

} // namespace backup
} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_BACKUP_ARCHIVE_H_ */
