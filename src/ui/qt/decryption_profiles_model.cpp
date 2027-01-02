// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QHash>
#include <QIODevice>
#include <QJsonValue>
#include <QLatin1String>
#include <QMetaType>
#include <Qt>
#include <QtGlobal>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <string>
#include <utility>
#include "decryption_profiles_model.h"
#include "json_store.h"
#include "saved_systems_model.h"
#include "scan_list_targets.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "stored_int.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <cstdio>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/key_profile_ref.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <memory>
#include <vector>

namespace dsd_qt {
namespace {
QString
uuid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool
validId(const QString& id) {
    return QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]{1,63}$")).match(id).hasMatch();
}

QVariantMap
failure(const QString& text) {
    return {{"ok", false}, {"error", text}};
}

/* The profiles were not saved: @p text, or why none is now. */
QVariantMap
not_saved(const QString& text) {
    const QVariantMap refusal = own_lists_refusal();
    return failure(refusal.isEmpty() ? text : refusal.value(QStringLiteral("text")).toString());
}

/* Whether a scan entry's own decryption choice applies (scan_list_entry_takes_keys()): an analog entry (issue #526) and
   one of a protocol with no keys of its own (issue #890: YSF, D-STAR, M17, TETRA DMO) carry none: the editor hides the
   choice and the starter resolves none, so a profile it still names is not one it uses. */
bool
scanEntryTakesKeys(const QVariantMap& entry, const SavedSystemsModel* systems) {
    const QString flag = entry.value("kind").toString() == QStringLiteral("system") && systems
                             ? systems->getByUid(entry.value("systemUid").toString()).value("decodeFlag").toString()
                             : QString();
    return scan_list_entry_takes_keys(entry, flag);
}

/**
 * Whether @p path lies below <root>/decryption with no symlink or junction among its existing components from @p
 * folder, the root, down, the path itself included. Key files are written in the clear, so a planted link there (a
 * restored setup keeps what it does not own under decryption/, issue #580) must never steer them anywhere else.
 */
bool
reachedThroughNoLink(const QString& folder, const QString& path) {
    const QString root = QDir::cleanPath(folder);
    if (root.size() < 2 || !QDir::isAbsolutePath(root) || QDir::cleanPath(path) != path
        || !path.startsWith(root + QStringLiteral("/decryption/"))) {
        return false;
    }
    QString current = root;
    for (const QString& part : path.mid(root.size() + 1).split(QLatin1Char('/'))) {
        current += QLatin1Char('/') + part;
        const QFileInfo info(current);
        if (info.isSymLink() || info.isJunction()) {
            return false;
        }
        if (!info.exists()) {
            break; // nothing exists below a missing component
        }
    }
    return true;
}

/* Makes the folder for the key files of the profile @p uid in the library @p root, which has to be there. Each is the
   user's alone, on Windows too, and no link: a file in it is as private. */
bool
privateFolders(const QString& root, const QString& uid) {
    const QByteArray library = root.toUtf8();
    const QByteArray all = library + "/decryption";
    return dsd_managed_private_dir_there(library.constData()) == 0 && dsd_managed_private_dir(all.constData()) == 0
           && dsd_managed_private_dir((all + '/' + uid.toUtf8()).constData()) == 0;
}

/**
 * Write a key file privately (owner-only, through QSaveFile). Refused, with nothing written, unless the file and its
 * directories lie inside @p root/decryption, reached through no link, before and after its directories are made.
 */
bool
privateWrite(const QString& root, const QString& path, const QByteArray& bytes) {
    const QString directory = QFileInfo(path).absolutePath();
    if (!reachedThroughNoLink(root, path) || !QDir().mkpath(directory) || !reachedThroughNoLink(root, path)) {
        return false;
    }
    const QString inside = QFileInfo(root + QStringLiteral("/decryption")).canonicalFilePath();
    const QString canonicalRoot = QFileInfo(root).canonicalFilePath();
    const QString canonicalDirectory = QFileInfo(directory).canonicalFilePath();
    if (canonicalRoot.isEmpty() || inside != canonicalRoot + QStringLiteral("/decryption")
        || !canonicalDirectory.startsWith(inside + QLatin1Char('/'))) {
        return false;
    }
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
           && file.write(bytes) == bytes.size() && file.commit();
}

QString
protocolFor(const QString& flags) {
    // -mq is the P25 Simulcast preset, as Util.decryptionProtocol() and dsd_session::profile_compatible() read it.
    if (flags.contains("-ft") || flags.contains("-f1") || flags.contains("-f2") || flags.contains("-mq")) {
        return "p25";
    }
    if (flags.contains("-fs")) {
        return "dmr";
    }
    if (flags.contains("-fi") || flags.contains("-fn")) {
        return "nxdn";
    }
    if (flags.contains("-fz")) {
        return "m17";
    }
    // -fp is ProVoice, not dPMR, and no profile protocol describes it. dPMR (-fm) migrates as mixed too: a legacy key
    // of any type stays usable, as before.
    return "mixed";
}

QVariantList
withoutMaterial(const QVariantList& entries) {
    QVariantList result;
    for (const auto& value : entries) {
        auto entry = value.toMap();
        entry.insert("configured", !entry.value("material").toString().isEmpty());
        entry.remove("material");
        result.append(entry);
    }
    return result;
}

bool
hasCompiled(const QVariantMap& row) {
    return row.value("compiled").typeId() == QMetaType::QVariantMap;
}

/* Issue #1037 B4: whether @p reference is a key profile reference (dsd_key_profile_ref_valid()), judged on all of its
   UTF-8 bytes: a U+0000 inside it is refused, never read as the end of the text C would see (S14). */
bool
validReference(const QString& reference) {
    const QByteArray bytes = reference.toUtf8();
    return !bytes.contains('\0') && dsd_key_profile_ref_valid(bytes.constData()) != 0;
}

/* What a use of the stored @p row reads of it, as the library keeps a record; none when it cannot read it. A row that
   fails is kept as stored, definition and reference, until a user save gives it a fresh one. A direct key only in the mode
   that uses it: in another one nothing shows what is wrong with it, and saving again would not help. */
std::vector<dsd_library::Row>
recordOf(const QVariantMap& row) {
    QJsonObject record;
    const bool direct = row.value("mode").toString() == QStringLiteral("direct");
    for (const char* key : {"mode", "directValue", "runtimeRef", "compiled"}) {
        if (row.contains(QLatin1String(key)) && (direct || qstrcmp(key, "directValue") != 0)) {
            record.insert(QLatin1String(key), QJsonValue::fromVariant(row.value(QLatin1String(key))));
        }
    }
    QByteArray text = QJsonDocument(QJsonArray{record}).toJson(QJsonDocument::Compact);
    std::vector<dsd_library::Row> rows = dsd_library::split_rows(dsd_library::Store::Profiles, text.constData(),
                                                                 static_cast<std::size_t>(text.size()), {})
                                             .rows;
    DSD_SECURE_ZERO(text.data(), static_cast<std::size_t>(text.size()));
    for (dsd_library::Row& found : rows) {
        found.uid = to_text(row.value("uid").toString());
    }
    return rows;
}

QVariant
numberOf(const dsd_session::OptionalInt& number) {
    return number.valid ? QVariant(number.value) : QVariant();
}

/* What a profile put into @p system, by the names of a saved system's fields. */
QVariantMap
fieldsOf(const dsd_session::SystemInput& system) {
    const dsd_session::ProfileInput& profile = system.profile;
    QStringList vendorArgs;
    std::transform(profile.vendor_args.begin(), profile.vendor_args.end(), std::back_inserter(vendorArgs), to_qstring);
    return {{"encKeyType", to_qstring(system.key_type)},
            {"encKeyValue", to_qstring(system.key_value)},
            {"encForceKey", numberOf(system.force_key)},
            {"keyCsvPath", to_qstring(system.key_csv)},
            {"keyCsvHex", system.key_csv_hex},
            {"keysHexCsvPath", to_qstring(profile.keys_hex_csv)},
            {"keysDecCsvPath", to_qstring(profile.keys_dec_csv)},
            {"dmrTgKeyCsvPath", to_qstring(profile.dmr_tg_key_csv)},
            {"dmrTgKeyClear", profile.dmr_tg_key_clear},
            {"decryptionProtocol", to_qstring(profile.protocol)},
            {"decryptionProfileRef", to_qstring(profile.reference)},
            {"decryptionSelectionMode", to_qstring(profile.mode)},
            {"decryptionClearKeys", profile.clear_keys},
            {"decryptionLegacy", profile.legacy},
            {"decryptionForce", numberOf(profile.force)},
            {"decryptionVendorArgs", vendorArgs}};
}

void
removeFiles(const std::vector<dsd_library::PickedFile>& files) {
    for (const auto& file : files) {
        QFile::remove(to_qstring(file.path));
    }
}

/* Takes the mark of the key file @p path, just written, from the open file, and says whether @p bytes are in it. */
bool
markWritten(const QString& path, const QByteArray& bytes, dsd_file_mark_t* mark) {
    FILE* const file = dsd_fopen_existing_regular_file(path.toUtf8().constData(), "rb");
    if (file == nullptr) {
        return false;
    }
    QByteArray found(bytes.size() + 1, '\0');
    const std::size_t size = std::fread(found.data(), 1, static_cast<std::size_t>(found.size()), file);
    const bool same = dsd_file_stream_mark(file, mark) == 0 && found.left(static_cast<qsizetype>(size)) == bytes;
    DSD_SECURE_ZERO(found.data(), static_cast<std::size_t>(found.size()));
    (void)std::fclose(file);
    return same;
}

QVariantMap
mapOf(const dsd_library::Row& record) {
    return shared_objects(dsd_library::Store::Profiles, {record}).at(0).toObject().toVariantMap();
}
} // namespace

bool
DecryptionProfilesModel::validUid(const QString& uid) {
    return validId(uid);
}

