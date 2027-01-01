// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLatin1String>
#include <QMap>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <QUuid>
#include <QVariant>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
#include <atomic>
#endif
#include <cerrno>
#include <cstdio>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/scan_options.h>
#include <functional>
#include <qflags.h>
#include <stddef.h>
#include <utility>
#include "backup_archive.h"
#include "csv_bundle_import.h"
#include "decoder_host.h"
#include "document_import_transport.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "platform_path.h"

namespace dsd_qt {
namespace {
QString
documentReference(const QString& source) {
    // Library selections are stored paths; Android's host requires a URI. Do
    // this only at the copy boundary so opaque selection identities stay intact.
    return QFileInfo(source).isAbsolute() ? QUrl::fromLocalFile(source).toString() : source;
}

QString
optionType(const QString& option) {
    if (option == "-K") {
        return "keysHex";
    }
    if (option == "-k") {
        return "keysDec";
    }
    return option == "-G" ? "group" : "dmrTgKeys";
}

/* Bytes that may hold key material (a channel map's options can carry -H), wiped when they go. */
struct PrivateBytes {
    QByteArray bytes;

    ~PrivateBytes() {
        if (!bytes.isEmpty()) {
            DSD_SECURE_ZERO(bytes.data(), static_cast<size_t>(bytes.size()));
        }
    }
};

/* A file operand written into an options cell, read back as the cell is read: as it is when it needs no grouping,
   else grouped by double quotes (doubled in a spreadsheet-quoted cell, @p csvQuoted), or by single quotes when it
   holds a double quote. */
QByteArray
cellOperand(const QString& value, bool csvQuoted) {
    QByteArray bytes = value.toUtf8();
    const bool plain = !bytes.isEmpty() && std::none_of(bytes.begin(), bytes.end(), [](char c) {
        return c == ' ' || c == '\t' || c == '"' || c == '\'';
    });
    if (plain) {
        return bytes;
    }
    if (!bytes.contains('"')) {
        const QByteArray quote = csvQuoted ? QByteArray("\"\"") : QByteArray("\"");
        return quote + bytes + quote;
    }
    return bytes.contains('\'') ? bytes : "'" + bytes + "'";
}

/* @p bytes as UTF-8 text exactly as the loader reads them: a leading U+FEFF is part of the text (a file name may begin
   with one), never dropped as a byte order mark, which QString::fromUtf8() does (issue #1037 B4). */
QString
exactUtf8(QByteArrayView bytes) {
    static const QByteArrayView bom("\xEF\xBB\xBF", 3);
    QString text;
    while (bytes.startsWith(bom)) {
        text.append(QChar(0xFEFF));
        bytes = bytes.sliced(3);
    }
    return text + QString::fromUtf8(bytes);
}

/* Whether @p bytes are UTF-8 text the app holds exactly (a byte that is no UTF-8 would read as U+FFFD and not come
   back), judged in place: an options cell can hold a key, so it is never copied into a string to be judged. */
bool
utf8Text(QByteArrayView bytes) {
    return bytes.isValidUtf8();
}

struct QuotedOperand {
    size_t offset = 0, length = 0;
    QString option, path;
    bool whole = false;
    bool utf8 = true; /* the operand's bytes are UTF-8 text, so @p path names exactly the file the loader opens */
};

int
collectQuotedOperand(void* context, const char* option, const char* path, size_t offset, size_t length, int whole) {
    const QByteArray bytes(path);
    static_cast<QList<QuotedOperand>*>(context)->append(
        {offset, length, QString::fromLatin1(option), exactUtf8(bytes), whole != 0, utf8Text(bytes)});
    return 0;
}

/* The columns the channel-map loader reads key files and options from, by its own header rules
   (dsd_csv_channel_path_columns(): names trimmed, never unquoted, the first two columns fixed): [0] keys_hex_csv,
   [1] keys_dec_csv, [2] options, -1 when absent. False for a header the loader refuses; its own check says why. */
bool
channelColumns(QByteArray header, int columns[3]) {
    return dsd_csv_channel_path_columns(header.data(), columns) == 0;
}

/* Field @p column of the CSV line @p line, split at every comma as the loader splits it; empty past the last. */
QByteArrayView
lineField(QByteArrayView line, int column) {
    for (int c = 0; c < column; ++c) {
        const qsizetype comma = line.indexOf(',');
        if (comma < 0) {
            return {};
        }
        line = line.sliced(comma + 1);
    }
    const qsizetype comma = line.indexOf(',');
    return comma < 0 ? line : line.first(comma);
}

/* @p bytes without the white space the channel loader trims around a cell (trim_ws(), csv_line_is_blank()): ASCII
   space, tab, CR, LF, FF and VT only. A U+00A0 or any other Unicode space is part of the cell to the loader, so it is
   to the import too (issue #1037 B4: QString::trimmed() made `site` + U+00A0 the reference `site`). */
QByteArrayView
asciiTrimmedBytes(QByteArrayView bytes) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!bytes.isEmpty() && space(bytes.front())) {
        bytes = bytes.sliced(1);
    }
    while (!bytes.isEmpty() && space(bytes.back())) {
        bytes.chop(1);
    }
    return bytes;
}

/* One data row of a channel map as the loader counts it (the header is row 1): the line's bytes, at @p at in the map. */
struct MapRow {
    int number = 0;
    qsizetype at = 0;
    QByteArrayView line;
};

/* A cell of a row as the loader reads it, trimmed (asciiTrimmedBytes()), and where its bytes lie in the map. */
struct MapCell {
    qsizetype at = 0;
    QByteArrayView bytes;
};

/* Cell @p column of @p row (-1: a column the map has not): empty past the last field. */
MapCell
rowCell(const MapRow& row, int column) {
    if (column < 0) {
        return {};
    }
    const QByteArrayView cell = asciiTrimmedBytes(lineField(row.line, column));
    if (cell.isEmpty()) {
        return {};
    }
    return {row.at + (cell.data() - row.line.data()), cell};
}

/* Calls @p visit with each data row of @p map that holds text and the loader's columns (channelColumns()), until it
   returns false. Nothing for a header the loader refuses. The rows are views into @p map. */
void
forEachMapRow(const QByteArray& map, const std::function<bool(const MapRow&, const int*)>& visit) {
    const qsizetype headerEnd = map.indexOf('\n');
    int columns[3] = {-1, -1, -1};
    if (!channelColumns(map.left(headerEnd < 0 ? map.size() : headerEnd), columns)) {
        return;
    }
    int number = 1;
    for (qsizetype at = headerEnd < 0 ? map.size() : headerEnd + 1; at < map.size();) {
        ++number;
        qsizetype end = map.indexOf('\n', at);
        if (end < 0) {
            end = map.size();
        }
        const MapRow row{number, at, QByteArrayView(map.constData() + at, end - at)};
        at = end + 1;
        if (!asciiTrimmedBytes(row.line).isEmpty() && !visit(row, columns)) {
            return;
        }
    }
}

/* Whether the loader reads @p row's key columns: a row with a channel slot or with an options cell; a row with neither
   opens no key file (chan_import_row_keys(), the inspector's inactiveChannelKeys()). */
bool
readsKeyColumns(const MapRow& row, const int* columns) {
    if (!rowCell(row, columns[2]).bytes.isEmpty()) {
        return true;
    }
    const QByteArray channel = lineField(row.line, 0).toByteArray();
    return dsd_csv_channel_has_slot(channel.constData()) != 0;
}

/* The file operands of an options cell by the loader's file visitor (dsd_scan_options_visit_cell_files(), quoted by a
   spreadsheet or not, issue #637): text inside another option's value (a service name holding "-K=") is no operand.
   False, with @p why when it is given, for a cell the visitor refuses: such a cell is never read another way (issue
   #1037 B4). The copy of the cell (it can hold a key) is wiped. */
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
/* Test builds only: the visitor call that fails as an allocation inside it would (-1: none), counted from the last
   arming, and the decoder opener probes lookupCompanion() made. */
std::atomic<int> g_visitCalls{0};
std::atomic<int> g_failVisitCall{-1};
std::atomic<int> g_openerProbes{0};
#endif

