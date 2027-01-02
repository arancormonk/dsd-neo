// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_DECRYPTION_PROFILES_MODEL_H
#define DSD_NEO_UI_QT_DECRYPTION_PROFILES_MODEL_H
// Complete types are needed by inline Qt container and metatype instantiations.
#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QMap> // IWYU pragma: keep -- complete map type for QVariantMap APIs and Qt metatypes.
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant> // IWYU pragma: keep
#include <QVariantList>
#include <QVariantMap>
#include <dsd-neo/app_control/library.h>
#include <vector>
#include "decryption_profile_provider.h"
#include "shared_lists.h"

namespace dsd_qt {
class SavedSystemsModel;
class ScanListsModel;

class DecryptionProfilesModel : public QAbstractListModel, public DecryptionProfileProvider {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
  public:
    explicit DecryptionProfilesModel(QObject* parent = nullptr);

    int
    count() const {
        return m_rows.size();
    }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    void setReferences(SavedSystemsModel* systems, ScanListsModel* scans);
    using DecryptionProfileProvider::configuration;
    QVariantMap configuration(const QString& uid, QString* error, dsd_library::LiveProfile* live) const override;
    Q_INVOKABLE QVariantMap get(const QString& uid) const;
    Q_INVOKABLE QVariantMap forRuntimeReference(const QString& reference) const;
    QVariantMap startRecord(const QString& uid) const override;
    Q_INVOKABLE void retainForSession(const QString& uid) override;
    void releaseSessionReferences();
    Q_INVOKABLE QVariantList entries() const;
    /**
     * @brief Saves @p draft: a new profile, or the one with its "uid".
     *
     * In the library it is a change of the "opened" record that get() gave, or without one a new profile, for which the
     * form gives its newForm() as "form". "pickedFiles" has the files that the form picked (take_picked()).
     * @return "ok", "uid" and "error"; "uncertain" when nobody can tell whether it is saved: what the same form saves
     * next is then an edit of it if it was.
     */
    Q_INVOKABLE QVariantMap saveProfile(const QVariantMap& draft);
    /** @brief What a form of a new profile begins with, for saveProfile(): each time it opens another one. Undefined on
     *  the window's own list. */
    Q_INVOKABLE QVariant newForm() const;
    Q_INVOKABLE QVariantMap removeProfile(const QString& uid);
    Q_INVOKABLE QStringList profilesReferencingPath(const QString& path) const;
    Q_INVOKABLE int useCount(const QString& uid) const;
    Q_INVOKABLE QString newReference() const;
    Q_INVOKABLE QVariantList vendorTypes() const;
    Q_INVOKABLE QVariantList directTypes(const QString& protocol) const;
    /** Managed key formats @p protocol takes, in editor order: [{"id", "label"}], the label with its width. */
    Q_INVOKABLE QVariantList keyKinds(const QString& protocol) const;
    /**
     * Why the key dialog's @p entry cannot be used, or empty: the checks saving the profile runs for one key.
     *
     * @p entry carries the dialog's fields: "uid", "label", "kind", "lookup" ("id" or "destination"), "keyId" (a
     * number, or the typed text: hex for "id", decimal for "destination"), "material" (typed; blank keeps the current
     * material) and "protocol" (the draft's protocol; the stored profile's, else mixed, when absent). @p draftKeys
     * are the draft's key rows, @p index the edited one (-1 for a new key); the other rows are checked for shared
     * keyring cells and references. Blank material is judged on what the key keeps: an unsaved row's own "material",
     * else the stored material of key UID in profile @p profileUid. No material is ever returned.
     */
    Q_INVOKABLE QString keyEntryError(const QString& profileUid, const QVariantList& draftKeys, int index,
                                      const QVariantMap& entry) const;
    /** Copy legacy material into a profile before updating the system reference. */
    bool migrateLegacySystems();
    /** Whether @p uid can name a profile: it names its decryption/<uid>/ directory, so it is a plain name. */
    static bool validUid(const QString& uid);
#ifdef DSD_NEO_TEST_HOOKS
    /** Attached key CSVs read to judge them (dsd_csv_admit_key_file() calls) since the process started. */
    static int keyFileAdmissionsForTest();
#endif
  Q_SIGNALS:
    void countChanged();

  private:
    /** What one compile batch found of each attached key CSV, by format and path (true: the loader takes it). */
    using KeyFileAdmissions = QHash<QString, bool>;

    /** The key files that were made for a profile, by "compiled". */
    using KeyFiles = std::vector<dsd_library::PickedFile>;

    int rowForUid(const QString& uid) const;
    /** The folder that `decryption` is in, the library's while the window works on it. */
    QString keyRoot() const;
    void showShared();
    void showRows(const dsd_library::Library& library);
    void compileShared();
    dsd_library::Status readyToSave();
    bool knowsProfiles();
    void takeSaved(const QString& uid);
    QVariantMap answerOf(const dsd_library::Saved& saved, const QString& uid, const QString& label) const;
    void putRow(const QVariantMap& row);
    QVariantMap shareProfile(const OpenedRecord& form, const QVariantMap& row, const KeyFiles& staged,
                             std::vector<dsd_library::PickedFile> files);
    QVariantMap removeShared(const QString& uid);
    QVariantMap storeProfile(QVariantMap row, const KeyFiles& staged);
    static QVariantMap metadata(QVariantMap row);
    bool persist(const QList<QVariantMap>& rows) const;
    /** @p admissions, when given, is the batch's: an attached key CSV it has judged is not read again. */
    bool compile(QVariantMap& row, QString* error, KeyFiles* staged, KeyFileAdmissions* admissions = nullptr) const;
    bool compileLoaded(QVariantMap* row, KeyFiles* staged, KeyFileAdmissions* admissions) const;
    QVariantMap ownRow(const QString& uid) const;
    QVariantMap saveDraft(const QVariantMap& value, KeyFileAdmissions* admissions);
    bool migrateLegacySystem(const QString& uid, KeyFileAdmissions* admissions);
    bool moveLegacyKeys(const QVariantMap& system, const QVariantMap& draft, const QString& profile) const;
    QString migratedProfile(const QString& uid, const QVariantMap& draft, bool* made) const;
    void compileLoadedRows();
    SharedLists* m_lists;
    QHash<QString, SharedRow> m_records; // the library's records that m_rows were made of
    bool m_read = false;                 // all profiles of the library could be read
    bool m_compiling = false;
    QList<QVariantMap> m_rows;
    SavedSystemsModel* m_systems = nullptr;
    ScanListsModel* m_scans = nullptr;
    QSet<QString> m_sessionReferences;
};
} // namespace dsd_qt
#endif