DecryptionProfilesModel::DecryptionProfilesModel(QObject* parent)
    : QAbstractListModel(parent), m_lists(SharedLists::instance()) {
    if (m_lists != nullptr) {
        m_lists->setRemovesKeyFiles(&dsd_library::Library::remove_made_files,
                                    &dsd_library::Library::remove_left_key_files);
        m_lists->whenRead(this, [this] { showShared(); }); // first: what is shown can be saved, and read again
        showShared();
        return;
    }
    QSet<QString> ids;
    for (const auto& value : json_store_load_array(QStringLiteral("decryption_profiles.json"))) {
        const auto row = value.toObject().toVariantMap();
        const auto id = row.value("uid").toString();
        if (validId(id) && !ids.contains(id)) {
            m_rows.append(row);
            ids.insert(id);
        }
    }
    compileLoadedRows();
}

QString
DecryptionProfilesModel::keyRoot() const {
    return m_lists != nullptr
               ? QDir::fromNativeSeparators(QString::fromUtf8(dsd_managed_config_dir())) + QStringLiteral("/library")
               : json_store_root();
}

/* One without an id that can name its folder, and a second one with an id, are not shown, as on the window's own
   lists. */
void
DecryptionProfilesModel::showShared() {
    showRows(m_lists->shown());
    if (m_read) {
        compileShared();
    }
    m_lists->removeLeftKeyFiles(); // it says itself why it cannot
}

void
DecryptionProfilesModel::showRows(const dsd_library::Library& library) {
    m_read = library.state(dsd_library::Store::Profiles) == dsd_library::StoredRows::State::Whole;
    QList<QVariantMap> rows;
    QHash<QString, SharedRow> records;
    for (const dsd_library::Row& record : library.rows(dsd_library::Store::Profiles)) {
        const QString uid = to_qstring(record.uid);
        if (validId(uid) && !records.contains(uid)) {
            rows.append(mapOf(record));
            records.insert(uid, std::make_shared<const dsd_library::Row>(record));
        }
    }
    m_records = std::move(records);
    if (m_rows == rows) {
        m_rows = std::move(rows); // a number there is equal to its digits here
        return;
    }
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
    Q_EMIT countChanged();
}

/* compileLoadedRows() in the library: each profile is a save of its own, so that one that another program changes does
   not keep the others from it. One that cannot be compiled or saved now is tried with the next reading. */
void
DecryptionProfilesModel::compileShared() {
    if (m_compiling) {
        return; // a save read the lists again
    }
    m_compiling = true;
    KeyFileAdmissions admissions;
    QStringList ids;
    for (const QVariantMap& row : std::as_const(m_rows)) {
        if (!hasCompiled(row)) {
            ids.append(row.value("uid").toString());
        }
    }
    for (const QString& uid : std::as_const(ids)) {
        const bool ready = readyToSave() == dsd_library::Status::Ok; // for each: it can show others by now
        QVariantMap row = m_rows.value(rowForUid(uid));
        KeyFiles staged;
        if (!ready || row.isEmpty() || hasCompiled(row) || !compileLoaded(&row, &staged, &admissions)) {
            continue;
        }
        const QVariantMap answer = shareProfile(open_record(m_records.value(uid)), row, staged, {});
        if (!answer.value("ok").toBool()) {
            LOG_WARN("Decryption profile %s compiled at load could not be saved: %s\n", qUtf8Printable(uid),
                     qUtf8Printable(answer.value("error").toString()));
        }
    }
    m_compiling = false;
}

/* Issue #580: a restored store carries profile definitions only, never a compiled form, so a row stored without one is
   compiled here through the editor's own validation into fresh files under decryption/<uid>/. The compiled rows are
   persisted together; if that fails their files are removed and they stay uncompiled, to be tried again on the next
   load. A row that cannot compile stays as stored, and configuration() asks for it to be saved again. Both failures
   are logged by profile reference and reason, never material. A row that already has a compiled form is kept as
   stored, even one whose references are not references (issue #1037 B4): configuration() refuses it, and only a user
   save replaces them. A row stored without a runtime reference gets a fresh one; one stored with a reference that is
   no reference ("" included) is not compiled. An attached key CSV that several rows name is read once per format. */
void
DecryptionProfilesModel::compileLoadedRows() {
    auto next = m_rows;
    KeyFiles staged;
    KeyFileAdmissions admissions;
    bool compiled = false;
    for (auto& row : next) {
        KeyFiles files;
        if (!hasCompiled(row) && compileLoaded(&row, &files, &admissions)) {
            staged.insert(staged.end(), files.cbegin(), files.cend());
            compiled = true;
        }
    }
    if (!compiled) {
        return;
    }
    if (!persist(next)) {
        removeFiles(staged);
        LOG_WARN(
            "Decryption profiles compiled at load could not be persisted; they compile again on the next start.\n");
        return;
    }
    m_rows = std::move(next);
}

bool
DecryptionProfilesModel::compileLoaded(QVariantMap* row, KeyFiles* staged, KeyFileAdmissions* admissions) const {
    auto candidate = *row;
    /* Only a row stored without one gets a fresh reference; a supplied one, "" included, is judged as stored. */
    if (!candidate.contains("runtimeRef")) {
        candidate.insert("runtimeRef", uuid());
    }
    /* A stored reference that is no reference is never compiled: only a user save replaces it. */
    QString error =
        validReference(candidate.value("runtimeRef").toString()) ? QString() : tr("Invalid profile reference.");
    if (error.isEmpty() && compile(candidate, &error, staged, admissions)) {
        *row = std::move(candidate);
        return true;
    }
    removeFiles(*staged);
    LOG_WARN("Decryption profile %s could not be compiled at load: %s\n", qUtf8Printable(row->value("uid").toString()),
             qUtf8Printable(error));
    return false;
}

int
DecryptionProfilesModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : count();
}

QHash<int, QByteArray>
DecryptionProfilesModel::roleNames() const {
    return {{Qt::UserRole + 1, "uid"},
            {Qt::UserRole + 2, "label"},
            {Qt::UserRole + 3, "protocol"},
            {Qt::UserRole + 4, "mode"}};
}

QVariant
DecryptionProfilesModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    return metadata(m_rows[index.row()]).value(QString::fromUtf8(roleNames().value(role)));
}

int
DecryptionProfilesModel::rowForUid(const QString& uid) const {
    for (int i = 0; i < count(); ++i) {
        if (m_rows[i].value("uid").toString() == uid) {
            return i;
        }
    }
    return -1;
}

void
DecryptionProfilesModel::setReferences(SavedSystemsModel* systems, ScanListsModel* scans) {
    m_systems = systems;
    m_scans = scans;
}

QString
DecryptionProfilesModel::newReference() const {
    QString reference;
    do {
        reference = uuid();
    } while (rowForUid(reference) >= 0);
    return reference;
}

QVariantMap
DecryptionProfilesModel::metadata(QVariantMap row) {
    row.insert("keyConfigured", !row.value("directValue").toString().isEmpty());
    row.remove("directValue");
    row.insert("vendorConfigured", !row.value("vendorValue").toString().isEmpty());
    row.remove("vendorValue");
    row.remove("compiled");
    row.remove("pastRuntimeRefs");
    row.insert("keys", withoutMaterial(row.value("keys").toList()));
    row.insert("keyCount", row.value("keySource").toString() == "csv" ? -1 : row.value("keys").toList().size());
    return row;
}

QVariantMap
DecryptionProfilesModel::get(const QString& uid) const {
    const int i = rowForUid(uid);
    if (i < 0) {
        return {};
    }
    auto result = metadata(m_rows[i]);
    result.insert("useCount", useCount(uid));
    if (m_lists != nullptr) {
        result.insert("opened", QVariant::fromValue(open_record(m_records.value(uid))));
    }
    return result;
}

QVariantMap
DecryptionProfilesModel::startRecord(const QString& uid) const {
    return m_lists == nullptr || rowForUid(uid) < 0
               ? QVariantMap()
               : QVariantMap{{"uid", uid}, {"opened", QVariant::fromValue(open_record(m_records.value(uid)))}};
}

QVariantMap
DecryptionProfilesModel::forRuntimeReference(const QString& reference) const {
    if (reference.isEmpty()) {
        return {};
    }
    for (const auto& row : m_rows) {
        const bool current = row.value("runtimeRef").toString() == reference;
        if (current || row.value("pastRuntimeRefs").toStringList().contains(reference)
            || row.value("uid").toString() == reference) {
            auto result = get(row.value("uid").toString());
            result.insert("outdated", !current);
            if (!current) {
                result.insert("keys", QVariantList());
                result.insert("keyCount", -1);
            }
            return result;
        }
    }
    return {};
}

void
DecryptionProfilesModel::retainForSession(const QString& uid) {
    if (rowForUid(uid) < 0 || m_sessionReferences.contains(uid)) {
        return;
    }
    m_sessionReferences.insert(uid);
    Q_EMIT countChanged();
}

void
DecryptionProfilesModel::releaseSessionReferences() {
    if (m_sessionReferences.isEmpty()) {
        return;
    }
    m_sessionReferences.clear();
    Q_EMIT countChanged();
}

QVariantList
DecryptionProfilesModel::entries() const {
    QVariantList result;
    for (const auto& row : m_rows) {
        result.append(get(row.value("uid").toString()));
    }
    return result;
}

QStringList
DecryptionProfilesModel::profilesReferencingPath(const QString& path) const {
    QStringList names;
    if (path.isEmpty()) {
        return names;
    }
    for (const auto& row : m_rows) {
        for (const auto* field : {"legacyCsvPath", "mappingCsvPath", "vendorCsvPath"}) {
            if (row.value(field).toString() == path) {
                names.append(row.value("label").toString());
                break;
            }
        }
    }
    return names;
}