bool
visitOptionsCell(QByteArrayView cell, QList<QuotedOperand>& operands, int* csvQuoted, char* why, size_t whySize) {
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
    if (g_visitCalls.fetch_add(1) == g_failVisitCall.load()) {
        return false;
    }
#endif
    PrivateBytes copy;
    copy.bytes = cell.toByteArray();
    const bool wrapped = copy.bytes.size() >= 2 && copy.bytes.front() == '"' && copy.bytes.back() == '"';
    return dsd_scan_options_visit_cell_files_reason(copy.bytes.constData(),
                                                    wrapped ? copy.bytes.constData() + 1 : nullptr,
                                                    wrapped ? static_cast<size_t>(copy.bytes.size()) - 2 : 0, &operands,
                                                    collectQuotedOperand, csvQuoted, why, whySize)
           == 0;
}

/* A companion reference a channel map's row names as the loader reads it: where its bytes lie in the map, its role
   and its text. An option written name=value is replaced with its @p prefix ("-K="); an option's operand is quoted as
   the cell reads it back (cellOperand(), doubled in a spreadsheet-quoted cell); a key cell's is written as it is. */
struct MapReference {
    qsizetype at = 0, length = 0;
    QString type, path;
    QByteArray prefix;
    bool option = false, csvQuoted = false;
};

/* @p row's references: its key cells when the loader reads them, then its options cell's file operands. False when the
   visitor fails on the options cell, which then adds none. */
bool
rowReferences(const MapRow& row, const int* columns, QList<MapReference>& refs) {
    if (readsKeyColumns(row, columns)) {
        for (int i = 0; i < 2; ++i) {
            const MapCell cell = rowCell(row, columns[i]);
            if (!cell.bytes.isEmpty()) {
                refs.append({cell.at, cell.bytes.size(), i == 0 ? "keysHex" : "keysDec", exactUtf8(cell.bytes), {}});
            }
        }
    }
    const MapCell options = rowCell(row, columns[2]);
    QList<QuotedOperand> operands;
    int csvQuoted = 0;
    if (options.bytes.isEmpty()) {
        return true;
    }
    if (!visitOptionsCell(options.bytes, operands, &csvQuoted, nullptr, 0)) {
        return false;
    }
    const qsizetype content = options.at + (csvQuoted != 0 ? 1 : 0); // offsets into a quoted cell's content
    for (const QuotedOperand& op : operands) {
        refs.append({content + static_cast<qsizetype>(op.offset), static_cast<qsizetype>(op.length),
                     optionType(op.option), op.path, op.whole ? op.option.toLatin1() + "=" : QByteArray(), true,
                     csvQuoted != 0});
    }
    return true;
}

/* Calls @p visit with every companion reference @p map names where its loader reads one, in the order its bytes lie.
   Only one row's references are held at a time, so a map that repeats a name on every row costs no more memory than
   one row (issue #1111). */
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
/* The most references forEachMapReference() held at once, and the most distinct references a bundle's document held,
   since the last reset (test builds only). */
std::atomic<qsizetype> g_peakHeldReferences{0};
std::atomic<qsizetype> g_peakDocumentReferences{0};
#endif

/* False, stopping there, when the visitor fails on an options cell and @p strict: in a staging every cell was already
   read once (refusedMapCell()), so a failure now (memory running out) must not leave a name unread. A backup's notice
   (not @p strict) reads past a cell the visitor refuses. */
bool
forEachMapReference(const QByteArray& map, const std::function<void(const MapReference&)>& visit, bool strict) {
    QList<MapReference> refs;
    bool complete = true;
    forEachMapRow(map, [&refs, &visit, &complete, strict](const MapRow& row, const int* columns) {
        refs.clear();
        if (!rowReferences(row, columns, refs) && strict) {
            complete = false;
            return false;
        }
        std::sort(refs.begin(), refs.end(), [](const MapReference& a, const MapReference& b) { return a.at < b.at; });
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
        g_peakHeldReferences.store(std::max(g_peakHeldReferences.load(), refs.size()));
#endif
        std::for_each(refs.cbegin(), refs.cend(), visit);
        return true;
    });
    return complete;
}

/* A companion a channel map names: its role and its name, once however many rows name it. */
struct MapCompanion {
    QString type, path;
};

/* The companions @p map names, each role and name once, in the order first named; false when a cell could not be read
   (forEachMapReference(), @p strict). */
bool
mapCompanions(const QByteArray& map, bool strict, QList<MapCompanion>* companions) {
    QSet<QString> seen;
    return forEachMapReference(
        map,
        [companions, &seen](const MapReference& ref) {
            const QString key = ref.type + QLatin1Char('\n') + ref.path;
            if (!seen.contains(key)) {
                seen.insert(key);
                companions->append({ref.type, ref.path});
            }
        },
        strict);
}

/* What rewriteReferences() made of a map. */
enum class Rewrite { Written, TooLarge, Failed };

/* @p map with each reference replaced by @p replace's path for it, into @p out, when the result fits @p limit bytes;
   TooLarge, with nothing built, when it does not, and Failed (@p out cleared) when a cell cannot be read again or the
   output is not the size counted for it, so no name is ever left unrewritten. Every other byte of the map stays as written, the white space around a
   name and a line's CR included (issue #1111). Each distinct replacement is made once, however many rows use it; the
   output's size is counted first, so a map whose rewrite is too large is refused before any of it is built. The map
   holds key text, so the output is built once in its own buffer, reserved at its exact final size, and wiped when it
   goes. */
Rewrite
rewriteReferences(const QByteArray& map, const std::function<QString(const MapReference&)>& replace, qint64 limit,
                  PrivateBytes& out) {
    QHash<QString, QByteArray> replacements;
    const auto replacement = [&replacements, &replace](const MapReference& ref) -> const QByteArray& {
        // The replacement depends on the name and on how it is written: a key cell, or an option (quoted by a
        // spreadsheet or not, written name=value or not; the option itself follows from the role).
        const QString key = ref.type + QLatin1Char(ref.option ? 'o' : 'k') + QLatin1Char(ref.csvQuoted ? 'q' : '-')
                            + QLatin1Char(ref.prefix.isEmpty() ? '-' : '=') + QLatin1Char('\n') + ref.path;
        auto found = replacements.find(key);
        if (found == replacements.end()) {
            const QString path = replace(ref);
            found =
                replacements.insert(key, ref.option ? ref.prefix + cellOperand(path, ref.csvQuoted) : path.toUtf8());
        }
        return found.value();
    };
    qint64 size = map.size();
    if (!forEachMapReference(
            map, [&size, &replacement](const MapReference& ref) { size += replacement(ref).size() - ref.length; },
            true)) {
        return Rewrite::Failed;
    }
    if (size > limit) {
        return Rewrite::TooLarge;
    }
    out.bytes.reserve(static_cast<qsizetype>(size));
    qsizetype from = 0;
    const bool read = forEachMapReference(
        map,
        [&map, &out, &from, &replacement](const MapReference& ref) {
            out.bytes.append(map.constData() + from, ref.at - from);
            out.bytes.append(replacement(ref));
            from = ref.at + ref.length;
        },
        true);
    /* A failed visit stops here: the rest of the map is never appended, so the buffer never outgrows its reserve. */
    if (read) {
        out.bytes.append(map.constData() + from, map.size() - from);
    }
    if (!read || out.bytes.size() != size) {
        DSD_SECURE_ZERO(out.bytes.data(), static_cast<size_t>(out.bytes.size()));
        out.bytes.clear();
        return Rewrite::Failed;
    }
    return Rewrite::Written;
}

/* The option of the first of @p operands whose bytes are not UTF-8 text, or empty. */
QString
notUtf8Operand(const QList<QuotedOperand>& operands) {
    const auto bad = std::find_if(operands.cbegin(), operands.cend(), [](const QuotedOperand& op) { return !op.utf8; });
    return bad == operands.cend() ? QString() : bad->option;
}

/* Why one of @p row's cells refuses the map, as "<option or column>: <reason>", or empty. The options cell goes
   through the loader's file visitor first (its reason in the parser's words); an option's file name, the rest of
   the cell, or a key cell the loader reads that is not UTF-8 text is refused too: the app holds those as text, and
   U+FFFD would name another file or change the cell (issues #1037 B4, #1111). */