int
DecryptionProfilesModel::useCount(const QString& uid) const {
    int uses = m_sessionReferences.contains(uid) ? 1 : 0;
    if (m_systems) {
        for (int i = 0; i < m_systems->count(); ++i) {
            uses += m_systems->get(i).value("decryptionProfileUid").toString() == uid;
        }
    }
    if (m_scans) {
        for (int i = 0; i < m_scans->count(); ++i) {
            const auto scanEntries = m_scans->get(i).value("entries").toList();
            uses += static_cast<int>(
                std::count_if(scanEntries.cbegin(), scanEntries.cend(), [this, &uid](const QVariant& value) {
                    const auto entry = value.toMap();
                    return entry.value("decryptionProfileUid").toString() == uid
                           && scanEntryTakesKeys(entry, m_systems);
                }));
        }
    }
    return uses;
}

QVariantList
DecryptionProfilesModel::directTypes(const QString& protocol) const {
    const auto type = [](const char* id, const char* label) { return QVariantMap{{"id", id}, {"label", label}}; };
    if (protocol == "m17") {
        return {type("m17Scrambler", "M17 scrambler (8/16/24 bit)"), type("m17Aes", "M17 AES (128/192/256 bit)")};
    }
    if (protocol == "dpmr") {
        return {type("scrambler", "dPMR scrambler")};
    }
    if (protocol == "dstar" || protocol == "ysf") {
        return {};
    }
    QVariantList result;
    if (protocol == "dmr" || protocol == "mixed") {
        result << type("basic", "Motorola Basic Privacy");
    }
    result << type("rc4", "RC4 / DES") << type("hex", "Hytera / AES");
    if (protocol == "nxdn" || protocol == "mixed") {
        result << type("scrambler", "NXDN / dPMR scrambler");
    }
    return result;
}

QVariantList
DecryptionProfilesModel::vendorTypes() const {
    return {QVariantMap{{"id", "tytBp"}, {"label", "TYT Basic · 16-bit hex · simplex only"}},
            QVariantMap{{"id", "tytPc4"}, {"label", "TYT PC4 · 32 or 64 hex digits"}},
            QVariantMap{{"id", "tytEp"}, {"label", "TYT Enhanced · 32 hex digits"}},
            QVariantMap{{"id", "retevis"}, {"label", "Retevis RC2 · 32 or 64 hex digits"}},
            QVariantMap{{"id", "baofeng"}, {"label", "Baofeng PC5 · 32 or 64 hex digits"}},
            QVariantMap{{"id", "csi"}, {"label", "Connect Systems EE72 · 18 hex digits"}},
            QVariantMap{{"id", "kenwood"}, {"label", "Kenwood · decimal 0–32767"}},
            QVariantMap{{"id", "anytone"}, {"label", "Anytone Basic · 16-bit hex"}},
            QVariantMap{{"id", "static"}, {"label", "Static keystream · bits:hex[:offset:step]"}},
            QVariantMap{{"id", "vertex"}, {"label", "Vertex · key to keystream CSV"}}};
}

static bool
vendorHex(const QString& type, QString& value) {
    if (!QRegularExpression("^[0-9A-F]+$").match(value).hasMatch()) {
        return false;
    }
    const int n = value.size();
    if (type == "tytBp" || type == "anytone") {
        if (n > 4) {
            return false;
        }
    } else if (type == "csi") {
        if (n != 18) {
            return false;
        }
    } else if (type == "tytEp") {
        if (n != 32) {
            return false;
        }
        value.insert(16, ' ');
    } else if (n != 32 && n != 64) {
        return false;
    }
    return true;
}

/* Vendor hex keeps its own grammar: ASCII whitespace and a leading 0x dropped, nothing else. The wider grouping
   session_args_key_hex_normalize() accepts is for direct and managed hex keys only. */
static QString
vendorHexNormalize(const QString& raw) {
    QString value = raw;
    value.remove(QRegularExpression(QStringLiteral("[ \\t\\n\\r\\f\\v]")));
    if (value.startsWith(QLatin1String("0x"), Qt::CaseInsensitive)) {
        value.remove(0, 2);
    }
    return value.toUpper();
}

#ifdef DSD_NEO_TEST_HOOKS
static int g_keyFileAdmissions = 0;

int
DecryptionProfilesModel::keyFileAdmissionsForTest() {
    return g_keyFileAdmissions;
}
#endif

/* Whether the key loader takes @p path as a -K (@p hex) or -k file: a file with data rows none of which loads fails the
   start (issue #1037 S6). Judging it reads the whole file, so a batch (the definitions compiled at load, a legacy
   migration) judges each file and format once: @p admissions, when given, keeps what it found. */
static bool
keyFileAdmitted(const QString& path, bool hex, QHash<QString, bool>* admissions, bool marked) {
    QString key = (hex ? QStringLiteral("hex:") : QStringLiteral("dec:")) + path;
    if (marked) { // the library is told which file it was: the verdict is for no other one
        const dsd_library::PickedFile file = dsd_library::pick_file(to_text(path));
        key += QLatin1Char(':') + file_mark_text(file.mark, file.record);
    }
    if (admissions) {
        const auto known = admissions->constFind(key);
        if (known != admissions->cend()) {
            return known.value();
        }
    }
#ifdef DSD_NEO_TEST_HOOKS
    g_keyFileAdmissions++;
#endif
    dsd_csv_validation counts = {0U, 0U, 0U};
    const bool admitted = dsd_csv_admit_key_file(path.toUtf8().constData(), hex ? 1 : 0, &counts) == 0;
    if (admissions) {
        admissions->insert(key, admitted);
    }
    return admitted;
}

namespace {
/* A string's UTF-8 form in a buffer of its own, wiped when it goes, on every exit of the scope that holds it. The
   QString it came from, and any copy of it, is implicitly shared and is not wiped (see qstring_scrub.h). */
class WipedUtf8 {
  public:
    explicit WipedUtf8(const QString& text) : m_bytes(text.toUtf8()) {}

    WipedUtf8(const WipedUtf8&) = delete;
    WipedUtf8& operator=(const WipedUtf8&) = delete;

    ~WipedUtf8() {
        if (!m_bytes.isEmpty()) {
            DSD_SECURE_ZERO(m_bytes.data(), static_cast<size_t>(m_bytes.size()));
        }
    }

    const QByteArray&
    bytes() const {
        return m_bytes;
    }

  private:
    QByteArray m_bytes;
};
} // namespace

static bool
vendorError(QString* error, const QString& message) {
    if (error) {
        *error = message;
    }
    return false;
}

/* A static keystream (-S) spec, checked as the decoder reads it: its UTF-8 bytes, refused with a NUL among them (the
   decoder would read only the part before it) or past 511 bytes, then by the -S grammar, whose reason the refusal
   names as the command line does. The bytes are wiped on every exit. */
static bool
compileStaticSpec(const QString& raw, QString* error) {
    const WipedUtf8 spec(raw);
    if (spec.bytes().contains('\0')) {
        return vendorError(error, QObject::tr("Static keystream: remove the NUL character."));
    }
    int reason = DSD_STATIC_KS_TOO_LONG;
    if (static_cast<size_t>(spec.bytes().size()) <= DSD_STATIC_KS_MAX_TEXT) {
        (void)dsd_vendor_key_check(DSD_VENDOR_KEY_STATIC, spec.bytes().constData(), &reason);
    }
    if (reason == DSD_STATIC_KS_OK) {
        return true;
    }
    const QString format = QString::fromUtf8(dsd_vendor_key_grammar_phrase(DSD_VENDOR_KEY_STATIC));
    if (reason == DSD_STATIC_KS_SHAPE) {
        return vendorError(error, QObject::tr("Static keystream: must be %1.").arg(format));
    }
    return vendorError(error, QObject::tr("Static keystream: %1 (format %2).")
                                  .arg(QString::fromUtf8(dsd_static_ks_reason_text(reason)), format));
}

/* The Vertex keystream CSV's stored path, checked before anything opens it: it is there, and holds no NUL (the decoder
   would open only the part before it) or other control character. */
static bool
vertexPathUsable(const QString& path, QString* error) {
    if (path.isEmpty()) {
        return vendorError(error, QObject::tr("Select the Vertex keystream CSV."));
    }
    const bool control =
        std::any_of(path.cbegin(), path.cend(), [](QChar ch) { return ch.category() == QChar::Other_Control; });
    if (control) {
        return vendorError(error, QObject::tr("The Vertex keystream CSV path has a control character. Reselect it "
                                              "in Imported files."));
    }
    return true;
}

static bool
compileVendor(QVariantMap& row, QVariantMap& compiled, QString* error) {
    const QString type = row.value("vendorType").toString();
    const QMap<QString, QString> flags{{"tytBp", "-2"},
                                       {"tytPc4", "-!"},
                                       {"tytEp", "-5"},
                                       {"retevis", "-@"},
                                       {"baofeng", "--dmr-baofeng-pc5"},
                                       {"csi", "--dmr-csi-ee72"},
                                       {"kenwood", "-9"},
                                       {"anytone", "-A"},
                                       {"static", "-S"},
                                       {"vertex", "--dmr-vertex-ks-csv"}};
    if (!flags.contains(type)) {
        return false;
    }
    // Each kind reads its own value: only the hex kinds go through the hex normalization.
    QString value;
    if (type == "vertex") {
        value = row.value("vendorCsvPath").toString();
        if (!vertexPathUsable(value, error)) {
            return false;
        }
        dsd_csv_validation counts = {};
        if (dsd_csv_validate_vertex_file(value.toUtf8().constData(), &counts) != 0 || !counts.accepted) {
            return false;
        }
    } else if (type == "static") {
        const QString raw = row.value("vendorValue").toString();
        if (!compileStaticSpec(raw, error)) {
            return false;
        }
        value = raw.trimmed();
    } else if (type == "kenwood") {
        value = row.value("vendorValue").toString().trimmed();
        if (!QRegularExpression("^[0-9]{1,5}$").match(value).hasMatch() || value.toUInt() > 32767) {
            return false;
        }
    } else {
        value = vendorHexNormalize(row.value("vendorValue").toString());
        if (!vendorHex(type, value)) {
            return false;
        }
    }
    compiled.insert("decryptionVendorArgs", QStringList{flags.value(type), value});
    return true;
}

bool
DecryptionProfilesModel::persist(const QList<QVariantMap>& rows) const {
    QJsonArray array;
    for (const auto& row : rows) {
        array.append(QJsonObject::fromVariantMap(row));
    }
    return own_lists_refusal().isEmpty() && json_store_save_array(QStringLiteral("decryption_profiles.json"), array);
}

namespace {
bool
profileError(QString* error, const QString& message) {
    *error = message;
    return false;
}

/* The managed key formats in the order the editor lists them: id, short name, width (hex digits; 16 means up to 16,
   0 a decimal key), and the label's width note. */
struct ManagedKind {
    const char* id;
    const char* name;
    int hexDigits;
    const char* detail;
};

const ManagedKind kManagedKinds[] = {
    {"scalar", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "DES / RC4 / ADP"), 16,
     QT_TRANSLATE_NOOP("DecryptionProfilesModel", "up to 16 hex digits")},
    {"aes128", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "AES-128"), 32,
     QT_TRANSLATE_NOOP("DecryptionProfilesModel", "32 hex digits")},
    {"aes256", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "AES-256"), 64,
     QT_TRANSLATE_NOOP("DecryptionProfilesModel", "64 hex digits")},
    {"tdea", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "Triple DES"), 48,
     QT_TRANSLATE_NOOP("DecryptionProfilesModel", "48 hex digits")},
    {"basic", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "Basic Privacy"), 0, "0–255"},
    {"scrambler", QT_TRANSLATE_NOOP("DecryptionProfilesModel", "Scrambler"), 0, "0–32767"},
};

const ManagedKind*
managedKind(const QString& id) {
    const auto* end = std::end(kManagedKinds);
    const auto* found = std::find_if(std::begin(kManagedKinds), end,
                                     [&id](const ManagedKind& kind) { return id == QLatin1String(kind.id); });
    return found == end ? nullptr : found;
}

QString
kindName(const ManagedKind& kind) {
    return QCoreApplication::translate("DecryptionProfilesModel", kind.name);
}

/* Keyring cells a key of @p kind fills: its ID, then ID+0x101, +0x201 and +0x301 for each further 16 hex digits. */
int
managedWordCount(const ManagedKind& kind) {
    return kind.hexDigits > 16 ? kind.hexDigits / 16 : 1;
}

QString
keyKindOf(const QVariantMap& key) {
    return key.value("kind", "scalar").toString();
}

bool
managedKindAllowed(const QString& kind, const QString& protocol) {
    if (protocol == "mixed") {
        return true;
    }
    if (kind == "basic") {
        return protocol == "dmr";
    }
    if (kind == "scrambler") {
        return protocol == "nxdn";
    }
    if (kind == "tdea") {
        return protocol == "p25";
    }
    return kind != "aes128" || protocol != "nxdn";
}

/* How a key reads in a message: "Dispatch" (ID 1A), "Dispatch" (destination 1234), or ID 1A with no label. */
QString
keyDescription(const QVariantMap& key) {
    quint32 id = 0;
    const bool ok = stored_uint32(key.value("keyId"), &id);
    const bool destination = key.value("lookup").toString() == "destination";
    const QString label = key.value("label").toString().trimmed();
    if (!ok) {
        return label.isEmpty() ? QString() : QStringLiteral("\"%1\"").arg(label);
    }
    const QString where = destination ? QObject::tr("destination %1").arg(id)
                                      : QObject::tr("ID %1").arg(QString::number(id, 16).toUpper());
    return label.isEmpty() ? where : QStringLiteral("\"%1\" (%2)").arg(label, where);
}

/* A save-time error that names the key it is about: Key "Dispatch" (ID 1): <message>. */
QString
namedKeyError(const QVariantMap& key, const QString& message) {
    const QString name = keyDescription(key);
    return name.isEmpty() ? message : QObject::tr("Key %1: %2").arg(name, message);
}

/* The material checks for @p raw as a key of @p kind, with the 16-hex-digit words it imports as on success. */
QString
managedMaterialError(const ManagedKind& kind, const QString& protocol, const QString& raw, QStringList* words) {
    if (raw.trimmed().isEmpty()) {
        return QObject::tr("Enter the key material.");
    }
    if (kind.hexDigits == 0) {
        if (!session_args_key_valid(QLatin1String(kind.id), raw)) {
            return QObject::tr("%1 keys are decimal %2.")
                .arg(kindName(kind), QCoreApplication::translate("DecryptionProfilesModel", kind.detail));
        }
        *words = {QString::number(raw.trimmed().toULongLong(), 16)};
        return {};
    }
    const QString material = session_args_key_hex_normalize(raw);
    if (!QRegularExpression("^[0-9A-F]+$").match(material).hasMatch()) {
        return QObject::tr("Key material is hex: use only 0-9 and A-F.");
    }
    const int digits = static_cast<int>(material.size());
    if (kind.hexDigits == 16 && digits > 16) {
        const auto* end = std::end(kManagedKinds);
        const auto* wider = std::find_if(std::begin(kManagedKinds), end, [digits, &protocol](const ManagedKind& other) {
            return other.hexDigits == digits && managedKindAllowed(QLatin1String(other.id), protocol);
        });
        if (wider != end) {
            return QLatin1String(wider->id) == "tdea"
                       ? QObject::tr("%1 hex digits is a %2 key. Choose %2.").arg(digits).arg(kindName(*wider))
                       : QObject::tr("%1 hex digits is an %2 key. Choose %2.").arg(digits).arg(kindName(*wider));
        }
        return QObject::tr("%1 takes up to 16 hex digits; %2 entered.").arg(kindName(kind)).arg(digits);
    }
    if (kind.hexDigits > 16 && digits != kind.hexDigits) {
        return QObject::tr("%1 needs %2 hex digits; %3 entered.").arg(kindName(kind)).arg(kind.hexDigits).arg(digits);
    }
    words->clear();
    for (int at = 0; at < digits; at += 16) {
        *words << material.mid(at, 16);
    }
    return {};
}

/* A key's ID and lookup as the keyring sees them. */
struct ManagedSlot {
    quint32 id = 0;
    bool destination = false;
    quint32 base = 0;
};

/* The ID, lookup and format checks for one key, in the order compile() applies them; @p idParsed / @p id is its key
   ID as parsed. Fills @p slot on success. */
/* The lookup and ID range checks of managedSlotError(). */
QString
managedIdError(bool destination, bool idParsed, quint32 id, const QString& protocol) {
    if (destination && protocol == "p25") {
        return QObject::tr("P25 selects keys by the received key ID; destination lookup is not available.");
    }
    if (destination && (!idParsed || id == 0 || id > 0xFFFFFFU)) {
        return QObject::tr("Destination IDs are decimal 1 to 16777215.");
    }
    if (!destination && (!idParsed || id > (protocol == "dmr" ? 0xFFU : 0xFFFFU))) {
        return protocol == "dmr" ? QObject::tr("DMR key IDs are hex 0 to FF.")
                                 : QObject::tr("Key IDs are hex 0 to FFFF.");
    }
    return {};
}

QString
managedSlotError(const QVariantMap& key, bool idParsed, quint32 id, const QString& protocol, ManagedSlot* slot) {
    const ManagedKind* kind = managedKind(keyKindOf(key));
    if (!kind) {
        return QObject::tr("Choose a key format.");
    }
    const bool destination = key.value("lookup").toString() == "destination";
    QString idError = managedIdError(destination, idParsed, id, protocol);
    if (!idError.isEmpty()) {
        return idError;
    }
    if (!managedKindAllowed(QLatin1String(kind->id), protocol)) {
        return QObject::tr("%1 keys are not available for this profile protocol.").arg(kindName(*kind));
    }
    if (destination && managedWordCount(*kind) != 1) {
        return QObject::tr("Destination lookup supports scalar legacy keys only.");
    }
    slot->id = id;
    slot->destination = destination;
    slot->base = destination ? keyring_destination_index(id) : id;
    return {};
}

QString
legacyDestinationError(const ManagedSlot& slot, const QStringList& words) {
    bool ok = false;
    if (slot.destination && (words.size() != 1 || words[0].toULongLong(&ok, 16) > 0xFFFFFFFFFFULL || !ok)) {
        return QObject::tr("Legacy destination lookup takes keys of at most 40 bits (10 hex digits).");
    }
    return {};
}

struct ManagedCollection {
    QByteArray hex{"keyid,value0,value1,value2,value3\n"}, dec{"keyid,value\n"};
    bool haveHex = false, haveDec = false;
    QHash<quint32, QString> occupied; // keyring cell -> the key description that holds it
    QSet<QString> references;
};

const quint32 kSegmentOffsets[] = {0, 0x101, 0x201, 0x301};

/* Why the @p count keyring cells from @p base collide with a key already in @p collection, or empty. */
QString
managedCollisionError(const ManagedCollection& collection, quint32 base, int count) {
    for (int i = 0; i < count; ++i) {
        const auto held = collection.occupied.constFind(base + kSegmentOffsets[i]);
        if (held != collection.occupied.cend()) {
            const QString other =
                held.value().isEmpty() ? QObject::tr("another key") : QObject::tr("key %1").arg(*held);
            return QObject::tr("Uses the same keyring cells as %1. Keys wider than 16 hex digits also take ID+101, "
                               "ID+201 and ID+301 in turn.")
                .arg(other);
        }
    }
    return {};
}

void
occupyManagedKey(ManagedCollection& collection, const QString& ref, quint32 base, int count, const QString& owner) {
    collection.references.insert(ref);
    for (int i = 0; i < count; ++i) {
        if (!collection.occupied.contains(base + kSegmentOffsets[i])) {
            collection.occupied.insert(base + kSegmentOffsets[i], owner);
        }
    }
}