QString
refusedRowCell(const MapRow& row, const int* columns) {
    const MapCell options = rowCell(row, columns[2]);
    if (!options.bytes.isEmpty()) {
        QList<QuotedOperand> operands;
        char why[192] = {};
        if (!visitOptionsCell(options.bytes, operands, nullptr, why, sizeof why)) {
            return why[0] != '\0' ? QString::fromUtf8(why) : QStringLiteral("invalid options");
        }
        const QString notUtf8 = notUtf8Operand(operands);
        if (!notUtf8.isEmpty()) {
            return notUtf8 + QStringLiteral(": the file name is not UTF-8 text");
        }
        if (!utf8Text(options.bytes)) {
            return QStringLiteral("options: the cell is not UTF-8 text");
        }
    }
    static const char* const names[] = {"keys_hex_csv", "keys_dec_csv"};
    for (int i = 0; i < 2 && readsKeyColumns(row, columns); ++i) {
        const MapCell cell = rowCell(row, columns[i]);
        if (!cell.bytes.isEmpty() && !utf8Text(cell.bytes)) {
            return QLatin1String(names[i]) + QStringLiteral(": the file name is not UTF-8 text");
        }
    }
    return {};
}

/* Why the map @p map (its bytes as read, named @p name) is refused before any companion is looked for, or empty:
   "Channel map file '<name>' row N: <option or column>: <reason>", never with a value. Rows are counted as the loader
   counts them, the header being row 1. */
QString
refusedMapCell(const QByteArray& map, const QString& name) {
    QString refusal;
    forEachMapRow(map, [&refusal, &name](const MapRow& row, const int* columns) {
        const QString why = refusedRowCell(row, columns);
        if (!why.isEmpty()) {
            refusal = QStringLiteral("Channel map file '%1' row %2: %3").arg(name, QString::number(row.number), why);
        }
        return why.isEmpty();
    });
    return refusal;
}

bool
writePrivate(const QString& path, const QByteArray& data) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
           && file.write(data) == data.size() && file.commit();
}

bool
ownedRoot(const QString& root) {
    const QString parent = QDir::cleanPath(ImportedFilesModel::libraryRoot() + QStringLiteral("/bundles"));
    return !QFileInfo(root).isSymLink() && !QFileInfo(root).isJunction() && QFileInfo(root).absolutePath() == parent
           && QRegularExpression("^[A-Za-z0-9_-]{1,63}$").match(QFileInfo(root).fileName()).hasMatch();
}

/* Read @p path whole; false on any read error, so a failed read's valid prefix is never taken for the file (B9). */
bool
readWhole(const QString& path, QByteArray& bytes) {
    QFile input(path);
    if (!input.open(QIODevice::ReadOnly)) {
        return false;
    }
    bytes = input.readAll();
    return input.error() == QFileDevice::NoError;
}

QString
newUuid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool
revisionName(const QString& name) {
    static const QRegularExpression revision(QStringLiteral("^[0-9a-f-]{36}$"));
    return revision.match(name).hasMatch();
}

bool
realDirectory(const QFileInfo& info) {
    return info.isDir() && !info.isSymLink() && !info.isJunction();
}

/* A path relative to imports/ that stays inside it: clean, not absolute, never "..". */
bool
insideRelative(const QString& relative) {
    return !relative.isEmpty() && !QDir::isAbsolutePath(relative) && QDir::cleanPath(relative) == relative
           && relative != QLatin1String("..") && !relative.startsWith(QLatin1String("../"));
}

QString
inLibrary(const QString& relative) {
    return QDir::cleanPath(ImportedFilesModel::libraryRoot() + '/' + relative);
}

/* What a bundle may still copy: each copy at most 32 MiB and at most what is left of the bundle's budget. */
class CopyBudget {
  public:
    explicit CopyBudget(qint64 limit) : m_limit(limit) {}

    qint64
    cap() const {
        return std::min(backup::kMaxFileBytes, m_limit - m_copied);
    }

    /*
     * The limit a refused copy of a document of @p size bytes (-1: unknown) ran into: the bundle's once it is what held
     * the copy back, unless the document is over the per-file limit anyway.
     */
    qint64
    limitFor(qint64 allowed, qint64 size) const {
        return allowed < backup::kMaxFileBytes && size <= backup::kMaxFileBytes ? m_limit : backup::kMaxFileBytes;
    }

    qint64
    add(qint64 bytes) {
        m_copied += bytes;
        return m_copied;
    }

  private:
    qint64 m_limit;
    qint64 m_copied = 0;
};

void
tooLarge(CsvBundleImport& result, qint64 limit, const QString& name) {
    result.error = QStringLiteral("too_large");
    result.limitBytes = limit;
    result.name = name;
}

/*
 * Copy one document of the bundle into the staging folder, within @p budget: the copy's path, and its name in @p name.
 * Empty when it failed, with the failure in @p result, whose name then names the document that failed.
 */
QString
fetchDocument(const ImportFetch& fetch, CopyBudget& budget, const QString& source, const QString& hint,
              CsvBundleImport& result, QString* name) {
    const qint64 cap = budget.cap();
    if (cap <= 0) {
        tooLarge(result, budget.limitFor(cap, -1), hint);
        return {};
    }
    const ImportFetchResult copy = fetch(documentReference(source), hint, cap);
    switch (copy.code) {
        case DecoderHost::DocumentCopied:
            result.copiedBytes = budget.add(copy.bytes);
            *name = copy.name;
            return copy.path;
        case DecoderHost::DocumentTooLarge: tooLarge(result, budget.limitFor(cap, copy.size), copy.name); return {};
        case DecoderHost::DocumentLocalFailed:
            result.error = QStringLiteral("local");
            result.noSpace = copy.noSpace;
            break;
        case DecoderHost::DocumentCancelled: result.error = QStringLiteral("cancelled"); break;
        default: result.error = QStringLiteral("read"); break;
    }
    result.name = copy.name;
    return {};
}

/* Move a staged copy to @p relative in the mirror and list it; false (local) when it cannot go there. */
bool
placeInMirror(const QString& copy, const QString& mirrorRoot, const QString& relative, CsvBundleImport& result) {
    const QString destination = mirrorRoot + '/' + relative;
    if (!QDir().mkpath(QFileInfo(destination).absolutePath()) || !QFile::rename(copy, destination)) {
        result.error = QStringLiteral("local");
        return false;
    }
    result.stagedRelative.append(relative);
    return true;
}

/*
 * The bundle's layout: a new root (or the replaced row's), a new revision in it, and the primary's final place (the
 * replaced row's, else @p newPrimary in the new root). The mirror gets the revision directory.
 */
bool
layoutBundle(const BundleTarget& target, const QString& newPrimary, CsvBundleImport& result) {
    result.newRoot = target.existingRootRelative.isEmpty();
    result.rootRelative = result.newRoot ? QStringLiteral("bundles/") + newUuid() : target.existingRootRelative;
    result.revisionRelative = result.rootRelative + '/' + newUuid();
    result.primaryRelative =
        target.primaryRelative.isEmpty() ? result.rootRelative + '/' + newPrimary : target.primaryRelative;
    if (!insideRelative(result.rootRelative) || !ownedRoot(inLibrary(result.rootRelative))
        || !insideRelative(result.primaryRelative)) {
        result.error = QStringLiteral("path");
        return false;
    }
    if (!QDir().mkpath(target.mirrorRoot + '/' + result.revisionRelative)) {
        result.error = QStringLiteral("local");
        return false;
    }
    return true;
}
} // namespace

QStringList
csv_companion_references(const QString& text) {
    QStringList references;
    PrivateBytes bytes;
    bytes.bytes = text.toUtf8();
    QList<MapCompanion> companions;
    (void)mapCompanions(bytes.bytes, false, &companions);
    for (const MapCompanion& companion : companions) {
        if (!references.contains(companion.path)) {
            references.append(companion.path);
        }
    }
    return references;
}

QString
csv_companion_type_name(const QString& type) {
    if (type == "keysHex") {
        return QObject::tr("hex keys");
    }
    if (type == "keysDec") {
        return QObject::tr("decimal keys");
    }
    if (type == "chan") {
        return QObject::tr("channel map");
    }
    if (type == "p25Bandplan") {
        return QObject::tr("P25 band plan");
    }
    if (type == "group") {
        return QObject::tr("talkgroups");
    }
    if (type == "src") {
        return QObject::tr("radio IDs");
    }
    if (type == "vertexKeys") {
        return QObject::tr("Vertex keystreams");
    }
    if (type == "trunkTargets") {
        return QObject::tr("scan targets");
    }
    return type == "dmrTgKeys" ? QObject::tr("DMR talkgroup key mapping") : type;
}

QString
csv_companion_type_error(const QString& name, const QString& actual, const QString& expected) {
    if (actual.isEmpty() || actual == expected) {
        return {};
    }
    if (actual == "keysHex" && expected == "keysDec") {
        return QObject::tr("%1 is a hex key file; this bundle expects decimal keys").arg(name);
    }
    if (actual == "keysDec" && expected == "keysHex") {
        return QObject::tr("%1 is a decimal key file; this bundle expects hex keys").arg(name);
    }
    return QObject::tr("%1 is imported as %2; this bundle expects %3")
        .arg(name, csv_companion_type_name(actual), csv_companion_type_name(expected));
}

static QString
libraryTypeError(const QString& source, const QString& type, const QVariantMap& libraryEntries) {
    const QUrl url(source);
    const QFileInfo file(url.isLocalFile() ? url.toLocalFile() : source);
    const auto entry = libraryEntries.value(file.canonicalFilePath()).toMap();
    return csv_companion_type_error(entry.value("name").toString(), entry.value("type").toString(), type);
}

static bool
rejectCompanionType(CsvBundleImport& result, const QString& key, const QString& source,
                    const QVariantMap& libraryEntries) {
    auto detail = result.requiredDetails.value(key).toMap();
    const QString warning = libraryTypeError(source, detail.value("type").toString(), libraryEntries);
    if (warning.isEmpty()) {
        return false;
    }
    detail.insert("selectionError", warning);
    result.requiredDetails.insert(key, detail);
    if (!result.required.contains(key)) {
        result.required.append(key);
    }
    return true;
}

bool
owned_bundle_root(const QString& dir) {
    return ownedRoot(dir) && realDirectory(QFileInfo(dir));
}

bool
owned_bundle_revision(const QString& dir) {
    const QFileInfo info(dir);
    return revisionName(info.fileName()) && realDirectory(info) && owned_bundle_root(info.absolutePath());
}

void
remove_bundle_root(const QString& root) {
    if (owned_bundle_root(root)) {
        json_store_remove_tree(root);
    }
}

static QString
channelReferenceKey(const QString& path, const QString& type) {
    return QString::fromUtf8(QJsonDocument(QJsonArray{path, type}).toJson(QJsonDocument::Compact));
}

/* Whether @p candidate, the file a CSV names as @p written, stays in the tree of @p anchorDir (canonical): @p written
   is relative, @p candidate is a regular file, and its canonical path lies in @p anchorDir or below it, compared on
   whole path components. Links are followed, so one inside that leads out does not stay. */
static bool
companion_within(const QString& written, const QString& candidate, const QString& anchorDir) {
    if (written.isEmpty() || QDir::isAbsolutePath(written) || anchorDir.isEmpty()) {
        return false;
    }
    const QFileInfo info(candidate);
    const QString canonical = info.canonicalFilePath();
    if (!info.isFile() || canonical.isEmpty()) {
        return false;
    }
    const QString prefix = anchorDir.endsWith(QLatin1Char('/')) ? anchorDir : anchorDir + QLatin1Char('/');
    return canonical.startsWith(prefix);
}

namespace {
/* What a companion lookup by path found: a file the decoder certainly reads (@p source, the reference its copy reads),
   no file at that name (another place may be tried), or something to ask the user for. */
enum class Lookup { Found, Absent, Ask };

struct CompanionLookup {
    Lookup state = Lookup::Ask;
    QString source;
};

/* Whether @p bytes hold what the decoder's path expansion reads (dsd_config_expand_path()): a `$`, or a `~` that is a
   whole path component, bounded by '/', '\' or the ends (`RUNNER~1` and `keys~1.csv` are names). */
bool
expandable(QByteArrayView bytes) {
    if (bytes.indexOf('$') >= 0) {
        return true;
    }
    const auto separator = [](char c) { return c == '/' || c == '\\'; };
    for (qsizetype i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '~' && (i == 0 || separator(bytes[i - 1]))
            && (i + 1 == bytes.size() || separator(bytes[i + 1]))) {
            return true;
        }
    }
    return false;
}

/* The path the decoder opens for @p written, named in the file opened at @p base, as its bytes, when that is certain:
   the decoder's own join (dsd_path_resolve_relative_to_file(), the base's folder as the decoder keeps it) of a name
   and a folder holding nothing its two expansions read, which then leave it as it is, and short enough for the
   loader's field of @p capacity bytes. Empty otherwise (issue #1111). */
QByteArray
plainCompanionPath(const QByteArray& base, const QByteArray& written, size_t capacity) {
    if (written.isEmpty() || expandable(written)) {
        return {};
    }
    char joined[DSD_SCAN_OPTIONS_KEY_PATH_MAX] = {0};
    if (dsd_path_resolve_relative_to_file(base.constData(), written.constData(), joined, sizeof joined) != 0) {
        return {};
    }
    const QByteArray path(joined);
    return static_cast<size_t>(path.size()) < capacity && !expandable(path) ? path : QByteArray();
}

/* Whether the decoder's own opener takes @p path (dsd_path_fopen_resolved_read_file(): no expansion, a regular file, no
   link), asked once per path when @p opened (the answers so far) is given. */
bool
openerTakes(const QByteArray& path, QHash<QByteArray, bool>* opened) {
    if (opened != nullptr) {
        const auto known = opened->constFind(path);
        if (known != opened->cend()) {
            return known.value();
        }
    }
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
    g_openerProbes.fetch_add(1);
#endif
    FILE* fp = dsd_path_fopen_resolved_read_file(path.constData(), nullptr, 0);
    const bool openable = fp != nullptr;
    if (fp != nullptr) {
        (void)fclose(fp);
    }
    if (opened != nullptr) {
        opened->insert(path, openable);
    }
    return openable;
}

/* Issue #1111: the companion a CSV names as @p written in the file opened at @p base is found by path only when the
   decoder certainly reads that very file: its path is certain (plainCompanionPath()); that name is a regular file and
   no link (dsd_path_type_nofollow(), which opens nothing; only no file there at all is Absent); with @p confine, it
   stays in the tree of one of @p anchors; its copy reads the reference back as the same path; and the decoder's own
   opener takes it (dsd_path_fopen_resolved_read_file(): no expansion, a regular file, no link). Anything else is
   asked for. Nothing out of the tree is opened. */
CompanionLookup
lookupCompanion(const QByteArray& base, const QString& written, size_t capacity, bool confine,
                const QStringList& anchors, QHash<QByteArray, bool>* opened = nullptr) {
    const QByteArray path = plainCompanionPath(base, written.toUtf8(), capacity);
    const QString candidate = QString::fromUtf8(path);
    if (path.isEmpty() || platform_path(candidate) != path) {
        return {};
    }
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int exists = dsd_path_type_nofollow(path.constData(), &type);
    if (exists == 0) {
        return {Lookup::Absent, {}};
    }
    const bool inTree = std::any_of(anchors.cbegin(), anchors.cend(), [&written, &candidate](const QString& anchor) {
        return companion_within(written, candidate, anchor);
    });
    if (exists < 0 || type != DSD_PATH_TYPE_FILE || (confine && !inTree)) {
        return {};
    }
    const QString source = QUrl::fromLocalFile(candidate).toString();
    if (local_document_path(documentReference(source)) != candidate) {
        return {};
    }
    // Each reference passed its own checks above; only the decoder opener's probe of the same path, taken or refused,
    // is not repeated.
    const bool openable = openerTakes(path, opened);
    return openable ? CompanionLookup{Lookup::Found, source} : CompanionLookup{};
}