bool
reserveManagedKey(ManagedCollection& collection, const QVariantMap& key, quint32 base, int count, QString* error) {
    const QString ref = key.value("uid").toString();
    if (!validId(ref) || collection.references.contains(ref)) {
        return profileError(error, QObject::tr("Key references must be unique."));
    }
    const QString collision = managedCollisionError(collection, base, count);
    if (!collision.isEmpty()) {
        return profileError(error, collision);
    }
    occupyManagedKey(collection, ref, base, count, keyDescription(key));
    return true;
}

/* Every check for one key in its collection (ID and lookup, format, material, then its keyring cells), appending its
   import rows on success. keyEntryError() runs the same helpers in the same order. */
bool
appendManagedKey(ManagedCollection& collection, const QVariantMap& key, const QString& protocol, QString* error) {
    quint32 id = 0;
    bool ok = stored_uint32(key.value("keyId"), &id);
    ManagedSlot slot;
    QString problem = managedSlotError(key, ok, id, protocol, &slot);
    QStringList words;
    if (problem.isEmpty()) {
        problem =
            managedMaterialError(*managedKind(keyKindOf(key)), protocol, key.value("material").toString(), &words);
    }
    if (problem.isEmpty()) {
        problem = legacyDestinationError(slot, words);
    }
    if (problem.isEmpty()) {
        (void)reserveManagedKey(collection, key, slot.base, static_cast<int>(words.size()), &problem);
    }
    if (!problem.isEmpty()) {
        return profileError(error, namedKeyError(key, problem));
    }
    if (slot.destination) {
        collection.dec += QByteArray::number(id) + ',' + QByteArray::number(words[0].toULongLong(&ok, 16)) + '\n';
        collection.haveDec = true;
    } else {
        collection.hex += QByteArray::number(id, 16) + ',' + words.join(',').toUtf8() + '\n';
        collection.haveHex = true;
    }
    return true;
}

struct ProfileCompiler {
    const QVariantMap& row;
    QString protocol, mode, root, prefix;
    QVariantMap compiled;
    QString* error;
    std::vector<dsd_library::PickedFile>* staged;
    QHash<QString, bool>* admissions; // the batch's judged key CSVs, or null
    bool marked;                      // whether the library is told which files these are

    ProfileCompiler(const QVariantMap& input, const QString& folder, QString* why,
                    std::vector<dsd_library::PickedFile>* files, QHash<QString, bool>* judged, bool shared)
        : row(input), protocol(input.value("protocol", "mixed").toString()),
          mode(input.value("mode", "automatic").toString()), root(folder),
          prefix(root + "/decryption/" + input.value("uid").toString() + "/" + uuid()), error(why), staged(files),
          admissions(judged), marked(shared) {}

    bool
    fail(const QString& message) {
        return profileError(error, message);
    }

    bool
    store(const QString& suffix, const QByteArray& bytes, const QString& field) {
        const QString path = prefix + suffix;
        const QString problem = QObject::tr("Could not store the key collection or overrides.");
        if ((marked && !privateFolders(root, row.value("uid").toString())) || !privateWrite(root, path, bytes)) {
            return fail(problem);
        }
        staged->emplace_back();
        staged->back().path = to_text(path);
        staged->back().key = u"compiled";
        if (marked && !markWritten(path, bytes, &staged->back().mark)) {
            return fail(problem);
        }
        compiled.insert(field, path);
        return true;
    }

    bool
    direct(const QVariantList& types) {
        const QString type = row.value("directType").toString();
        const QString value = row.value("directValue").toString();
        const bool legacy = row.value("legacy").toBool();
        const bool allowed = std::any_of(types.cbegin(), types.cend(),
                                         [&type](const QVariant& item) { return item.toMap().value("id") == type; });
        if ((!allowed && !legacy) || !session_args_key_valid(type, value)) {
            return fail(QObject::tr("The direct key does not match this protocol and key format."));
        }
        const QString rule = legacy ? QString() : session_args_key_protocol_error(protocol, type, value);
        if (!rule.isEmpty()) {
            return fail(rule);
        }
        compiled.insert("encKeyType", type);
        return true;
    }

    bool
    automatic() {
        if (!row.value("legacy").toBool() && QStringList{"m17", "dpmr", "dstar", "ysf"}.contains(protocol)) {
            return fail(
                QObject::tr("This protocol uses a channel/stream profile rather than received-key-ID selection."));
        }
        const QString legacy = row.value("legacyCsvPath").toString();
        const bool csvSource = row.value("keySource", legacy.isEmpty() ? "managed" : "csv").toString() == "csv";
        if (csvSource) {
            if (legacy.isEmpty()) {
                return fail(QObject::tr("Select the attached key CSV."));
            }
            if (!QFileInfo(legacy).isFile() || !QFileInfo(legacy).isReadable()) {
                return fail(QObject::tr("The attached key CSV is missing. Reselect it in Imported files."));
            }
            // A file the key loader refuses (data rows none of which loads, issue #1037 S6) would fail the start.
            const bool hex = row.value("legacyCsvHex").toBool();
            if (!keyFileAdmitted(legacy, hex, admissions, marked)) {
                return fail(QObject::tr("The attached key CSV is not a valid key file. Replace it in Imported files."));
            }
            compiled.insert(hex ? "keysHexCsvPath" : "keysDecCsvPath", legacy);
            return true;
        }
        ManagedCollection collection;
        const auto keys = row.value("keys").toList();
        if (!std::all_of(keys.cbegin(), keys.cend(), [&](const QVariant& key) {
                return appendManagedKey(collection, key.toMap(), protocol, error);
            })) {
            return false;
        }
        if (collection.haveHex && !store(".hex.csv", collection.hex, "keysHexCsvPath")) {
            return false;
        }
        return !collection.haveDec || store(".dec.csv", collection.dec, "keysDecCsvPath");
    }

    quint32
    mappingKeyId(const QVariantMap& mapping, bool* ok) const {
        const QString ref = mapping.value("keyRef").toString();
        quint32 id = 0;
        if (ref.isEmpty()) {
            *ok = stored_uint32(mapping.value("keyId"), &id);
            return id;
        }
        for (const auto& value : row.value("keys").toList()) {
            const auto key = value.toMap();
            if (key.value("uid").toString() == ref) {
                *ok = stored_uint32(key.value("keyId"), &id);
                return id;
            }
        }
        *ok = false;
        return 0;
    }

    bool
    managedMappings(const QVariantList& mappingRows) {
        if (mappingRows.size() > DSD_DMR_TG_KEY_MAP_MAX) {
            return fail(QObject::tr("A DMR profile supports up to 256 talkgroup overrides."));
        }
        QByteArray csv("tg_dec,keyid_hex\n");
        QSet<quint32> groups;
        for (const auto& value : mappingRows) {
            const auto mapping = value.toMap();
            quint32 tg = 0;
            bool kidOk = false;
            const bool tgOk = stored_uint32(mapping.value("talkgroup"), &tg);
            const auto kid = mappingKeyId(mapping, &kidOk);
            if (!tgOk || !kidOk || !tg || tg > 0xFFFFFFU || kid > 255U || groups.contains(tg)) {
                return fail(QObject::tr("Overrides need unique talkgroup IDs and a key ID from 00 to FF."));
            }
            groups.insert(tg);
            csv += QByteArray::number(tg) + ',' + QByteArray::number(kid, 16) + '\n';
        }
        return store(".map.csv", csv, "dmrTgKeyCsvPath");
    }

    bool
    mappings() {
        if (mode != "automatic") {
            return true;
        }
        const auto mappings = row.value("mappings").toList();
        const QString path = row.value("mappingCsvPath").toString();
        if (mappings.isEmpty() && path.isEmpty()) {
            return true;
        }
        if (protocol != "dmr") {
            return fail(QObject::tr("Talkgroup overrides require a DMR automatic key collection."));
        }
        if (!mappings.isEmpty() && !path.isEmpty()) {
            return fail(QObject::tr("Choose a mapping CSV or managed talkgroup overrides."));
        }
        if (!path.isEmpty()) {
            dsd_dmr_key_map map = {};
            if (dsd_dmr_key_map_load(path.toUtf8().constData(), &map)) {
                return fail(QObject::tr("The DMR mapping CSV is invalid or unavailable."));
            }
            compiled.insert("dmrTgKeyCsvPath", path);
        } else if (!managedMappings(mappings)) {
            return false;
        }
        compiled.insert("dmrTgKeyClear", false);
        return true;
    }
};
} // namespace

static bool
validProfileForce(int force) {
    return force >= -1 && force <= 255 && (force <= 1 || force >= 32);
}