/* The size of the loader's field a channel map's companion of @p type is held in. */
size_t
mapCompanionCapacity(const QString& type) {
    if (type == QLatin1String("group")) {
        return sizeof(dsd_scan_option_values::group_file);
    }
    return type == QLatin1String("dmrTgKeys") ? sizeof(dsd_scan_option_values::dmr_map_file)
                                              : sizeof(dsd_scan_options::hex_file);
}
} // namespace

/* The real path of @p dir, the folder companions found by path must stay in when @p confine; empty when not confined
   or when @p dir is empty or gone, and then no companion stays in it. */
static QString
companionAnchor(bool confine, const QString& dir) {
    return confine && !dir.isEmpty() ? QFileInfo(dir).canonicalFilePath() : QString();
}

static QMap<QString, QString>
resolveSources(const QString& reference, const QStringList& references, const QVariantMap& companions,
               const QString& existingRoot, bool confine, CsvBundleImport& result) {
    QMap<QString, QString> sources;
    const QUrl original(reference);
    const QString local = original.isLocalFile() ? original.toLocalFile() : reference;
    const bool localPrimary = QFileInfo(local).isFile();
    const QString primaryAnchor = companionAnchor(confine && localPrimary, QFileInfo(local).absolutePath());
    const QString rootAnchor = companionAnchor(confine, existingRoot);
    QHash<QByteArray, bool> probed; // the decoder opener's answer per path: probed once however many roles name it
    for (const auto& key : references) {
        const QVariantMap detail = result.requiredDetails.value(key).toMap();
        const QString path = detail.value("reference").toString();
        const size_t capacity = mapCompanionCapacity(detail.value("type").toString());
        // Retain the original channel import API's explicit path-keyed choices.
        const QString by = companions.contains(key) ? key : path;
        QString source = companions.value(by).toString();
        if (!source.isEmpty()) {
            result.chosen.append(by);
        }
        CompanionLookup found{Lookup::Absent, {}};
        if (source.isEmpty() && localPrimary) {
            found = lookupCompanion(platform_path(local), path, capacity, confine, {primaryAnchor}, &probed);
        }
        // Only a name with no file at all beside the map is looked for in the replaced bundle (issue #1111).
        if (source.isEmpty() && found.state == Lookup::Absent && !existingRoot.isEmpty()) {
            found = lookupCompanion(platform_path(QDir(existingRoot).filePath(QStringLiteral("map.csv"))), path,
                                    capacity, confine, {rootAnchor}, &probed);
        }
        if (source.isEmpty()) {
            source = found.source;
        }
        if (source.isEmpty()) {
            result.required.append(key);
        } else {
            sources.insert(key, source);
        }
    }
    return sources;
}

/* Copy each selected companion into the mirror's revision directory; the map from each reference to the path the
   primary will name it by, or empty with the failure in @p result. */
static QMap<QString, QString>
copyCompanions(const ImportFetch& fetch, CopyBudget& budget, const BundleTarget& target, const QStringList& references,
               const QMap<QString, QString>& sources, CsvBundleImport& result) {
    QMap<QString, QString> replacements;
    const QDir primaryDir(QFileInfo(target.mirrorRoot + '/' + result.primaryRelative).absolutePath());
    for (int i = 0; i < references.size(); ++i) {
        const QString relative = result.revisionRelative + '/' + QString::number(i) + ".csv";
        QString name;
        const QString copy =
            fetchDocument(fetch, budget, sources.value(references[i]),
                          result.requiredDetails.value(references[i]).toMap().value("name").toString(), result, &name);
        if (copy.isEmpty() || !placeInMirror(copy, target.mirrorRoot, relative, result)) {
            return {};
        }
        result.stagedNames.insert(relative, name);
        replacements.insert(references[i], primaryDir.relativeFilePath(target.mirrorRoot + '/' + relative));
    }
    return replacements;
}

static bool
channelSourcesReady(const QMap<QString, QString>& sources, const QVariantMap& libraryEntries, CsvBundleImport& result) {
    for (auto i = sources.cbegin(); i != sources.cend(); ++i) {
        rejectCompanionType(result, i.key(), i.value(), libraryEntries);
    }
    if (!result.required.isEmpty()) {
        result.error = "companions";
        return false;
    }
    return true;
}

/* The channel map's companion references, each once, with their labels and roles in @p result. */
static QStringList
channelReferences(const QList<MapCompanion>& named, CsvBundleImport& result) {
    QStringList references;
    for (const MapCompanion& companion : named) {
        const QString key = channelReferenceKey(companion.path, companion.type);
        references.append(key);
        result.requiredLabels.insert(key, companion.path);
        result.requiredDetails.insert(key, QVariantMap{{"name", QFileInfo(companion.path).fileName()},
                                                       {"type", companion.type},
                                                       {"reference", companion.path}});
    }
    return references;
}

/* The rewritten primary, written to its place in the mirror; false with the failure in @p result. */
static bool
writeChannelPrimary(const BundleTarget& target, const QByteArray& map, const QMap<QString, QString>& replacements,
                    CsvBundleImport& result) {
    PrivateBytes rewritten;
    const Rewrite rewrite = rewriteReferences(
        map,
        [&replacements](const MapReference& ref) {
            return replacements.value(channelReferenceKey(ref.path, ref.type), ref.path);
        },
        backup::kMaxFileBytes, rewritten);
    if (rewrite == Rewrite::TooLarge) {
        tooLarge(result, backup::kMaxFileBytes, result.name);
        return false;
    }
    if (rewrite == Rewrite::Failed) {
        result.error = QStringLiteral("local"); // a cell read before cannot be read again: memory ran out
        return false;
    }
    errno = 0;
    if (!writePrivate(target.mirrorRoot + '/' + result.primaryRelative, rewritten.bytes)) {
        result.error = QStringLiteral("local");
        result.noSpace = errno == ENOSPC;
        return false;
    }
    result.stagedRelative.append(result.primaryRelative);
    result.stagedNames.insert(result.primaryRelative, result.name);
    return true;
}

CsvBundleImport
stage_csv_bundle(const ImportFetch& fetch, const BundleTarget& target, const QString& reference, const QString& name,
                 const QVariantMap& companions, const QVariantMap& libraryEntries) {
    CsvBundleImport result;
    CopyBudget budget(target.budget);
    const QString copied = fetchDocument(fetch, budget, reference, name, result, &result.name);
    if (copied.isEmpty()) {
        return result;
    }
    PrivateBytes bytes;
    if (!readWhole(copied, bytes.bytes)) {
        result.error = QStringLiteral("local");
        return result;
    }
    if (bytes.bytes.contains('\0')) {
        result.error = QStringLiteral("format");
        return result;
    }
    // Issue #1037 B4, #1111: a cell the loader refuses, or one the app cannot hold as text, refuses the map before any
    // companion is looked for.
    const QString refused = refusedMapCell(bytes.bytes, result.name);
    if (!refused.isEmpty()) {
        result.error = QStringLiteral("format");
        result.detail = refused;
        return result;
    }
    QList<MapCompanion> named;
    if (!mapCompanions(bytes.bytes, true, &named)) {
        result.error = QStringLiteral("local"); // a cell read before cannot be read again: memory ran out
        return result;
    }
    const QStringList references = channelReferences(named, result);
    if (references.isEmpty()) {
        // A plain map: its own bytes, at the replaced row's place or under its own name.
        result.primaryRelative = target.primaryRelative.isEmpty() ? result.name : target.primaryRelative;
        if (insideRelative(result.primaryRelative)) {
            if (placeInMirror(copied, target.mirrorRoot, result.primaryRelative, result)) {
                result.stagedNames.insert(result.primaryRelative, result.name);
            }
        } else {
            result.error = QStringLiteral("path");
        }
        return result;
    }
    const QString existingRoot =
        target.existingRootRelative.isEmpty() ? QString() : inLibrary(target.existingRootRelative);
    const auto sources =
        resolveSources(reference, references, companions, existingRoot, target.confineLocalCompanions, result);
    if (!channelSourcesReady(sources, libraryEntries, result)
        || !layoutBundle(target, target.newPrimary.isEmpty() ? result.name : target.newPrimary, result)) {
        return result;
    }
    const auto replacements = copyCompanions(fetch, budget, target, references, sources, result);
    if (replacements.size() == references.size()) {
        (void)writeChannelPrimary(target, bytes.bytes, replacements, result);
    }
    return result;
}

namespace {
QString
targetReferenceType(dsd_app_scan_file_kind kind) {
    switch (kind) {
        case DSD_APP_SCAN_FILE_CHANNEL: return "chan";
        case DSD_APP_SCAN_FILE_BANDPLAN: return "p25Bandplan";
        case DSD_APP_SCAN_FILE_KEYS_HEX: return "keysHex";
        case DSD_APP_SCAN_FILE_KEYS_DEC: return "keysDec";
        case DSD_APP_SCAN_FILE_GROUP: return "group";
        case DSD_APP_SCAN_FILE_DMR_MAP: return "dmrTgKeys";
    }
    return {};
}

/* A file a bundle's document names, once however many of its rows name it: its role, its name as written and the size
   of the loader's field its path must fit. */
struct TargetReference {
    dsd_app_scan_file_kind kind = DSD_APP_SCAN_FILE_CHANNEL;
    QString path;
    size_t capacity = 0;
};

/* One occurrence of a TargetReference: the inspector's reference index (what the rewrite replaces) and which one. */
struct ReferenceUse {
    size_t index = 0;
    qsizetype reference = 0;
};

/* A document's references as the inspector reports them, held compactly (issue #1111): each distinct name once, by
   role and bytes; each occurrence as an index pair; and, for the refusal, only the first name that is not UTF-8 text.
   A map naming the same two files on every row holds two references, not two per row. */
struct DocumentReferences {
    QList<TargetReference> distinct;
    QList<ReferenceUse> uses;
    QHash<QByteArray, qsizetype> byName;
    bool notUtf8 = false;
    unsigned int notUtf8Row = 0;
    QString notUtf8Field;
};

void
collectTargetReference(const dsd_app_scan_csv_reference* ref, void* context) {
    auto& doc = *static_cast<DocumentReferences*>(context);
    const QByteArrayView path(ref->path);
    if (!doc.notUtf8 && !utf8Text(path)) {
        doc.notUtf8 = true;
        doc.notUtf8Row = ref->row;
        doc.notUtf8Field = QString::fromUtf8(ref->field);
    }
    QByteArray name(1, static_cast<char>(ref->kind));
    name.append(path);
    auto found = doc.byName.constFind(name);
    if (found == doc.byName.cend()) {
        found = doc.byName.insert(name, doc.distinct.size());
        doc.distinct.append({ref->kind, exactUtf8(path), ref->path_capacity});
    }
    doc.uses.append({ref->index, found.value()});
}

/* A file a stored bundle's document reaches: its role and where it resolves. */
struct ReachedReference {
    dsd_app_scan_file_kind kind = DSD_APP_SCAN_FILE_CHANNEL;
    QString resolved;
};

void
collectReachedReference(const dsd_app_scan_csv_reference* ref, void* context) {
    static_cast<QList<ReachedReference>*>(context)->append({ref->kind, exactUtf8(QByteArrayView(ref->resolved_path))});
}

/* Issue #1111: read the copy @p copy of a channel map named @p name in a bundle and say in @p refused why it is
   refused before it is read for its references, as a map the user picks is (refusedMapCell()), or nothing. False when
   the copy cannot be read: this device's failure, as for a map the user picks. */
bool
checkChannelCopy(const QString& copy, const QString& name, QString* refused) {
    PrivateBytes bytes;
    if (!readWhole(copy, bytes.bytes)) {
        return false;
    }
    *refused = refusedMapCell(bytes.bytes, name);
    return true;
}

/* Issue #1111: the refusal of a bundle's document (@p channel: a channel map) one of whose @p refs has a file name that
   is not UTF-8 text, which the app would hold as another name; empty when there is none. */
QString
notUtf8Reference(bool channel, const QString& name, const DocumentReferences& refs) {
    if (!refs.notUtf8) {
        return {};
    }
    return QStringLiteral("%1 '%2' row %3: %4: the file name is not UTF-8 text")
        .arg(channel ? QStringLiteral("Channel map file") : QStringLiteral("Target list"), name,
             QString::number(refs.notUtf8Row), refs.notUtf8Field);
}

/* The base the inspector resolves a document's references from: the local document at @p base, or, for a document
   with no folder (empty @p base), none. */
QByteArray
documentBase(const QByteArray& base) {
    return base.isEmpty() ? QByteArray("<document>") : base;
}

struct TargetDocument {
    QString source, label;
    bool channel = false;
    bool primary = false;
};

class TrunkBundleStager {
  public:
    TrunkBundleStager(const ImportFetch& f, const BundleTarget& t, CsvBundleImport& out, const QVariantMap& selections,
                      const QString& oldRoot, const QString& fileName, const QVariantMap& entries)
        : fetch(f), target(t), result(out), companions(selections), libraryEntries(entries), existingRoot(oldRoot),
          name(fileName), rootAnchor(companionAnchor(t.confineLocalCompanions, oldRoot)), budget(t.budget) {}

    QString
    stageDocument(const TargetDocument& input) {
        // A document is its exact reference (decision 2): each spelling of a map is read, judged and staged on its own,
        // so its references resolve from that spelling's own base.
        const QString identity = input.source + (input.channel ? "#channel" : "#target");
        if (stored.contains(identity)) {
            return stored.value(identity);
        }
        // A document already read under this reference whose own companions are still asked for: not fetched (and
        // charged) again.
        if (awaiting.contains(identity)) {
            return {};
        }
        QString copied;
        const QString copy = fetchDocument(fetch, budget, input.source,
                                           input.primary ? name : QFileInfo(input.label).fileName(), result, &copied);
        if (copy.isEmpty()) {
            return {};
        }
        if (input.primary) {
            result.name = copied;
        }
        const QByteArray base = localBase(input);
        const DocumentReferences refs = readReferences(input, copy, base, copied);
        if (!result.error.isEmpty()) {
            return {};
        }
        const QString relative = input.primary ? result.primaryRelative : nextRelative();
        QString destination = target.mirrorRoot + '/' + relative;
        QList<QByteArray> replacements;
        QList<dsd_app_scan_csv_replacement> mapping;
        if (!stageReferences(input, base, refs, destination, replacements, mapping)) {
            if (result.error.isEmpty()) {
                awaiting.insert(identity);
            }
            return {};
        }
        if (!rewrite(copy, base, input.channel, destination, mapping)) {
            return {};
        }
        result.stagedRelative.append(relative);
        result.stagedNames.insert(relative, copied);
        stored.insert(identity, destination);
        return destination;
    }

  private:
    /* The local file @p input names, as the base its references resolve from (empty when it is no local file). For the
       primary, its real folder also becomes the tree every document of the bundle, nested channel maps too, finds its
       companions in. */
    QByteArray
    localBase(const TargetDocument& input) {
        const QUrl url(input.source);
        const QString original = url.isLocalFile() ? url.toLocalFile() : input.source;
        if (!QFileInfo(original).isFile()) {
            return {};
        }
        if (input.primary) {
            primaryAnchor = companionAnchor(target.confineLocalCompanions, QFileInfo(original).absolutePath());
        }
        return platform_path(original);
    }