bool
DecryptionProfilesModel::compile(QVariantMap& row, QString* error, KeyFiles* staged,
                                 KeyFileAdmissions* admissions) const {
    ProfileCompiler builder(row, keyRoot(), error, staged, admissions, m_lists != nullptr);
    const auto& protocol = builder.protocol;
    const auto& mode = builder.mode;
    int force = 0;
    const bool forceRead = stored_int(row.value("force", 0), &force);
    if (!QStringList{"p25", "dmr", "nxdn", "dpmr", "m17", "mixed", "dstar", "ysf"}.contains(protocol)) {
        *error = tr("Choose a supported profile protocol.");
        return false;
    }
    if (!forceRead || !validProfileForce(force)) {
        *error = tr("Invalid force selection.");
        return false;
    }
    auto& compiled = builder.compiled;
    compiled = {{"encKeyType", ""},        {"encKeyValue", ""},
                {"encForceKey", 0},        {"keyCsvPath", ""},
                {"keysHexCsvPath", ""},    {"keysDecCsvPath", ""},
                {"dmrTgKeyCsvPath", ""},   {"dmrTgKeyClear", protocol == "dmr"},
                {"decryptionForce", force}};
    bool valid = mode == "none";
    if (mode == "vendor") {
        valid = (protocol == "dmr" || protocol == "mixed") && compileVendor(row, compiled, error);
    }
    if (mode == "direct") {
        valid = builder.direct(directTypes(protocol));
    }
    if (mode == "automatic") {
        valid = builder.automatic();
    }
    if (!valid) {
        if (error->isEmpty()) {
            *error = tr("Choose a supported selection mode and enter its exact key format.");
        }
        return false;
    }
    if (!builder.mappings()) {
        return false;
    }
    compiled.insert("decryptionClearKeys",
                    mode == "none"
                        || (mode == "automatic" && compiled.value("keysHexCsvPath").toString().isEmpty()
                            && compiled.value("keysDecCsvPath").toString().isEmpty()));
    compiled.insert("decryptionProfileRef", row.value("runtimeRef"));
    compiled.insert("decryptionSelectionMode", mode);
    compiled.insert("decryptionProtocol", protocol);
    compiled.insert("decryptionLegacy", row.value("legacy").toBool());
    row.insert("compiled", compiled);
    row.insert("schemaVersion", 1);
    return true;
}

static QString
mergeProfileDraft(QVariantMap& row, const QVariantMap& draft, bool existing) {
    const auto previous = row;
    if (existing && draft.contains("directType") && draft.value("directType") != row.value("directType")
        && !draft.contains("directValue")) {
        return QObject::tr("Enter replacement material when changing the direct key type.");
    }
    for (const auto* field :
         {"label", "protocol", "mode", "force", "directType", "directValue", "legacyCsvPath", "legacyCsvHex",
          "mappingCsvPath", "mappings", "legacy", "keySource", "vendorType", "vendorValue", "vendorCsvPath"}) {
        if (draft.contains(field)) {
            row.insert(field, draft.value(field));
        }
    }
    if (existing && draft.contains("vendorType") && draft.value("vendorType") != previous.value("vendorType")
        && !draft.contains("vendorValue") && draft.value("vendorType") != "vertex") {
        return QObject::tr("Enter replacement material when changing the vendor mode.");
    }
    if (row.value("label").toString().trimmed().isEmpty()) {
        return QObject::tr("Name the decryption profile.");
    }
    return {};
}

/* Blank material keeps a key's stored material, found by key UID, only while its format is unchanged: material kept
   across a format change would be read with the new format's meaning (scalar "10" as Basic Privacy 10). */
static QString
mergeProfileKeys(QVariantMap& row, const QVariantMap& draft) {
    if (!draft.contains("keys")) {
        return {};
    }
    QMap<QString, QVariantMap> previous;
    for (const auto& value : row.value("keys").toList()) {
        const auto key = value.toMap();
        previous.insert(key.value("uid").toString(), key);
    }
    QVariantList keys;
    for (const auto& value : draft.value("keys").toList()) {
        auto key = value.toMap();
        if (key.value("uid").toString().isEmpty()) {
            key.insert("uid", uuid());
        }
        if (key.value("material").toString().isEmpty()) {
            const auto stored = previous.value(key.value("uid").toString());
            if (!stored.isEmpty() && keyKindOf(stored) != keyKindOf(key)) {
                return namedKeyError(key, QObject::tr("Enter replacement material when changing the key format."));
            }
            key.insert("material", stored.value("material").toString());
        }
        keys.append(key);
    }
    row.insert("keys", keys);
    return {};
}

/* Gives @p row a new reference; sessions that began with the old one still know it by that. With @p compiled also by the
   one that it was compiled with, which they are told and which another program can have left as it was. */
static void
renewReference(QVariantMap* row, bool compiled) {
    QStringList past = row->value("pastRuntimeRefs").toStringList();
    const QString told = row->value("compiled").toMap().value("decryptionProfileRef").toString();
    if (compiled && !told.isEmpty() && told != row->value("runtimeRef").toString() && !past.contains(told)) {
        past.append(told);
    }
    if (!row->value("runtimeRef").toString().isEmpty()) {
        past.append(row->value("runtimeRef").toString());
    }
    row->insert("pastRuntimeRefs", past);
    row->insert("runtimeRef", uuid());
}

/* Of each file that the mode of @p row does not use: the library takes a record only with every file in it as it was
   picked, and one that was picked and then left is nobody's. So its pick is taken out of @p files, and @p row has what
   @p before has, with its format. One that @p draft cleared stays cleared. */
static void
leaveUnusedFiles(const QVariantMap& before, const QVariantMap& draft, QVariantMap* row,
                 std::vector<dsd_library::PickedFile>* files) {
    const QString mode = row->value("mode").toString();
    const bool automatic = mode == QStringLiteral("automatic");

    const struct {
        const char* field;
        const char* format;
        bool used;
    } all[] = {{"legacyCsvPath", "legacyCsvHex",
                automatic && row->value("keySource", "csv").toString() == QStringLiteral("csv")},
               {"mappingCsvPath", nullptr, automatic && row->value("protocol").toString() == QStringLiteral("dmr")},
               {"vendorCsvPath", nullptr,
                mode == QStringLiteral("vendor") && row->value("vendorType").toString() == QStringLiteral("vertex")}};

    for (const auto& file : all) {
        if (file.used) {
            continue;
        }
        const QString field = QLatin1String(file.field);
        files->erase(std::remove_if(files->begin(), files->end(),
                                    [&field](const dsd_library::PickedFile& one) { return one.key == to_text(field); }),
                     files->end());
        if (draft.contains(field) && draft.value(field).toString().isEmpty()) {
            continue;
        }
        for (const char* const name : {file.field, file.format}) {
            const QString key = QLatin1String(name);
            if (before.contains(key)) {
                row->insert(key, before.value(key));
            } else {
                row->remove(key);
            }
        }
    }
}

QVariantMap
DecryptionProfilesModel::saveProfile(const QVariantMap& draft) {
    return saveDraft(draft, nullptr);
}

/* The profile @p uid of the window's own list; empty for none, and for one of the library. */
QVariantMap
DecryptionProfilesModel::ownRow(const QString& uid) const {
    const int at = m_lists == nullptr ? rowForUid(uid) : -1;
    return at >= 0 ? m_rows[at] : QVariantMap();
}

QVariantMap
DecryptionProfilesModel::saveDraft(const QVariantMap& value, KeyFileAdmissions* admissions) {
    QVariantMap draft = value;
    std::vector<dsd_library::PickedFile> files = take_picked(&draft);
    OpenedRecord form = take_opened(&draft);
    form = form ? form : draft.take("form").value<OpenedRecord>();
    if (m_lists != nullptr) {
        dsd_library::Saved ready;
        ready.status = readyToSave(); // before any file is made for it
        if (ready.status != dsd_library::Status::Ok) {
            return answerOf(ready, draft.value("uid").toString(), draft.value("label").toString());
        }
    }
    const SharedRow opened = opened_row(form);
    if (opened) {
        draft.insert("uid", to_qstring(opened->uid)); // also a new one that this form has saved
    }
    const QString uid = draft.value("uid").toString().isEmpty() ? uuid() : draft.value("uid").toString();
    if (!validId(uid)) {
        return failure(tr("Invalid profile reference."));
    }
    draft.insert("uid", uid);
    QVariantMap row = opened ? mapOf(*opened) : ownRow(uid);
    const bool existing = !row.isEmpty();
    if (!existing) {
        row = {{"uid", uid}, {"protocol", "mixed"}, {"mode", "automatic"}, {"force", 0}};
    }
    const QVariantMap before = row;
    const QString draftError = mergeProfileDraft(row, draft, existing);
    if (!draftError.isEmpty()) {
        return failure(draftError);
    }
    const QString keysError = mergeProfileKeys(row, draft);
    if (!keysError.isEmpty()) {
        return failure(keysError);
    }
    if (m_lists != nullptr) {
        leaveUnusedFiles(before, draft, &row, &files);
    }
    QString error;
    renewReference(&row, m_lists != nullptr);
    KeyFiles staged;
    if (!compile(row, &error, &staged, admissions)) {
        removeFiles(staged);
        return failure(error);
    }
    if (m_lists == nullptr) {
        return storeProfile(std::move(row), staged);
    }
    return shareProfile(form, row, staged, std::move(files));
}

/* Stores @p row in the window's own list. */
QVariantMap
DecryptionProfilesModel::storeProfile(QVariantMap row, const KeyFiles& staged) {
    const QString uid = row.value("uid").toString();
    const int at = rowForUid(uid);
    auto next = m_rows;
    if (at < 0) {
        next.append(std::move(row));
    } else {
        next[at] = std::move(row);
    }
    if (!persist(next)) {
        removeFiles(staged);
        return not_saved(tr("Could not save the profile. The previous configuration is unchanged."));
    }
    if (at < 0) {
        beginInsertRows({}, count(), count());
    }
    m_rows = std::move(next);
    if (at < 0) {
        endInsertRows();
    } else {
        Q_EMIT dataChanged(index(at), index(at));
    }
    Q_EMIT countChanged();
    return {{"ok", true}, {"uid", uid}, {"error", ""}};
}

/* Whether a profile can be saved, as far as that can be told before its files are made. What became of an open save is
   found out first, and what is shown is what is stored then. */
dsd_library::Status
DecryptionProfilesModel::readyToSave() {
    if (!m_lists->settle(dsd_library::Store::Profiles)) {
        return dsd_library::Status::Busy;
    }
    m_lists->readIfUnread(dsd_library::Store::Profiles); // a new profile is for the library that is there
    return m_lists->isUnread(dsd_library::Store::Profiles) ? dsd_library::Status::CannotRead : m_lists->canChange();
}

QVariant
DecryptionProfilesModel::newForm() const {
    return m_lists != nullptr ? QVariant::fromValue(open_record(nullptr)) : QVariant();
}

/* Shows the profile @p uid as the last save left it. */
void
DecryptionProfilesModel::takeSaved(const QString& uid) {
    if (const SharedRow now = m_lists->saved(dsd_library::Store::Profiles, uid)) {
        m_records.insert(uid, now);
        putRow(mapOf(*now));
    }
}

QVariantMap
DecryptionProfilesModel::answerOf(const dsd_library::Saved& saved, const QString& uid, const QString& label) const {
    QVariantMap answer = shared_answer(saved, label);
    answer.insert("uid", uid);
    answer.insert("error", saved.status == dsd_library::Status::Ok ? QString() : answer.value("text").toString());
    return answer;
}

void
DecryptionProfilesModel::putRow(const QVariantMap& row) {
    const int at = rowForUid(row.value("uid").toString());
    if (at < 0) {
        beginInsertRows({}, count(), count());
        m_rows.append(row);
        endInsertRows();
    } else {
        m_rows[at] = row;
        Q_EMIT dataChanged(index(at), index(at));
    }
    Q_EMIT countChanged();
}

/* Saves @p row as the change of what @p form opened, or as a new profile. The files in @p staged were made for it, and go
   here when it was refused: no record mentions them then. After an uncertain save they are for SharedLists. */
QVariantMap
DecryptionProfilesModel::shareProfile(const OpenedRecord& form, const QVariantMap& row, const KeyFiles& staged,
                                      std::vector<dsd_library::PickedFile> files) {
    using dsd_library::Status;
    using dsd_library::Store;
    const QString uid = row.value("uid").toString();
    const std::size_t picked = files.size();
    for (std::size_t i = 0; i < picked; ++i) { // what was compiled names it too
        files.push_back(files[i]);
        files.back().key = u"compiled";
    }
    files.insert(files.end(), staged.cbegin(), staged.cend());
    const QJsonObject next = QJsonObject::fromVariantMap(row);
    dsd_library::Saved saved;
    dsd_library::Row draft{m_lists->shown().mark(), to_text(uid), {}};
    const SharedRow opened = opened_row(form);
    const bool tried = shared_fields(Store::Profiles, next, &draft.fields);
    if (tried && opened) {
        saved = m_lists->edit(Store::Profiles, form, QJsonObject::fromVariantMap(mapOf(*opened)), next, files, nullptr);
    } else if (tried) {
        saved = m_lists->add(Store::Profiles, form, {std::move(draft)}, files, nullptr);
    }
    if (saved.status == Status::Ok) {
        takeSaved(uid);
    } else if (!tried || !m_lists->wasUncertain()) {
        removeFiles(staged);
    }
    if (saved.status == Status::Clash) {
        m_lists->readAgain(); // the form has what it was opened on; who opens another one sees what is there now
    }
    return answerOf(saved, uid, row.value("label").toString());
}

QVariantMap
DecryptionProfilesModel::configuration(const QString& uid, QString* error, dsd_library::LiveProfile* live) const {
    using dsd_library::ProfileRefusal;
    const int at = rowForUid(uid);
    const QVariantMap row = at < 0 ? QVariantMap() : m_rows[at];
    dsd_session::SystemInput system;
    const std::vector<dsd_library::Row> record = at < 0 ? std::vector<dsd_library::Row>() : recordOf(row);
    // A row that the library cannot read (nested too deep, or too little memory) is there all the same.
    const ProfileRefusal refusal = at >= 0 && record.empty()
                                       ? ProfileRefusal::SaveAgain
                                       : dsd_library::use_profile(record, to_text(uid), &system, live);
    QString reason;
    switch (refusal) {
        case ProfileRefusal::None: break;
        case ProfileRefusal::Missing: reason = tr("The decryption profile is missing. Select another profile."); break;
        case ProfileRefusal::SaveAgain: reason = tr(kDecryptionProfileResaveText); break;
        case ProfileRefusal::KeyFile:
            reason = tr("A profile file is missing or cannot be read. Edit the profile and reselect its key source.");
            break;
    }
    if (error) {
        *error = std::move(reason);
    }
    if (refusal != ProfileRefusal::None) {
        return {};
    }
    // What the profile leaves out stays as the system that uses it has it. A direct key is in the row, not in what was
    // compiled.
    const QVariantMap compiled = row.value("compiled").toMap();
    const bool direct = row.value("mode").toString() == QStringLiteral("direct");
    QVariantMap result = fieldsOf(system);
    result.removeIf([&compiled, direct](const QVariantMap::iterator& field) {
        return !compiled.contains(field.key()) && !(direct && field.key() == QStringLiteral("encKeyValue"));
    });
    return result;
}

QVariantMap
DecryptionProfilesModel::removeProfile(const QString& uid) {
    const int at = rowForUid(uid);
    if (at < 0) {
        return failure(tr("This profile was already removed."));
    }
    if (useCount(uid)) {
        return failure(tr("Reassign the systems and scan entries using this profile before removing it."));
    }
    if (m_lists != nullptr) {
        return removeShared(uid);
    }
    auto next = m_rows;
    next.removeAt(at);
    if (!persist(next)) {
        return not_saved(tr("Could not remove the profile."));
    }
    beginRemoveRows({}, at, at);
    m_rows = std::move(next);
    endRemoveRows();
    const QString keyFiles = json_store_path("decryption/" + uid);
    if (reachedThroughNoLink(json_store_root(), keyFiles)) {
        json_store_remove_tree(keyFiles);
    }
    Q_EMIT countChanged();
    return {{"ok", true}};
}

QVariantMap
DecryptionProfilesModel::removeShared(const QString& uid) {
    using dsd_library::Status;
    const SharedRow record = m_records.value(uid); // as the user saw it, whatever is read by settle()
    const QString label = m_rows.value(rowForUid(uid)).value("label").toString();
    dsd_library::Saved saved;
    saved.status = m_lists->settle(dsd_library::Store::Profiles) ? Status::Ok : Status::Busy;
    if (saved.status == Status::Ok && record) {
        saved = m_lists->remove(dsd_library::Store::Profiles, *record);
        saved.status = saved.status == Status::Deleted ? Status::Ok : saved.status; // as by an open removal
    }
    if (saved.status == Status::Clash) {
        m_lists->readAgain(); // the next question is about what is there now
    }
    const int at = rowForUid(uid);
    if (saved.status == Status::Ok && at >= 0) {
        beginRemoveRows({}, at, at);
        m_rows.removeAt(at);
        m_records.remove(uid);
        endRemoveRows();
        Q_EMIT countChanged();
    }
    QVariantMap answer = shared_answer(saved, label);
    answer.insert("error", saved.status == Status::Ok ? QString() : answer.value("text").toString());
    return answer;
}

QVariantList
DecryptionProfilesModel::keyKinds(const QString& protocol) const {
    QVariantList result;
    for (const auto& kind : kManagedKinds) {
        if (managedKindAllowed(QLatin1String(kind.id), protocol.isEmpty() ? QStringLiteral("mixed") : protocol)) {
            result << QVariantMap{
                {"id", kind.id},
                {"label", QStringLiteral("%1 · %2").arg(
                              kindName(kind), QCoreApplication::translate("DecryptionProfilesModel", kind.detail))}};
        }
    }
    return result;
}

/* The key ID the dialog holds, read as its lookup does: typed text is hex for a received key ID and decimal for a
   destination; a number (a draft row's keyId) is taken as is. An ID that does not parse leaves *parsed false, and
   managedSlotError() then names the range. */
static QString
entryKeyId(const QVariant& raw, bool destination, bool* parsed, quint32* id) {
    *parsed = false;
    *id = 0;
    if (!raw.isValid() || (raw.typeId() == QMetaType::QString && raw.toString().isEmpty())) {
        return QObject::tr("Enter a key ID.");
    }
    if (raw.typeId() != QMetaType::QString) {
        *parsed = stored_uint32(raw, id);
        return {};
    }
    const QString text = raw.toString();
    static const QRegularExpression hex(QStringLiteral("^[0-9A-Fa-f]+$"));
    static const QRegularExpression decimal(QStringLiteral("^[0-9]+$"));
    if (!(destination ? decimal : hex).match(text).hasMatch()) {
        return destination ? QObject::tr("Destination IDs are decimal digits.")
                           : QObject::tr("Key IDs are hex digits: use only 0-9 and A-F.");
    }
    bool ok = false;
    const qulonglong value = text.toULongLong(&ok, destination ? 10 : 16);
    *parsed = ok && value <= 0xFFFFFFFFULL;
    *id = *parsed ? static_cast<quint32>(value) : 0U;
    return {};
}

/* The protocol a typed key is judged under: the draft's, else the stored profile's, else mixed. */
static QString
entryProtocol(const QVariantMap& entry, const QVariantMap* storedRow) {
    QString protocol = entry.value("protocol").toString();
    if (!protocol.isEmpty()) {
        return protocol;
    }
    return storedRow ? storedRow->value("protocol", "mixed").toString() : QStringLiteral("mixed");
}

/* The typed key with a reference: its own, else the edited row's, else a fresh one (a new key). */
static QVariantMap
entryWithUid(const QVariantMap& entry, const QVariantMap& edited) {
    QVariantMap key = entry;
    if (key.value("uid").toString().isEmpty()) {
        key.insert("uid", edited.value("uid").toString().isEmpty() ? uuid() : edited.value("uid").toString());
    }
    return key;
}

/* What blank material keeps for the edited row: an unsaved row's own material, else the stored key's with @p uid
   (saveProfile() refills it by key UID). *keptKind is the format it was entered for. */
static QString
retainedMaterial(const QVariantMap& edited, const QVariantMap* storedRow, const QString& uid, QString* keptKind) {
    if (!edited.value("material").toString().isEmpty()) {
        *keptKind = keyKindOf(edited);
        return edited.value("material").toString();
    }
    if (storedRow) {
        for (const auto& value : storedRow->value("keys").toList()) {
            const auto storedKey = value.toMap();
            if (storedKey.value("uid").toString() == uid) {
                *keptKind = keyKindOf(storedKey);
                return storedKey.value("material").toString();
            }
        }
    }
    return {};
}