    /* The references of the copy @p copy of @p input (named @p fileName; resolved from the local document at @p base,
       empty for a document with no folder), refusing a channel map's cells as a map the user picks is refused, and a
       reference whose name is not UTF-8 text; none, with the refusal in result, when the document is refused. */
    DocumentReferences
    readReferences(const TargetDocument& input, const QString& copy, const QByteArray& base, const QString& fileName) {
        DocumentReferences refs;
        QString refused;
        if (input.channel && !checkChannelCopy(copy, fileName, &refused)) {
            result.error = QStringLiteral("local");
            return refs;
        }
        bool ok = refused.isEmpty();
        char error[512] = {};
        const dsd_app_scan_csv_callbacks callbacks{nullptr, collectTargetReference, &refs, nullptr};
        if (ok
            && dsd_app_scan_csv_inspect(copy.toUtf8().constData(), documentBase(base).constData(), input.channel,
                                        &callbacks, error, sizeof error)) {
            ok = false;
            refused = QString::fromUtf8(error);
        }
        if (ok) {
            refused = notUtf8Reference(input.channel, fileName, refs);
            ok = refused.isEmpty();
        }
#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
        g_peakDocumentReferences.store(std::max(g_peakDocumentReferences.load(), refs.distinct.size()));
#endif
        if (!ok) {
            result.error = "format";
            result.detail = std::move(refused);
            refs = DocumentReferences();
        }
        return refs;
    }

    QString
    nextRelative() {
        return result.revisionRelative + '/' + QString::number(nextFile++) + ".csv";
    }

    /* Rewrite @p copy's references into @p destination: a write that fails is this device's (local), an input the
       rewrite refuses a format failure, and an output over 32 MiB too large. */
    bool
    rewrite(const QString& copy, const QByteArray& base, bool channel, const QString& destination,
            const QList<dsd_app_scan_csv_replacement>& mapping) {
        char error[512] = {};
        errno = 0;
        const int rc = dsd_app_scan_csv_rewrite(copy.toUtf8().constData(), documentBase(base).constData(), channel,
                                                destination.toUtf8().constData(), mapping.constData(),
                                                static_cast<size_t>(mapping.size()), error, sizeof error);
        if (rc == DSD_APP_SCAN_CSV_WRITE_FAILED) {
            result.error = "local";
            result.noSpace = errno == ENOSPC;
            return false;
        }
        if (rc != 0) {
            result.error = "format";
            result.detail = QString::fromUtf8(error);
            return false;
        }
        if (QFileInfo(destination).size() > backup::kMaxFileBytes) {
            tooLarge(result, backup::kMaxFileBytes, result.name);
            return false;
        }
        return true;
    }

    /* The source of @p ref: the user's choice, else a file found by path (lookupCompanion()) beside the local document
       at @p base (empty: no local document). */
    QString
    selectedSource(const TargetReference& ref, const QString& key, const QByteArray& base) {
        QString selected = companions.value(key).toString();
        if (!selected.isEmpty()) {
            result.chosen.append(key);
        }
        const bool confine = target.confineLocalCompanions;
        CompanionLookup found{Lookup::Absent, {}};
        if (selected.isEmpty() && !base.isEmpty()) {
            // In the primary's tree, or, for the documents a stored revision holds, in the replaced bundle's root.
            found = lookupCompanion(base, ref.path, ref.capacity, confine, {primaryAnchor, rootAnchor}, &probed);
        }
        // Detached copies of the stored primary may reuse revision companions, but arbitrary names must not bind to the
        // bundle's own targets.csv; and only a name with no file at all beside the copy (issue #1111).
        static const QRegularExpression revisionFile(QStringLiteral("^[0-9a-f-]{36}/[0-9]+\\.csv$"));
        if (selected.isEmpty() && found.state == Lookup::Absent && !existingRoot.isEmpty()
            && revisionFile.match(ref.path).hasMatch()) {
            found = lookupCompanion(platform_path(QDir(existingRoot).filePath(QStringLiteral("targets.csv"))), ref.path,
                                    ref.capacity, confine, {rootAnchor}, &probed);
        }
        if (selected.isEmpty()) {
            selected = found.source;
        }
        if (rejectCompanionType(result, key, selected, libraryEntries)) {
            return {};
        }
        return selected;
    }

    QString
    stageLeaf(const QString& source, const QString& label) {
        // By its exact reference, never a real path a string would hold for two native names (decision 2).
        const QString identity = source + "#leaf";
        if (stored.contains(identity)) {
            return stored.value(identity);
        }
        QString copied;
        const QString copy = fetchDocument(fetch, budget, source, QFileInfo(label).fileName(), result, &copied);
        const QString relative = nextRelative();
        if (copy.isEmpty() || !placeInMirror(copy, target.mirrorRoot, relative, result)) {
            return {};
        }
        QString destination = target.mirrorRoot + '/' + relative;
        stored.insert(identity, destination);
        return destination;
    }

    /* The staged path of @p ref's companion (empty when it is asked for, with the requirement in result); false on a
       failure, in result. @p ref is a distinct name, so it is described, looked up and staged once however many rows
       name it (issue #1111). */
    bool
    stageReference(const TargetDocument& input, const QByteArray& base, const TargetReference& ref,
                   QString* companion) {
        // Opaque, unambiguous identities are separate from the display label.
        const QString key = QString::fromUtf8(
            QJsonDocument(QJsonArray{input.primary ? QString() : input.source, ref.path, targetReferenceType(ref.kind)})
                .toJson(QJsonDocument::Compact));
        const QString label = input.primary ? ref.path : input.label + QStringLiteral(" → ") + ref.path;
        result.requiredDetails.insert(key, QVariantMap{{"name", QFileInfo(ref.path).fileName()},
                                                       {"type", targetReferenceType(ref.kind)},
                                                       {"neededBy", input.primary ? QString() : input.source}});
        result.requiredLabels.insert(key, label);
        const QString selected = selectedSource(ref, key, base);
        if (selected.isEmpty()) {
            if (!result.required.contains(key)) {
                result.required << key;
            }
            return true;
        }
        *companion = ref.kind == DSD_APP_SCAN_FILE_CHANNEL ? stageDocument({selected, label, true, false})
                                                           : stageLeaf(selected, ref.path);
        return result.error.isEmpty();
    }

    /* Stage the companions @p refs name and map every occurrence to its copy, relative to @p destination: one
       replacement per distinct name in @p replacements, one mapping per occurrence. False when a companion is asked
       for or a stage failed. */
    bool
    stageReferences(const TargetDocument& input, const QByteArray& base, const DocumentReferences& refs,
                    const QString& destination, QList<QByteArray>& replacements,
                    QList<dsd_app_scan_csv_replacement>& mapping) {
        replacements.resize(refs.distinct.size());
        const QDir folder(QFileInfo(destination).absolutePath());
        for (qsizetype i = 0; i < refs.distinct.size(); ++i) {
            QString companion;
            if (!stageReference(input, base, refs.distinct[i], &companion)) {
                return false;
            }
            if (!companion.isEmpty()) {
                replacements[i] = folder.relativeFilePath(companion).toUtf8();
            }
        }
        if (!result.required.isEmpty()) {
            return false;
        }
        mapping.reserve(refs.uses.size());
        for (const ReferenceUse& use : refs.uses) {
            if (!replacements[use.reference].isEmpty()) {
                mapping << dsd_app_scan_csv_replacement{use.index, replacements[use.reference].constData()};
            }
        }
        return true;
    }

    const ImportFetch& fetch;
    const BundleTarget& target;
    CsvBundleImport& result;
    const QVariantMap& companions;
    const QVariantMap& libraryEntries;
    QString existingRoot, name;
    /* When companions found by path must stay in a tree: the local primary's real folder and the replaced bundle's
       real root; each empty when there is none or nothing is confined. */
    QString primaryAnchor, rootAnchor;
    CopyBudget budget;
    QMap<QString, QString> stored;
    /* Documents read in this staging, by exact reference, whose own companions are still asked for. */
    QSet<QString> awaiting;
    /* The decoder opener's answer for each path it probed in this staging (lookupCompanion()). */
    QHash<QByteArray, bool> probed;
    int nextFile = 0;
};
} // namespace

CsvBundleImport
stage_trunk_csv_bundle(const ImportFetch& fetch, const BundleTarget& target, const QString& reference,
                       const QString& name, const QVariantMap& companions, const QVariantMap& libraryEntries) {
    CsvBundleImport result;
    if (!layoutBundle(target, QStringLiteral("targets.csv"), result)) {
        return result;
    }
    const QString existingRoot = result.newRoot ? QString() : inLibrary(result.rootRelative);
    TrunkBundleStager stager(fetch, target, result, companions, existingRoot, name, libraryEntries);
    stager.stageDocument({reference, QString(), false, true});
    if (result.error.isEmpty() && !result.required.isEmpty()) {
        result.error = "companions";
    }
    return result;
}

static bool
collectReachableReferences(const QString& path, QList<ReachedReference>& refs) {
    const dsd_app_scan_csv_callbacks callbacks{nullptr, collectReachedReference, &refs, nullptr};
    if (dsd_app_scan_csv_inspect(path.toUtf8().constData(), nullptr, 0, &callbacks, nullptr, 0)) {
        return false;
    }
    QList<ReachedReference> nested;
    const dsd_app_scan_csv_callbacks nestedCallbacks{nullptr, collectReachedReference, &nested, nullptr};
    const bool failed = std::any_of(refs.cbegin(), refs.cend(), [&nestedCallbacks](const ReachedReference& ref) {
        return ref.kind == DSD_APP_SCAN_FILE_CHANNEL
               && dsd_app_scan_csv_inspect(ref.resolved.toUtf8().constData(), nullptr, 1, &nestedCallbacks, nullptr, 0);
    });
    if (failed) {
        return false;
    }
    refs.append(nested);
    return true;
}

namespace {
bool
collectChannelReferences(const QString& path, QList<ReachedReference>& refs) {
    QList<ReachedReference> found;
    const dsd_app_scan_csv_callbacks callbacks{nullptr, collectReachedReference, &found, nullptr};
    if (dsd_app_scan_csv_inspect(path.toUtf8().constData(), nullptr, 1, &callbacks, nullptr, 0) != 0) {
        return false;
    }
    refs.append(found);
    return true;
}
} // namespace

bool
bundle_reached_files(const QString& path, const QString& root, const QString& type, QSet<QString>* files) {
    QList<ReachedReference> refs;
    if (type == QLatin1String("trunkTargets")) {
        // A target list reaches its channel maps' companions too; one that no longer validates keeps everything.
        if (dsd_app_trunk_scan_validate_bundle(path.toUtf8().constData(), nullptr, nullptr, nullptr, 0)
            || !collectReachableReferences(path, refs)) {
            return false;
        }
    } else if (!collectChannelReferences(path, refs)) {
        return false;
    }
    const QString prefix = QDir::cleanPath(root) + '/';
    for (const auto& ref : refs) {
        const QString resolved = QDir::cleanPath(ref.resolved);
        if (resolved.startsWith(prefix)) {
            files->insert(resolved);
        }
    }
    return true;
}

bool
bundle_reached_revisions(const QString& path, const QString& root, const QString& type, QSet<QString>* names) {
    QSet<QString> files;
    if (!bundle_reached_files(path, root, type, &files)) {
        return false;
    }
    const qsizetype skip = QDir::cleanPath(root).size() + 1;
    for (const auto& file : files) {
        names->insert(file.mid(skip).section('/', 0, 0));
    }
    return true;
}

namespace {
/* @p path as the file system resolves it, through every link (/data/user/0 and /data/data are one folder); its clean
   absolute spelling when it does not exist. */
QString
resolvedPath(const QString& path) {
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(info.absoluteFilePath()) : canonical;
}
} // namespace

bool
holds_named_file(const QString& dir, const QStringList& named) {
    // Either spelling of the folder: a file that is gone is kept by its spelling alone.
    const QString resolved = resolvedPath(dir) + '/';
    const QString clean = QDir::cleanPath(dir) + '/';
    // Where case does not tell names apart, a reference spelled in another case names the file all the same.
#if defined(Q_OS_WIN) || defined(Q_OS_DARWIN)
    constexpr Qt::CaseSensitivity kCase = Qt::CaseInsensitive;
#else
    constexpr Qt::CaseSensitivity kCase = Qt::CaseSensitive;
#endif
    return std::any_of(named.cbegin(), named.cend(), [&resolved, &clean](const QString& path) {
        return path.startsWith(resolved, kCase) || path.startsWith(clean, kCase);
    });
}

namespace {
/* Add the files @p file's stored CSV reaches to @p reached; false when it cannot be read or parsed. */
bool
addReachedFiles(const LibraryFile& file, QStringList* reached) {
    const bool targets = file.type == QLatin1String("trunkTargets");
    // Only channel maps and target lists name other files; a file that is gone names nothing (load() prunes its row).
    if ((!targets && file.type != QLatin1String("chan")) || !QFileInfo::exists(file.path)) {
        return true;
    }
    QList<ReachedReference> refs;
    if (!(targets ? collectReachableReferences(file.path, refs) : collectChannelReferences(file.path, refs))) {
        return false;
    }
    for (const auto& ref : refs) {
        reached->append(QDir::cleanPath(ref.resolved));
    }
    return true;
}
} // namespace

bool
kept_library_files(const QList<LibraryFile>& library, QStringList* kept) {
    bool ok = false;
    QStringList files = backup::typed_file_paths(&ok);
    QStringList reached;
    if (!ok || !library_reached_files(library, &reached)) {
        return false;
    }
    // Compared as the file system resolves them, so a reference through a link still keeps its file.
    std::transform(files.begin(), files.end(), files.begin(), resolvedPath);
    files += reached;
    files.removeDuplicates();
    *kept = std::move(files);
    return true;
}

bool
library_reached_files(const QList<LibraryFile>& library, QStringList* reached) {
    QStringList files;
    const auto add = [&files](const LibraryFile& file) { return addReachedFiles(file, &files); };
    if (!std::all_of(library.cbegin(), library.cend(), add)) {
        return false;
    }
    std::transform(files.begin(), files.end(), files.begin(), resolvedPath);
    files.removeDuplicates();
    *reached = std::move(files);
    return true;
}

namespace {
/* The revision directories of @p root: owned names, real directories, no link. */
QStringList
revisionDirectories(const QString& root) {
    QStringList dirs;
    const QDir directory(root);
    for (const auto& name : directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) {
        if (revisionName(name) && realDirectory(QFileInfo(directory.filePath(name)))) {
            dirs.append(name);
        }
    }
    return dirs;
}

void
cleanBundle(const BundleRevisions& bundle, const QStringList& kept,
            const std::function<QStringList(bool* ok)>& journal) {
    const QString root = QDir::cleanPath(bundle.root);
    if (!owned_bundle_root(root)) {
        return;
    }
    // Listed first, then the journal, then the primary: a directory listed here was journaled before it was made, and
    // its commit drops it from the journal only once the primary names it.
    const QStringList revisions = revisionDirectories(root);
    if (revisions.isEmpty()) {
        return;
    }
    bool ok = false;
    const QStringList inFlight = journal(&ok);
    QSet<QString> reached;
    if (!ok || inFlight.contains(root) || !bundle_reached_revisions(bundle.path, root, bundle.type, &reached)) {
        return;
    }
    for (const auto& name : revisions) {
        const QString dir = root + '/' + name;
        if (!reached.contains(name) && !inFlight.contains(dir) && !holds_named_file(dir, kept)) {
            json_store_remove_tree(dir);
        }
    }
}
} // namespace

#ifdef DSD_NEO_TEST_BUNDLE_HOOKS
qsizetype
csv_bundle_test_peak_held_references() {
    return g_peakHeldReferences.load();
}

qsizetype
csv_bundle_test_peak_document_references() {
    return g_peakDocumentReferences.load();
}

void
csv_bundle_test_fail_options_visit(int call) {
    g_visitCalls.store(0);
    g_failVisitCall.store(call);
}

int
csv_bundle_test_opener_probes() {
    return g_openerProbes.load();
}

void
csv_bundle_test_reset_held_references() {
    g_peakHeldReferences.store(0);
    g_peakDocumentReferences.store(0);
    g_openerProbes.store(0);
}
#endif

void
clean_bundle_revisions(const QList<BundleRevisions>& bundles, const QList<LibraryFile>& library,
                       const std::function<QStringList(bool* ok)>& journal) {
    QStringList kept;
    if (bundles.isEmpty() || !kept_library_files(library, &kept)) {
        return;
    }
    for (const auto& bundle : bundles) {
        cleanBundle(bundle, kept, journal);
    }
}
} // namespace dsd_qt