/* The other draft rows, as compile() reserves them: each format's cells follow from its width. */
static ManagedCollection
otherDraftKeys(const QVariantList& draftKeys, int index, const QString& protocol) {
    ManagedCollection others;
    for (int i = 0; i < draftKeys.size(); ++i) {
        if (i == index) {
            continue;
        }
        const auto other = draftKeys[i].toMap();
        quint32 otherId = 0;
        const bool ok = stored_uint32(other.value("keyId"), &otherId);
        ManagedSlot otherSlot;
        const ManagedKind* otherKind = managedKind(keyKindOf(other));
        if (otherKind && managedSlotError(other, ok, otherId, protocol, &otherSlot).isEmpty()) {
            occupyManagedKey(others, other.value("uid").toString(), otherSlot.base, managedWordCount(*otherKind),
                             keyDescription(other));
        } else {
            others.references.insert(other.value("uid").toString());
        }
    }
    return others;
}

QString
DecryptionProfilesModel::keyEntryError(const QString& profileUid, const QVariantList& draftKeys, int index,
                                       const QVariantMap& entry) const {
    const int stored = rowForUid(profileUid);
    const QString protocol = entryProtocol(entry, stored >= 0 ? &m_rows[stored] : nullptr);
    const QVariantMap edited = index >= 0 && index < draftKeys.size() ? draftKeys[index].toMap() : QVariantMap();
    const QVariantMap key = entryWithUid(entry, edited);
    bool parsed = false;
    quint32 id = 0;
    QString problem = entryKeyId(entry.value("keyId"), key.value("lookup").toString() == "destination", &parsed, &id);
    ManagedSlot slot;
    if (problem.isEmpty()) {
        problem = managedSlotError(key, parsed, id, protocol, &slot);
    }
    if (!problem.isEmpty()) {
        return problem;
    }

    QString material = entry.value("material").toString();
    bool retained = false;
    if (material.isEmpty() && !edited.isEmpty()) {
        QString keptKind;
        material =
            retainedMaterial(edited, stored >= 0 ? &m_rows[stored] : nullptr, key.value("uid").toString(), &keptKind);
        retained = !material.isEmpty();
        if (retained && keptKind != keyKindOf(key)) {
            return QObject::tr("Enter replacement material when changing the key format.");
        }
    }
    QStringList words;
    problem = managedMaterialError(*managedKind(keyKindOf(key)), protocol, material, &words);
    if (!problem.isEmpty()) {
        return retained ? QObject::tr("The kept material does not fit this key. Enter replacement material.") : problem;
    }
    problem = legacyDestinationError(slot, words);
    if (!problem.isEmpty()) {
        return problem;
    }

    ManagedCollection others = otherDraftKeys(draftKeys, index, protocol);
    (void)reserveManagedKey(others, key, slot.base, static_cast<int>(words.size()), &problem);
    return problem;
}

/* Whether the profile @p row is what the move of a system's legacy keys makes of @p draft, and nothing more. */
static bool
holdsLegacyKeysOf(const QVariantMap& row, const QVariantMap& draft) {
    static constexpr const char* texts[] = {"protocol",       "mode",        "directType",
                                            "directValue",    "keySource",   "legacyCsvPath",
                                            "mappingCsvPath", "vendorValue", "vendorCsvPath"};
    static constexpr const char* lists[] = {"keys", "mappings"};
    return row.value("legacy").toBool() && row.value("legacyCsvHex").toBool() == draft.value("legacyCsvHex").toBool()
           && row.value("force").toInt() == draft.value("force").toInt()
           && std::all_of(std::begin(texts), std::end(texts),
                          [&](const char* key) { return row.value(key).toString() == draft.value(key).toString(); })
           && std::all_of(std::begin(lists), std::end(lists),
                          [&](const char* key) { return row.value(key).toList().isEmpty(); });
}

/* The id of the profile for the legacy keys in @p draft of the system @p uid, and whether that is there already, made by a
   start that ended before the system was saved. It is the system's id; where a profile has that and holds anything else,
   for one can come from elsewhere, the first of "<id>-2", "<id>-3", ... that is free or the system's own. */
QString
DecryptionProfilesModel::migratedProfile(const QString& uid, const QVariantMap& draft, bool* made) const {
    QString id = uid;
    for (int number = 2;; ++number) {
        const int at = rowForUid(id);
        *made = at >= 0 && holdsLegacyKeysOf(m_rows[at], draft)
                && !configuration(id, nullptr, nullptr).isEmpty(); // one that no start could use is none
        if (at < 0 || *made) {
            return id;
        }
        id = QStringLiteral("%1-%2").arg(uid).arg(number);
    }
}

/* Has @p system, as the keys in @p draft were read from it, use the profile @p profile and let go of its own key. In
   the library only while the profile is there and holds those keys, looked at in the same save, and while nobody
   changed the system: another program can have done either. */
bool
DecryptionProfilesModel::moveLegacyKeys(const QVariantMap& system, const QVariantMap& draft,
                                        const QString& profile) const {
    QVariantMap edit{{"decryptionProfileUid", profile}, {"encKeyValue", ""}};
    dsd_library::Library::Check holds;
    if (m_lists != nullptr) {
        edit.insert("opened", system.value("opened"));
        holds = [id = to_text(profile), draft](const dsd_library::Library& now) {
            const dsd_library::Row* const record = now.find(dsd_library::Store::Profiles, id);
            return record != nullptr && holdsLegacyKeysOf(mapOf(*record), draft);
        };
    }
    return m_systems->updateIf(m_systems->rowForUid(system.value("uid").toString()), edit, holds);
}

/* Whether all profiles are shown that there are. */
bool
DecryptionProfilesModel::knowsProfiles() {
    if (m_lists == nullptr) {
        return true;
    }
    m_lists->readIfUnread(dsd_library::Store::Profiles);
    return m_read;
}

/* The profile of the legacy keys of @p system, whose direct key is @p value. */
static QVariantMap
legacyDraft(const QVariantMap& system, const QString& value) {
    const QString type = system.value("encKeyType").toString();
    const int oldForce = system.value("encForceKey").toInt();
    return {{"label", system.value("name")},
            {"protocol", protocolFor(system.value("decodeFlag").toString())},
            {"legacy", true},
            {"mode", type.isEmpty() ? "automatic" : "direct"},
            {"directType", type},
            {"directValue", value},
            {"keySource", "csv"},
            {"legacyCsvPath", system.value("keyCsvPath").toString()},
            {"legacyCsvHex", system.value("keyCsvHex")},
            {"force", oldForce == 2   ? 0x21
                      : oldForce == 1 ? 1
                                      : -1}};
}

/* Has the system @p uid use a decryption profile in the place of its own keys, if it has any; false when it keeps them. */
bool
DecryptionProfilesModel::migrateLegacySystem(const QString& uid, KeyFileAdmissions* admissions) {
    const auto system = m_systems->getByUid(uid);
    if (!system.value("decryptionProfileUid").toString().isEmpty()) {
        return true;
    }
    const QString type = system.value("encKeyType").toString();
    const QString csv = system.value("keyCsvPath").toString();
    if (type.isEmpty() && csv.isEmpty()) {
        return true;
    }
    QVariantMap draft = legacyDraft(system, m_systems->keyValueForUid(uid));
    if (m_lists != nullptr && !csv.isEmpty()) {
        const dsd_library::PickedFile file = dsd_library::pick_file(to_text(csv)); // before it is read for the profile
        const QVariantMap picked{{"path", csv}, {"mark", file_mark_text(file.mark, file.record)}};
        draft.insert("pickedFiles", QVariantMap{{"legacyCsvPath", picked}});
    }
    if (m_lists != nullptr && !type.isEmpty() && !csv.isEmpty()) {
        // A profile has one of the two, and the system would lose the other.
        LOG_WARN("Saved system %s keeps its legacy keys; they could not be moved to a decryption profile: it has a "
                 "key and a key file\n",
                 qUtf8Printable(uid));
        return false;
    }
    bool made = false;
    const QString profile = migratedProfile(uid, draft, &made);
    draft.insert("uid", profile);
    if (!made) {
        const auto result = saveDraft(draft, admissions);
        if (!result.value("ok").toBool()) {
            LOG_WARN("Saved system %s keeps its legacy keys; they could not be moved to a decryption profile: %s\n",
                     qUtf8Printable(uid), qUtf8Printable(result.value("error").toString()));
            return false;
        }
    }
    if (!moveLegacyKeys(system, draft, profile)) {
        const QString said = m_systems->lastSave().value("text").toString();
        const QByteArray why = said.isEmpty() ? QByteArray("it still uses its own keys") : said.toUtf8();
        LOG_WARN("The decryption profile of saved system %s is saved. Of the system: %s\n", qUtf8Printable(uid),
                 why.constData());
        return false;
    }
    return true;
}

/* A system whose material cannot make a profile (an attached key CSV the loader refuses, say) keeps its legacy fields
   and is logged by reference and reason, never material; the others migrate all the same. It is tried again on the
   next start, so a file replaced meanwhile migrates then. */
bool
DecryptionProfilesModel::migrateLegacySystems() {
    if (!m_systems) {
        return true;
    }
    if (!knowsProfiles()) {
        return false; // one that is not shown can be there all the same, made by an earlier start
    }
    bool migrated = true;
    KeyFileAdmissions admissions;
    QStringList ids; // their rows can be others once one was saved
    for (int i = 0; i < m_systems->count(); ++i) {
        ids.append(m_systems->data(m_systems->index(i), SavedSystemsModel::UidRole).toString());
    }
    for (const QString& id : std::as_const(ids)) {
        migrated = migrateLegacySystem(id, &admissions) && migrated;
    }
    return migrated;
}
} // namespace dsd_qt
