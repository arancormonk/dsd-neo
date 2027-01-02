// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <iterator>
#include <qanystringview.h>
#include <utility>
#include "saved_systems_model.h"
#include "site_groups.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QMap>
#include <QMetaType>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>
#include <QVariant>
#include <QtGlobal>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include "app_receiver.h"
#include "freq_mhz.h"
#include "json_store.h"
#include "local_day_watch.h"
#include "platform_path.h"
#include "radio_settings.h"
#include "realtime_clock.h"
#include "replay_store.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "stored_int.h"

namespace dsd_qt {

namespace {

constexpr const char kStoreFileName[] = "saved_systems.json";

/**
 * @brief The bias-tee tri-state from a stored value, migrating legacy bools.
 *
 * Legacy stores saved the wizard's on/off switch as a bool. true was an
 * explicit choice; false was the untouched default, whose observed behavior
 * was to follow the app-wide pref — it must read as follow (-1), never as a
 * frozen off. Out-of-range ints collapse to follow as well.
 */
int
bias_tee_from_stored(const QVariant& value) {
    if (value.typeId() == QMetaType::Bool) {
        return value.toBool() ? 1 : -1;
    }
    const int mode = stored_int_or(value, -1);
    return (mode >= -1 && mode <= 1) ? mode : -1;
}

constexpr int kPlaceMaxStates = 64;
constexpr int kPlaceMaxCounties = 512;
constexpr int kPlaceMaxName = 128;

/** A RadioReference id: a whole number (never text or a bool) in 1..INT32_MAX. */
bool
place_id(const QVariant& raw, int* id) {
    const int type = raw.typeId();
    if (type == QMetaType::Double) {
        const double value = raw.toDouble();
        if (!(value >= 1.0 && value <= static_cast<double>(std::numeric_limits<int>::max()))) {
            return false; // NaN included
        }
        *id = static_cast<int>(value);
        return !(value - *id > 0.0);
    }
    const bool whole = type == QMetaType::Int || type == QMetaType::UInt || type == QMetaType::LongLong
                       || type == QMetaType::ULongLong;
    int value = 0;
    if (!whole || !stored_int(raw, &value) || value < 1) {
        return false;
    }
    *id = value;
    return true;
}

/** An entry's optional name: absent leaves @p name empty; text up to the limit; anything else fails. */
bool
place_name(const QVariantMap& entry, QString* name) {
    name->clear();
    const auto it = entry.constFind(QStringLiteral("name"));
    if (it == entry.cend()) {
        return true;
    }
    if (it->typeId() != QMetaType::QString) {
        return false;
    }
    *name = it->toString();
    return name->size() <= kPlaceMaxName;
}

/** The list @p place holds at @p key, of at most @p max entries; an absent key is an empty list. */
bool
place_list(const QVariantMap& place, const QString& key, int max, QVariantList* list) {
    list->clear();
    const auto it = place.constFind(key);
    if (it == place.cend()) {
        return true;
    }
    if (it->typeId() != QMetaType::QVariantList) {
        return false;
    }
    *list = it->toList();
    return list->size() <= max;
}

/** Append @p entry, or merge it into the entry @p id already has, which takes only the keys it lacks. */
void
merge_place_entry(QVariantList* out, QHash<int, qsizetype>* at, int id, const QVariantMap& entry) {
    const auto found = at->constFind(id);
    if (found == at->cend()) {
        at->insert(id, out->size());
        out->append(entry);
        return;
    }
    QVariantMap kept = out->at(*found).toMap();
    for (auto it = entry.cbegin(); it != entry.cend(); ++it) {
        if (!kept.contains(it.key())) {
            kept.insert(it.key(), it.value());
        }
    }
    (*out)[*found] = kept;
}

/** One state or county entry, keyed by @p idKey, with an optional state link when @p linked. */
bool
place_entry(const QVariant& value, const QString& idKey, bool linked, int* id, QVariantMap* entry) {
    if (value.typeId() != QMetaType::QVariantMap) {
        return false;
    }
    const QVariantMap raw = value.toMap();
    QString name;
    if (!place_id(raw.value(idKey), id) || !place_name(raw, &name)) {
        return false;
    }
    *entry = QVariantMap{{idKey, *id}};
    if (!name.isEmpty()) {
        entry->insert(QStringLiteral("name"), name);
    }
    const QString link = QStringLiteral("stid");
    if (linked && raw.contains(link)) {
        int stid = 0;
        if (!place_id(raw.value(link), &stid)) {
            return false;
        }
        entry->insert(link, stid);
    }
    return true;
}

/** The entries @p place holds at @p key, validated and merged by id into @p out. */
bool
place_entries(const QVariantMap& place, const QString& key, const QString& idKey, int max, QVariantList* out) {
    QVariantList raw;
    if (!place_list(place, key, max, &raw)) {
        return false;
    }
    QHash<int, qsizetype> at;
    const bool linked = idKey != QLatin1String("stid");
    for (const QVariant& value : raw) {
        int id = 0;
        QVariantMap entry;
        if (!place_entry(value, idKey, linked, &id, &entry)) {
            return false;
        }
        merge_place_entry(out, &at, id, entry);
    }
    return true;
}

/** The candidate state ids, validated, each once. */
bool
place_candidates(const QVariantMap& place, QVariantList* out) {
    QVariantList raw;
    if (!place_list(place, QStringLiteral("candidateStates"), kPlaceMaxStates, &raw)) {
        return false;
    }
    QSet<int> seen;
    for (const QVariant& value : raw) {
        int stid = 0;
        if (!place_id(value, &stid)) {
            return false;
        }
        if (!seen.contains(stid)) {
            seen.insert(stid);
            out->append(stid);
        }
    }
    return true;
}

/** Every id a place holds, in order: what decides whether its names need filling again. */
QList<int>
place_ids(const QVariantMap& place) {
    QList<int> ids;
    for (const auto& [key, idKey] : {std::make_pair("states", "stid"), std::make_pair("counties", "ctid")}) {
        for (const QVariant& entry : place.value(QLatin1String(key)).toList()) {
            ids.append(entry.toMap().value(QLatin1String(idKey)).toInt());
        }
        ids.append(0);
    }
    for (const QVariant& stid : place.value(QStringLiteral("candidateStates")).toList()) {
        ids.append(stid.toInt());
    }
    return ids;
}

/** The entries of a place list keyed by their id. */
QHash<int, QVariantMap>
place_entries_by_id(const QVariantMap& place, const QString& list, const QString& idKey) {
    QHash<int, QVariantMap> out;
    for (const QVariant& entry : place.value(list).toList()) {
        const QVariantMap map = entry.toMap();
        out.insert(map.value(idKey).toInt(), map);
    }
    return out;
}

/** Give @p entry @p known's @p key when it has none of its own. */
void
keep_known(QVariantMap& entry, const QVariantMap& known, const QString& key) {
    if (!entry.contains(key) && known.contains(key)) {
        entry.insert(key, known.value(key));
    }
}

/**
 * @p place (an import's: ids only) with what @p known (the row's stored place) already held for the same ids: a county's
 * name and state link, a state's name, and the states those links bring. What @p place carries itself wins. So a
 * re-import or a refresh of the same site keeps the row's names even when no lookup can name them again.
 */
QVariantMap
keep_known_names(const QVariantMap& place, const QVariantMap& known) {
    const QString statesKey = QStringLiteral("states");
    const QString countiesKey = QStringLiteral("counties");
    const QString stidKey = QStringLiteral("stid");
    const QString nameKey = QStringLiteral("name");
    const QHash<int, QVariantMap> oldCounties = place_entries_by_id(known, countiesKey, QStringLiteral("ctid"));
    const QHash<int, QVariantMap> oldStates = place_entries_by_id(known, statesKey, stidKey);
    if (oldCounties.isEmpty() && oldStates.isEmpty()) {
        return place;
    }
    QVariantList counties;
    QList<int> linked;
    for (const QVariant& value : place.value(countiesKey).toList()) {
        QVariantMap county = value.toMap();
        const QVariantMap old = oldCounties.value(county.value(QStringLiteral("ctid")).toInt());
        keep_known(county, old, nameKey);
        keep_known(county, old, stidKey);
        if (county.contains(stidKey) && !linked.contains(county.value(stidKey).toInt())) {
            linked.append(county.value(stidKey).toInt());
        }
        counties.append(county);
    }
    QVariantList states;
    QList<int> listed;
    for (const QVariant& value : place.value(statesKey).toList()) {
        QVariantMap state = value.toMap();
        keep_known(state, oldStates.value(state.value(stidKey).toInt()), nameKey);
        listed.append(state.value(stidKey).toInt());
        states.append(state);
    }
    for (const int stid : linked) {
        if (!listed.contains(stid) && states.size() < kPlaceMaxStates) {
            states.append(oldStates.value(stid, QVariantMap{{stidKey, stid}}));
        }
    }
    QVariantMap out = place;
    out.insert(countiesKey, counties);
    out.insert(statesKey, states);
    return out;
}

/** Set @p entry's name to @p name when it is a usable name and differs; true when it changed. */
bool
set_place_name(QVariantMap& entry, const QString& name) {
    if (name.isEmpty() || name.size() > kPlaceMaxName || entry.value(QStringLiteral("name")).toString() == name) {
        return false;
    }
    entry.insert(QStringLiteral("name"), name);
    return true;
}

/** Name and link the counties @p countyNames covers in @p counties; @p linked says whether any links to @p stid. */
bool
name_place_counties(QVariantList& counties, int stid, const QHash<int, QString>& countyNames, bool* linked) {
    bool changed = false;
    const QString link = QStringLiteral("stid");
    for (QVariant& value : counties) {
        QVariantMap county = value.toMap();
        const auto name = countyNames.constFind(county.value(QStringLiteral("ctid")).toInt());
        if (name == countyNames.cend()) {
            *linked = *linked || county.value(link).toInt() == stid;
            continue;
        }
        *linked = true;
        bool countyChanged = set_place_name(county, *name);
        if (county.value(link).toInt() != stid) {
            county.insert(link, stid);
            countyChanged = true;
        }
        if (countyChanged) {
            value = county;
            changed = true;
        }
    }
    return changed;
}

/** @p stid's names applied to @p place (see SavedSystemsModel::applyPlaceNames()); true when anything changed. */
bool
apply_place_names(QVariantMap& place, int stid, const QString& stateName, const QHash<int, QString>& countyNames) {
    bool linked = false;
    QVariantList counties = place.value(QStringLiteral("counties")).toList();
    bool changed = name_place_counties(counties, stid, countyNames, &linked);
    QVariantList states = place.value(QStringLiteral("states")).toList();
    bool listed = false;
    for (QVariant& value : states) {
        QVariantMap state = value.toMap();
        if (state.value(QStringLiteral("stid")).toInt() == stid) {
            listed = true;
            if (set_place_name(state, stateName)) {
                value = state;
                changed = true;
            }
        }
    }
    if (linked && !listed && states.size() < kPlaceMaxStates) {
        QVariantMap state{{QStringLiteral("stid"), stid}};
        set_place_name(state, stateName);
        states.append(state);
        changed = true;
    }
    if (changed) {
        place.insert(QStringLiteral("states"), states);
        place.insert(QStringLiteral("counties"), counties);
    }
    return changed;
}

/** The keys an import carries of its own site; an edit that changes the tuning keeps only these, never stored ones. */
constexpr const char* kFreshProvenanceKeys[] = {"rrSid",   "rrSiteId",   "siteName", "siteLat",
                                                "siteLon", "hasSitePos", "place",    "rrSiteFreqsHz"};

/** The fields whose change ends a row's RadioReference provenance; the wizard's re-import guard reads this list. */
constexpr const char* kTuningProvenanceKeys[] = {"freqMhz",    "decodeFlag", "chanCsvPath",        "groupCsvPath",
                                                 "keyCsvPath", "keyCsvHex",  "p25BandplanCsvPath", "srcCsvPath"};

/** The RadioReference site a row is: a talkgroup list saved from a session attaches only while the row is still the
 *  site the session started (issue #903), a re-import of another site at the same tuning included. */
constexpr const char* kSiteIdentityKeys[] = {"rrSid", "rrSiteId"};

/** The fields that name the receiver a row runs (receiver_identity()): a talkgroup list saved from a session attaches
 *  only while they are what the session started with, as the tuning fields are (issue #903). */
constexpr const char* kReceiverKeys[] = {"sourceType", "host", "port", "filePath", "airspy", "rtlSerial"};

/** update()'s and addAll()'s key for what an edit is (SavedSystemsModel::update()); never stored. */
constexpr const char kImportIntentKey[] = "importIntent";

/** Whether two texts tune the same: one text, or another spelling of the same Hz. */
bool
same_frequency(const QString& a, const QString& b) {
    const quint32 hz = freq_mhz_hz(a);
    return a == b || (hz != 0U && hz == freq_mhz_hz(b));
}

/** What the rule of a site's end reads of @p system into @p fields; false when it is too large for that. */
bool
site_tuning(const QVariantMap& system, dsd_library::Fields* fields) {
    QJsonObject tuning;
    const auto take = [&system, &tuning](const QString& name) {
        if (system.contains(name)) {
            tuning.insert(name, QJsonValue::fromVariant(system.value(name)));
        }
    };
    for (const char* key : kTuningProvenanceKeys) {
        take(QLatin1String(key));
    }
    take(QStringLiteral("rrSiteFreqsHz"));
    return shared_fields(dsd_library::Store::Systems, tuning, fields);
}

/** SavedSystemsModel::tuningChangeEndsSite(): the library's rule, which every program has. */
bool
tuning_change_ends_site(const QVariantMap& previous, const QVariantMap& draft) {
    dsd_library::Fields before;
    dsd_library::Fields after;
    return !site_tuning(previous, &before) || !site_tuning(draft, &after)
           || dsd_library::tuning_change_ends_site(before, after);
}

/**
 * @brief The fields an edit that changes the tuning applies: the stored provenance cleared, then what @p system
 * carries of its own (an edit-mode re-import).
 */
QVariantMap
reimport_fields(const QVariantMap& system) {
    QVariantMap fields = rr_provenance_cleared(system);
    for (const char* key : kFreshProvenanceKeys) {
        const QString name = QLatin1String(key);
        if (system.contains(name)) {
            fields.insert(name, system.value(name));
        }
    }
    return fields;
}

/**
 * @brief A generated "base — oldSite" name follows its site: when @p system renames the site of the row's own
 * RadioReference site id (a re-import or an Update from RadioReference), with or without a tuning change.
 */
void
rename_generated_name(const QVariantMap& previous, const QVariantMap& system, QVariantMap* fields) {
    const QString siteKey = QStringLiteral("siteName");
    const QString siteIdKey = QStringLiteral("rrSiteId");
    const int storedSite = previous.value(siteIdKey).toInt();
    int site = 0;
    if (!system.contains(siteKey) || storedSite <= 0 || !stored_int(system.value(siteIdKey), &site)
        || site != storedSite) {
        return;
    }
    const QString oldSite = previous.value(siteKey).toString();
    const QString newSite = system.value(siteKey).toString();
    if (newSite == oldSite) {
        return;
    }
    const QString nameKey = QStringLiteral("name");
    const QString name = (system.contains(nameKey) ? system : previous).value(nameKey).toString();
    fields->insert(nameKey, site_generated_name(name, oldSite, newSite));
}

bool stored_whole_number(const QVariant& raw, qint64* value);

/** An import's RadioReference ID @p raw as an int in @p value: a whole number (an integer, a double with no fraction,
 *  or the text of an integer), never a bool or a fraction, which QVariant would read as 1 or round to another site. */
bool
import_id(const QVariant& raw, int* value) {
    if (raw.typeId() == QMetaType::QString) {
        return stored_int(raw, value);
    }
    qint64 whole = 0;
    if (!stored_whole_number(raw, &whole) || whole < std::numeric_limits<int>::min()
        || whole > std::numeric_limits<int>::max()) {
        return false;
    }
    *value = static_cast<int>(whole);
    return true;
}

/** Whether @p system names a usable RadioReference site: rrSid and rrSiteId whole numbers above 0 (import_id()), in
 *  @p sid and @p site. */
bool
import_site_usable(const QVariantMap& system, int* sid, int* site) {
    return import_id(system.value(QStringLiteral("rrSid")), sid)
           && import_id(system.value(QStringLiteral("rrSiteId")), site) && site_grouped(*sid, *site);
}

/** A re-import's fields with none of its provenance but the place it carries (update()'s "rejected"). */
QVariantMap
import_rejected_fields(const QVariantMap& system) {
    QVariantMap fields = rr_provenance_cleared(system);
    const QString placeKey = QStringLiteral("place");
    if (system.contains(placeKey)) {
        fields.insert(placeKey, system.value(placeKey));
    }
    return fields;
}

/** The fields update() applies to the row @p previous for the edit @p system (its importIntent read and taken out);
 *  false for an intent that is none of "", "none", "accepted" and "rejected". */
bool
edit_fields(const QVariantMap& previous, const QVariantMap& system, QVariantMap* fields) {
    const QString intent = system.value(QLatin1String(kImportIntentKey)).toString();
    QVariantMap draft = system;
    draft.remove(QLatin1String(kImportIntentKey));
    int sid = 0;
    int site = 0;
    if (intent.isEmpty() || intent == QLatin1String("none")) {
        *fields = tuning_change_ends_site(previous, draft) ? reimport_fields(draft) : draft;
    } else if (intent == QLatin1String("accepted") && import_site_usable(draft, &sid, &site)) {
        // The site's provenance as a unit; its avoid only while it is the row's own site.
        *fields = reimport_fields(draft);
        if (previous.value(QStringLiteral("rrSid")).toInt() == sid
            && previous.value(QStringLiteral("rrSiteId")).toInt() == site) {
            fields->insert(QStringLiteral("avoidSite"), previous.value(QStringLiteral("avoidSite")));
        }
    } else if (intent == QLatin1String("accepted") || intent == QLatin1String("rejected")) {
        *fields = import_rejected_fields(draft);
        return true;
    } else {
        return false;
    }
    rename_generated_name(previous, draft, fields);
    return true;
}

/** A new row's fields from @p system (addAll()): update()'s import intents over a row with no provenance yet. */
bool
new_row_fields(const QVariantMap& system, QVariantMap* fields) {
    const QString intent = system.value(QLatin1String(kImportIntentKey)).toString();
    *fields = system;
    fields->remove(QLatin1String(kImportIntentKey));
    int sid = 0;
    int site = 0;
    if (intent.isEmpty() || intent == QLatin1String("none")
        || (intent == QLatin1String("accepted") && import_site_usable(*fields, &sid, &site))) {
        return true;
    }
    if (intent == QLatin1String("accepted") || intent == QLatin1String("rejected")) {
        *fields = import_rejected_fields(*fields);
        return true;
    }
    return false;
}

} // namespace

QVariantMap
SavedSystemsModel::validPlace(const QVariant& raw) {
    if (raw.typeId() != QMetaType::QVariantMap) {
        return QVariantMap();
    }
    const QVariantMap place = raw.toMap();
    QVariantList states;
    QVariantList counties;
    QVariantList candidates;
    if (!place_entries(place, QStringLiteral("states"), QStringLiteral("stid"), kPlaceMaxStates, &states)
        || !place_entries(place, QStringLiteral("counties"), QStringLiteral("ctid"), kPlaceMaxCounties, &counties)
        || !place_candidates(place, &candidates)) {
        return QVariantMap();
    }
    if (states.isEmpty() && counties.isEmpty() && candidates.isEmpty()) {
        return QVariantMap();
    }
    return {{QStringLiteral("states"), states},
            {QStringLiteral("counties"), counties},
            {QStringLiteral("candidateStates"), candidates}};
}

void
SavedSystemsModel::setPlaceNameCache(PlaceNameFill fill) {
    m_placeNames = std::move(fill);
}

void
SavedSystemsModel::setSavedRowCheck(SavedRowCheck check) {
    m_savedRowCheck = std::move(check);
}

void
SavedSystemsModel::setReceiverOptionCheck(ReceiverOptionCheck check) {
    m_receiverOptionCheck = std::move(check);
}

bool
SavedSystemsModel::placeNeedsNames(const QVariantMap& place) {
    const QString nameKey = QStringLiteral("name");
    const QVariantList states = place.value(QStringLiteral("states")).toList();
    const QVariantList counties = place.value(QStringLiteral("counties")).toList();
    const bool unnamedState = std::any_of(
        states.cbegin(), states.cend(), [&nameKey](const QVariant& state) { return !state.toMap().contains(nameKey); });
    const bool unnamedCounty = std::any_of(counties.cbegin(), counties.cend(), [&nameKey](const QVariant& county) {
        const QVariantMap map = county.toMap();
        return !map.contains(nameKey) || !map.contains(QStringLiteral("stid"));
    });
    return unnamedState || unnamedCounty
           || (states.isEmpty() && !place.value(QStringLiteral("candidateStates")).toList().isEmpty());
}

void
SavedSystemsModel::fillPlaceNames(Row& row, const QVariantMap& previous) const {
    if (row.place.isEmpty()) {
        return;
    }
    row.place = validPlace(keep_known_names(row.place, previous));
    if (!m_placeNames || (place_ids(row.place) == place_ids(previous) && !placeNeedsNames(row.place))) {
        return;
    }
    m_placeNames(row.place);
    row.place = validPlace(row.place);
}

/* What filePathsAnswer() reads on other threads: a copy of the files the rows play, taken on the model's thread at every
   save of them. */
struct SharedFilePaths {
    std::mutex mutex;
    QStringList paths;
    bool known = false;
};

SavedSystemsModel::SavedSystemsModel(QObject* parent)
    : QAbstractListModel(parent), m_lists(SharedLists::instance()),
      m_sharedFilePaths(std::make_shared<SharedFilePaths>()), m_realtime_now_ms(&realtimeMSecsSinceEpoch) {
    // The site labels follow the rows: connected first, so they are dropped before any other receiver asks again.
    const auto dropSiteLabels = [this] { m_siteLabels.clear(); };
    connect(this, &QAbstractItemModel::dataChanged, this, dropSiteLabels);
    connect(this, &QAbstractItemModel::rowsInserted, this, dropSiteLabels);
    connect(this, &QAbstractItemModel::rowsRemoved, this, dropSiteLabels);
    connect(this, &QAbstractItemModel::rowsMoved, this, dropSiteLabels);
    connect(this, &QAbstractItemModel::modelReset, this, dropSiteLabels);
    connect(this, &QAbstractItemModel::layoutChanged, this, dropSiteLabels);
    connect(this, &SavedSystemsModel::sitesChanged, this, dropSiteLabels);
    // Every other change of the rows is saved, and saveRows() tells of it.
    connect(this, &QAbstractItemModel::modelReset, this, &SavedSystemsModel::sharePlayedPaths);
    if (const LocalDayWatch* watch = LocalDayWatch::shared()) {
        connect(watch, &LocalDayWatch::dayChanged, this, &SavedSystemsModel::localDayChanged);
    }
    if (m_lists != nullptr) {
        m_lists->whenRead(this, [this] { showShared(); });
        showShared();
        return;
    }
    load();
}

SavedSystemsModel::~SavedSystemsModel() = default;

int
SavedSystemsModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

/** @brief Identity roles; each group reads one field without copying the whole row into a map. */
QVariant
SavedSystemsModel::identityRoleValue(const Row& row, int role) {
    switch (role) {
        case AirspyRole: return row.airspy;
        case RtlSerialRole: return row.rtlSerial;
        case UidRole: return row.uid;
        case NameRole: return row.name;
        case SourceTypeRole: return row.sourceType;
        case HostRole: return row.host;
        case PortRole: return row.port;
        case FreqMhzRole: return row.freqMhz;
        case DecodeFlagRole: return row.decodeFlag;
        case FilePathRole: return row.filePath;
        default: return QVariant();
    }
}

/** @brief Optional direct-key and site metadata, separate from the identity and tuner groups. */
QVariant
SavedSystemsModel::detailRoleValue(const Row& row, int role) {
    switch (role) {
        case EncKeyTypeRole: return row.encKeyType;
        case EncForceKeyRole: return row.encForceKey;
        case RrSidRole: return row.rrSid;
        case RrSiteIdRole: return row.rrSiteId;
        case SiteNameRole: return row.siteName;
        case SiteLatRole: return row.siteLat;
        case SiteLonRole: return row.siteLon;
        case HasSitePosRole: return row.hasSitePos;
        case AvoidSiteRole: return row.avoidSite;
        case RememberTalkgroupsRole: return row.rememberTalkgroups;
        case PlaceRole: return row.place;
        case KeyConfiguredRole:
            return !row.encKeyType.isEmpty() || !row.keyCsvPath.isEmpty() || !row.decryptionProfileUid.isEmpty();
        default: return QVariant();
    }
}

/** @brief Tuning, imports and recency roles. */
QVariant
SavedSystemsModel::tuningRoleValue(const Row& row, int role) {
    switch (role) {
        case TrunkingRole: return row.trunking;
        case GainDbRole: return row.gainDb;
        case PpmRole: return row.ppm;
        case HangtimeRole: return row.hangtime;
        case BandwidthKhzRole: return row.bandwidthKhz;
        case BiasTeeRole: return row.biasTee;
        case ExtraArgsRole: return row.extraArgs;
        case LastHeardRole: return row.lastHeard;
        case ChanCsvPathRole: return row.chanCsvPath;
        case GroupCsvPathRole: return row.groupCsvPath;
        case KeyCsvPathRole: return row.keyCsvPath;
        case KeyCsvHexRole: return row.keyCsvHex;
        case P25BandplanCsvPathRole: return row.p25BandplanCsvPath;
        case SrcCsvPathRole: return row.srcCsvPath;
        default: return QVariant();
    }
}

QVariant
SavedSystemsModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) {
        return QVariant();
    }
    const Row& row = m_rows.at(index.row());
    QVariant identity = identityRoleValue(row, role);
    if (identity.isValid()) {
        return identity;
    }
    const QVariant detail = detailRoleValue(row, role);
    return detail.isValid() ? detail : tuningRoleValue(row, role);
}

QHash<int, QByteArray>
SavedSystemsModel::roleNames() const {
    QHash<int, QByteArray> roles;
    roles.insert(AirspyRole, QByteArrayLiteral("airspy"));
    roles.insert(NameRole, QByteArrayLiteral("name"));
    roles.insert(SourceTypeRole, QByteArrayLiteral("sourceType"));
    roles.insert(HostRole, QByteArrayLiteral("host"));
    roles.insert(PortRole, QByteArrayLiteral("port"));
    roles.insert(FreqMhzRole, QByteArrayLiteral("freqMhz"));
    roles.insert(DecodeFlagRole, QByteArrayLiteral("decodeFlag"));
    roles.insert(TrunkingRole, QByteArrayLiteral("trunking"));
    roles.insert(GainDbRole, QByteArrayLiteral("gainDb"));
    roles.insert(PpmRole, QByteArrayLiteral("ppm"));
    roles.insert(HangtimeRole, QByteArrayLiteral("hangtime"));
    roles.insert(BandwidthKhzRole, QByteArrayLiteral("bandwidthKhz"));
    roles.insert(BiasTeeRole, QByteArrayLiteral("biasTee"));
    roles.insert(ExtraArgsRole, QByteArrayLiteral("extraArgs"));
    roles.insert(FilePathRole, QByteArrayLiteral("filePath"));
    roles.insert(LastHeardRole, QByteArrayLiteral("lastHeard"));
    roles.insert(ChanCsvPathRole, QByteArrayLiteral("chanCsvPath"));
    roles.insert(GroupCsvPathRole, QByteArrayLiteral("groupCsvPath"));
    roles.insert(KeyCsvPathRole, QByteArrayLiteral("keyCsvPath"));
    roles.insert(KeyCsvHexRole, QByteArrayLiteral("keyCsvHex"));
    roles.insert(P25BandplanCsvPathRole, QByteArrayLiteral("p25BandplanCsvPath"));
    roles.insert(SrcCsvPathRole, QByteArrayLiteral("srcCsvPath"));
    roles.insert(UidRole, QByteArrayLiteral("uid"));
    roles.insert(EncKeyTypeRole, QByteArrayLiteral("encKeyType"));
    roles.insert(EncForceKeyRole, QByteArrayLiteral("encForceKey"));
    roles.insert(RrSidRole, QByteArrayLiteral("rrSid"));
    roles.insert(RrSiteIdRole, QByteArrayLiteral("rrSiteId"));
    roles.insert(SiteNameRole, QByteArrayLiteral("siteName"));
    roles.insert(SiteLatRole, QByteArrayLiteral("siteLat"));
    roles.insert(SiteLonRole, QByteArrayLiteral("siteLon"));
    roles.insert(HasSitePosRole, QByteArrayLiteral("hasSitePos"));
    roles.insert(AvoidSiteRole, QByteArrayLiteral("avoidSite"));
    roles.insert(PlaceRole, QByteArrayLiteral("place"));
    roles.insert(KeyConfiguredRole, QByteArrayLiteral("keyConfigured"));
    roles.insert(RememberTalkgroupsRole, QByteArrayLiteral("rememberTalkgroups"));
    roles.insert(RtlSerialRole, QByteArrayLiteral("rtlSerial"));
    return roles;
}

namespace {

/**
 * @brief Overwrite @p target only when @p key is present; absent keys keep the base value.
 *
 * @p key is a QString so callers can pass QStringLiteral: building one from a
 * `const char*` here would heap-allocate on every field of every stored row.
 */
void
map_take_string(const QVariantMap& map, const QString& key, QString* target) {
    if (map.contains(key)) {
        *target = map.value(key).toString();
    }
}

/** @brief As map_take_string(), for an int: a value that is not one (a restored 64-bit one included) keeps the base. */
void
map_take_int(const QVariantMap& map, const QString& key, int* target) {
    if (map.contains(key)) {
        (void)stored_int(map.value(key), target);
    }
}

/**
 * @brief As map_take_int(), for a port (issue #924, gate r3 H4): a whole number, or text of decimal digits. A restored
 * true, 1234.6 or any other value that is none keeps no port (0), which the start's endpoint rule refuses, rather than
 * the 1 or 1235 a conversion would make of it.
 */
void
map_take_port(const QVariantMap& map, const QString& key, int* target) {
    if (!map.contains(key)) {
        return;
    }
    const QVariant value = map.value(key);
    const int type = value.typeId();
    bool whole = type == QMetaType::Int || type == QMetaType::LongLong || type == QMetaType::UInt
                 || type == QMetaType::ULongLong;
    if (type == QMetaType::Double) {
        // Gate r4 K7: exactly whole (QJsonValue::toInteger() gives none for 1234.0000001), never rounded to one.
        whole = QJsonValue(value.toDouble()).toInteger(-1) >= 0;
    } else if (type == QMetaType::QString) {
        static const QRegularExpression digits(QRegularExpression::anchoredPattern(QStringLiteral("[0-9]+")));
        whole = digits.match(value.toString().trimmed()).hasMatch();
    }
    if (!whole || !stored_int(value, target)) {
        *target = 0;
    }
}

/**
 * @brief As map_take_int(), for a tuner gain held to what the editor offers: -1 (the app's), 0 (automatic) or
 * 1..49 dB. Below -1 reads as -1 and above 49 as 49 (past every librtlsdr tuner's top step, so the same step).
 */
void
map_take_gain(const QVariantMap& map, const QString& key, int* target) {
    if (map.contains(key) && stored_int(map.value(key), target)) {
        *target = qBound(-1, *target, 49);
    }
}

void
map_take_bool(const QVariantMap& map, const QString& key, bool* target) {
    if (map.contains(key)) {
        *target = map.value(key).toBool();
    }
}

} // namespace

void
SavedSystemsModel::fillRowKey(const QVariantMap& map, Row& row) {
    if (map.contains(QStringLiteral("encKeyValue"))) {
        row.encKeyValue = map.value(QStringLiteral("encKeyValue")).toString();
    }
    if (map.contains(QStringLiteral("encKeyType"))) {
        const QVariant stored = map.value(QStringLiteral("encKeyType"));
        row.encKeyType = stored.toString();
        // WP0 persisted a wire-enum integer, with 0 also its untouched default.
        // Preserve that default as absent while migrating actual typed keys.
        if (stored.typeId() != QMetaType::QString) {
            int type = 0;
            const bool ok = stored_int(stored, &type);
            const QStringList types{QStringLiteral("basic"), QStringLiteral("hex"), QStringLiteral("rc4"),
                                    QStringLiteral("scrambler")};
            if (ok && type >= 0 && type < types.size()) {
                row.encKeyType = type == 0 && row.encKeyValue.isEmpty() ? QString() : types[type];
            }
        }
    }
    map_take_int(map, QStringLiteral("encForceKey"), &row.encForceKey);
}

void
SavedSystemsModel::fillRowDetails(const QVariantMap& map, Row& row) {
    fillRowKey(map, row);
    map_take_int(map, QStringLiteral("rrSid"), &row.rrSid);
    map_take_int(map, QStringLiteral("rrSiteId"), &row.rrSiteId);
    if (map.contains(QStringLiteral("siteName"))) {
        row.siteName = map.value(QStringLiteral("siteName")).toString();
    }
    if (map.contains(QStringLiteral("siteLat"))) {
        row.siteLat = map.value(QStringLiteral("siteLat")).toDouble();
    }
    if (map.contains(QStringLiteral("siteLon"))) {
        row.siteLon = map.value(QStringLiteral("siteLon")).toDouble();
    }
    if (map.contains(QStringLiteral("hasSitePos"))) {
        row.hasSitePos = map.value(QStringLiteral("hasSitePos")).toBool();
    }
    bool latOk = true;
    bool lonOk = true;
    if (map.contains(QStringLiteral("siteLat"))) {
        map.value(QStringLiteral("siteLat")).toDouble(&latOk);
    }
    if (map.contains(QStringLiteral("siteLon"))) {
        map.value(QStringLiteral("siteLon")).toDouble(&lonOk);
    }
    row.hasSitePos = row.hasSitePos && latOk && lonOk && site_position_valid(row.siteLat, row.siteLon);
    if (map.contains(QStringLiteral("avoidSite"))) {
        row.avoidSite = map.value(QStringLiteral("avoidSite")).toBool();
    }
    if (map.contains(QStringLiteral("rememberTalkgroups"))) {
        row.rememberTalkgroups = map.value(QStringLiteral("rememberTalkgroups")).toBool();
    }
    if (map.contains(QStringLiteral("place"))) {
        row.place = validPlace(map.value(QStringLiteral("place")));
    }
    if (map.contains(QStringLiteral("rrSiteFreqsHz"))) {
        row.rrSiteFreqsHz.clear();
        for (const QVariant& hz : validSiteFreqsHz(map.value(QStringLiteral("rrSiteFreqsHz")))) {
            row.rrSiteFreqsHz.append(hz.toLongLong());
        }
    }
}

SavedSystemsModel::Row
SavedSystemsModel::rowFromMap(const QVariantMap& map, const Row& base) {
    Row row = base;
    // An edit cannot change identity. Loading can adopt a valid persisted UUID;
    // add() replaces it afterwards so duplicating a row never duplicates identity.
    if (row.uid.isEmpty()) {
        const QString stored = canonicalUid(map.value(QStringLiteral("uid")).toString());
        row.uid = stored.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : stored;
    }
    fillRowDetails(map, row);
    if (base.uid.isEmpty() && (!map.contains(QStringLiteral("siteLat")) || !map.contains(QStringLiteral("siteLon")))) {
        row.hasSitePos = false;
    }

    map_take_string(map, QStringLiteral("name"), &row.name);
    map_take_string(map, QStringLiteral("sourceType"), &row.sourceType);
    map_take_string(map, QStringLiteral("host"), &row.host);
    map_take_port(map, QStringLiteral("port"), &row.port);
    map_take_string(map, QStringLiteral("freqMhz"), &row.freqMhz);
    map_take_string(map, QStringLiteral("decodeFlag"), &row.decodeFlag);
    if (map.contains(QStringLiteral("radioSettings"))) {
        row.radioSettings = map.value(QStringLiteral("radioSettings")).toMap();
    } else if (row.decodeFlag != base.decodeFlag) {
        // A new wizard preset supersedes the previous live preset/modulation.
        row.radioSettings.remove(QStringLiteral("decodeFlag"));
        row.radioSettings.remove(QStringLiteral("modulation"));
    }
    map_take_bool(map, QStringLiteral("trunking"), &row.trunking);
    if (map.contains(QStringLiteral("airspy"))) {
        row.airspy = map.value(QStringLiteral("airspy")).toMap();
    }
    map_take_gain(map, QStringLiteral("gainDb"), &row.gainDb);
    map_take_string(map, QStringLiteral("ppm"), &row.ppm);
    map_take_string(map, QStringLiteral("hangtime"), &row.hangtime);
    map_take_int(map, QStringLiteral("bandwidthKhz"), &row.bandwidthKhz);
    if (map.contains(QStringLiteral("biasTee"))) {
        row.biasTee = bias_tee_from_stored(map.value(QStringLiteral("biasTee")));
    }
    map_take_string(map, QStringLiteral("rtlSerial"), &row.rtlSerial);
    map_take_string(map, QStringLiteral("extraArgs"), &row.extraArgs);
    map_take_string(map, QStringLiteral("filePath"), &row.filePath);
    map_take_string(map, QStringLiteral("decryptionProfileUid"), &row.decryptionProfileUid);
    if (map.contains(QStringLiteral("lastHeard"))) {
        row.lastHeard = map.value(QStringLiteral("lastHeard")).toLongLong();
    }
    map_take_string(map, QStringLiteral("chanCsvPath"), &row.chanCsvPath);
    map_take_string(map, QStringLiteral("groupCsvPath"), &row.groupCsvPath);
    map_take_string(map, QStringLiteral("keyCsvPath"), &row.keyCsvPath);
    map_take_bool(map, QStringLiteral("keyCsvHex"), &row.keyCsvHex);
    map_take_string(map, QStringLiteral("p25BandplanCsvPath"), &row.p25BandplanCsvPath);
    map_take_string(map, QStringLiteral("srcCsvPath"), &row.srcCsvPath);
    /* Only an edit that carries the list replaces it: a retune that ends the RadioReference provenance keeps it (the
       user may retune within the same network), as does a decode flag change. */
    if (map.contains(QStringLiteral("dmrChannels"))) {
        row.dmrChannels = validDmrChannels(map.value(QStringLiteral("dmrChannels")));
    }
    return row;
}

namespace {

/* Whether @p raw is a whole number, stored in @p value when it is: an integer, or a double with no fraction (a JSON
   number can come back as either). Not a bool, which QVariant would read as 0 or 1, not text, and not a fraction,
   which QVariant would round: a malformed entry is skipped rather than read as another channel or a hidden one, or
   another site frequency. */
bool
stored_whole_number(const QVariant& raw, qint64* value) {
    switch (raw.typeId()) {
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::Long:
        case QMetaType::LongLong:
        case QMetaType::Short:
        case QMetaType::UShort: *value = raw.toLongLong(); return true;
        case QMetaType::ULong:
        case QMetaType::ULongLong: {
            const qulonglong wide = raw.toULongLong();
            if (wide > static_cast<qulonglong>(std::numeric_limits<qint64>::max())) {
                return false;
            }
            *value = static_cast<qint64>(wide);
            return true;
        }
        case QMetaType::Double:
        case QMetaType::Float: {
            const double number = raw.toDouble();
            double whole = 0.0;
            const double fraction = std::modf(number, &whole);
            // Past 2^53 a double holds no fraction to check; no channel or frequency comes near it.
            if (!std::isfinite(number) || std::fabs(number) > 9007199254740992.0 || std::fabs(fraction) > 0.0) {
                return false;
            }
            *value = static_cast<qint64>(whole);
            return true;
        }
        default: return false;
    }
}

/* One stored Tier III channel entry: true with @p lpcn and @p hz for a valid one. */
bool
dmr_channel_entry(const QVariant& raw, int* lpcn, qint64* hz) {
    if (raw.typeId() != QMetaType::QVariantMap) {
        return false;
    }
    const QVariantMap entry = raw.toMap();
    qint64 channel = 0;
    if (!stored_whole_number(entry.value(QStringLiteral("lpcn")), &channel)
        || !stored_whole_number(entry.value(QStringLiteral("hz")), hz) || channel < 1
        || channel > DSD_UI_DMR_T3_ROWS - 2) {
        return false;
    }
    *lpcn = static_cast<int>(channel);
    return *hz == 0 || (*hz >= DSD_UI_DMR_T3_MIN_HZ && *hz <= DSD_UI_DMR_T3_MAX_HZ);
}

QVariantList
dmr_channel_list(const QMap<int, qint64>& entries) {
    QVariantList out;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        out.append(QVariantMap{{QStringLiteral("lpcn"), it.key()}, {QStringLiteral("hz"), it.value()}});
    }
    return out;
}

QMap<int, qint64>
dmr_channel_map(const QVariantList& list) {
    QMap<int, qint64> entries;
    for (const QVariant& value : list) {
        int lpcn = 0;
        qint64 hz = 0;
        if (dmr_channel_entry(value, &lpcn, &hz) && !entries.contains(lpcn)) {
            entries.insert(lpcn, hz);
        }
    }
    return entries;
}

/* Whether a channel edit names a channel, an operation and, for a SET, a frequency it can keep. */
bool
dmr_channel_edit_valid(int lpcn, int op, qint64 hz) {
    const bool lpcnOk = lpcn >= 1 && lpcn <= DSD_UI_DMR_T3_ROWS - 2;
    const bool hzOk = op != DSD_UI_DMR_T3_OP_SET || (hz >= DSD_UI_DMR_T3_MIN_HZ && hz <= DSD_UI_DMR_T3_MAX_HZ);
    const bool opOk = op == DSD_UI_DMR_T3_OP_SET || op == DSD_UI_DMR_T3_OP_HIDE || op == DSD_UI_DMR_T3_OP_RESTORE;
    return lpcnOk && hzOk && opOk;
}

/* Whether @p folder, the generated dmr_channels folder, is a real folder, never following a link
   at it; made first when @p make and it is confirmed absent. */
bool
dmr_channels_folder_ready(const QString& folder, bool make) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    int present = dsd_path_type_nofollow(platform_path(folder).constData(), &type);
    if (present == 0 && make && QDir().mkpath(folder)) {
        present = dsd_path_type_nofollow(platform_path(folder).constData(), &type);
    }
    return present == 1 && type == DSD_PATH_TYPE_DIR;
}

/* Whether the name @p target can be replaced or removed as a file: absent, a regular file, or a link (the link itself,
   never what it names). A folder, FIFO or device there is left alone. */
bool
dmr_channels_leaf_replaceable(const QByteArray& target) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int present = dsd_path_type_nofollow(target.constData(), &type);
    return present == 0 || (present == 1 && (type == DSD_PATH_TYPE_FILE || type == DSD_PATH_TYPE_LINK));
}

QVariantMap
dmr_channel_edit_result(const char* error) {
    return {{QStringLiteral("ok"), *error == '\0'}, {QStringLiteral("error"), QString::fromLatin1(error)}};
}

} // namespace

QVariantList
SavedSystemsModel::validDmrChannels(const QVariant& raw) {
    if (raw.typeId() != QMetaType::QVariantList) {
        return {};
    }
    QMap<int, qint64> entries;
    for (const QVariant& value : raw.toList()) {
        int lpcn = 0;
        qint64 hz = 0;
        if (entries.size() < DSD_UI_DMR_T3_OVERLAY_MAX_ROWS && dmr_channel_entry(value, &lpcn, &hz)
            && !entries.contains(lpcn)) {
            entries.insert(lpcn, hz);
        }
    }
    return dmr_channel_list(entries);
}

QVariantList
SavedSystemsModel::validSiteFreqsHz(const QVariant& raw) {
    if (raw.typeId() != QMetaType::QVariantList) {
        return {};
    }
    QList<qint64> freqs;
    for (const QVariant& value : raw.toList()) {
        qint64 hz = 0;
        if (!stored_whole_number(value, &hz) || hz < kSiteFreqMinHz || hz > kSiteFreqMaxHz) {
            return {};
        }
        freqs.append(hz);
    }
    std::sort(freqs.begin(), freqs.end());
    freqs.erase(std::unique(freqs.begin(), freqs.end()), freqs.end());
    QVariantList out;
    out.reserve(freqs.size());
    for (const qint64 hz : freqs) {
        out.append(hz);
    }
    return out;
}

QString
SavedSystemsModel::dmrChannelsFilePath(const QString& uid) {
    return json_store_path(QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv"));
}

bool
SavedSystemsModel::writeDmrChannelsFile(const QString& uid, const QByteArray& csv, QString* reason) {
    const QString path = dmrChannelsFilePath(uid);
    if (!dmr_channels_folder_ready(QFileInfo(path).absolutePath(), true)) {
        *reason = QStringLiteral("the dmr_channels folder is not a folder of the app's");
        return false;
    }
    const QByteArray target = platform_path(path);
    char temp[4096];
    FILE* f = dsd_fopen_private_temp_for_replace(target.constData(), temp, sizeof temp, "wb");
    if (f == nullptr) {
        *reason = qt_error_string(errno);
        return false;
    }
    const size_t size = static_cast<size_t>(csv.size());
    bool ok = std::fwrite(csv.constData(), 1, size, f) == size;
    ok = std::fflush(f) == 0 && dsd_fsync(dsd_fileno(f)) == 0 && ok;
    ok = std::fclose(f) == 0 && ok;
    if (ok && !dmr_channels_leaf_replaceable(target)) {
        *reason = QStringLiteral("something other than a file is in its place");
        ok = false;
    } else if (ok && dsd_replace_file_with_temp(temp, target.constData()) != 0) {
        *reason = qt_error_string(errno);
        ok = false;
    } else if (!ok) {
        *reason = QStringLiteral("the file could not be written");
    }
    if (!ok) {
        (void)dsd_remove_file(temp);
    }
    return ok;
}

void
SavedSystemsModel::removeDmrChannelsFile(const QString& uid) {
    const QString path = dmrChannelsFilePath(uid);
    const QByteArray target = platform_path(path);
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dmr_channels_folder_ready(QFileInfo(path).absolutePath(), false)
        && dsd_path_type_nofollow(target.constData(), &type) == 1
        && (type == DSD_PATH_TYPE_FILE || type == DSD_PATH_TYPE_LINK)) {
        (void)dsd_remove_file(target.constData());
    }
}

QVariantList
SavedSystemsModel::dmrChannels(const QString& uid) const {
    const int row = rowForUid(uid);
    return row >= 0 ? m_rows.at(row).dmrChannels : QVariantList();
}

bool
SavedSystemsModel::openedByUid(const QString& uid, const OpenedRecord& opened, int* row, Row* was) {
    *row = rowForUid(uid);
    if (*row < 0 && isUnreadable()) {
        sayUnread();
        *row = rowForUid(uid);
        if (*row >= 0) {
            m_lastSave.clear(); // they can be read by now
        }
    }
    QVariantMap edit;
    if (opened) {
        edit.insert(QStringLiteral("opened"), QVariant::fromValue(opened));
    }
    return openedRow(row, &edit, was);
}

QVariantMap
SavedSystemsModel::applyDmrChannelEdit(const QString& uid, int lpcn, int op, qint64 hz, const OpenedRecord& opened) {
    m_lastSave.clear();
    int row = -1;
    Row was;
    if (!openedByUid(uid, opened, &row, &was)) {
        // That the system is gone is certain only when the lists were read, and not while they are busy.
        const bool refused = !m_lastSave.isEmpty() && m_lastSave.value(QStringLiteral("reason")).toString().isEmpty();
        return dmr_channel_edit_result(refused || (m_lists != nullptr && !m_storeLoaded) ? "not-saved" : "no-system");
    }
    if (!dmr_channel_edit_valid(lpcn, op, hz)) {
        return dmr_channel_edit_result("invalid");
    }
    QMap<int, qint64> entries = dmr_channel_map(was.dmrChannels);
    if (op == DSD_UI_DMR_T3_OP_RESTORE) {
        if (entries.remove(lpcn) == 0) {
            /* Nothing saved with the system set the channel, so there is nothing to keep. Which file sets it at
               the next start is not known here: the decoder reads only the last --dmr-chan-overrides. */
            return dmr_channel_edit_result("session-only");
        }
    } else {
        if (!entries.contains(lpcn) && entries.size() >= DSD_UI_DMR_T3_OVERLAY_MAX_ROWS) {
            return dmr_channel_edit_result("full");
        }
        entries.insert(lpcn, op == DSD_UI_DMR_T3_OP_SET ? hz : 0);
    }
    const QVariantList channels = dmr_channel_list(entries);
    if (channels == was.dmrChannels) {
        return dmr_channel_edit_result("");
    }
    Row edited = was;
    edited.dmrChannels = channels;
    if (!storeRow(row, was, edited, {}, nullptr)) {
        readAfterClash();
        return dmr_channel_edit_result("not-saved");
    }
    tellChanged(row, row, {}, false);
    return dmr_channel_edit_result("");
}

OpenedRecord
SavedSystemsModel::sharedRecord(const QString& uid) const {
    const int row = rowForUid(uid);
    return row >= 0 && m_rows.at(row).stored ? open_record(m_rows.at(row).stored) : nullptr;
}

QString
SavedSystemsModel::canonicalUid(const QString& candidate) {
    const QUuid parsed(candidate);
    return parsed.isNull() ? QString() : parsed.toString(QUuid::WithoutBraces);
}

QVariantMap
SavedSystemsModel::mapFromRow(const Row& row) const {
    QVariantMap map;
    map.insert(QStringLiteral("uid"), row.uid);
    map.insert(QStringLiteral("decryptionProfileUid"), row.decryptionProfileUid);
    map.insert(QStringLiteral("encKeyType"), row.encKeyType);
    map.insert(QStringLiteral("encKeyConfigured"), !row.encKeyType.isEmpty());
    map.insert(QStringLiteral("encForceKey"), row.encForceKey);
    map.insert(QStringLiteral("rrSid"), row.rrSid);
    map.insert(QStringLiteral("rrSiteId"), row.rrSiteId);
    map.insert(QStringLiteral("siteName"), row.siteName);
    map.insert(QStringLiteral("siteLat"), row.siteLat);
    map.insert(QStringLiteral("siteLon"), row.siteLon);
    map.insert(QStringLiteral("hasSitePos"), row.hasSitePos);
    map.insert(QStringLiteral("avoidSite"), row.avoidSite);
    map.insert(QStringLiteral("rememberTalkgroups"), row.rememberTalkgroups);
    map.insert(QStringLiteral("place"), row.place);
    QVariantList freqs;
    freqs.reserve(row.rrSiteFreqsHz.size());
    for (const qint64 hz : row.rrSiteFreqsHz) {
        freqs.append(hz);
    }
    map.insert(QStringLiteral("rrSiteFreqsHz"), freqs);

    map.insert(QStringLiteral("name"), row.name);
    map.insert(QStringLiteral("sourceType"), row.sourceType);
    map.insert(QStringLiteral("host"), row.host);
    map.insert(QStringLiteral("port"), row.port);
    map.insert(QStringLiteral("freqMhz"), row.freqMhz);
    map.insert(QStringLiteral("decodeFlag"), row.decodeFlag);
    map.insert(QStringLiteral("radioSettings"), row.radioSettings);
    map.insert(QStringLiteral("trunking"), row.trunking);
    map.insert(QStringLiteral("airspy"), row.airspy);
    map.insert(QStringLiteral("gainDb"), row.gainDb);
    map.insert(QStringLiteral("ppm"), row.ppm);
    map.insert(QStringLiteral("hangtime"), row.hangtime);
    map.insert(QStringLiteral("bandwidthKhz"), row.bandwidthKhz);
    map.insert(QStringLiteral("biasTee"), row.biasTee);
    map.insert(QStringLiteral("rtlSerial"), row.rtlSerial);
    map.insert(QStringLiteral("extraArgs"), row.extraArgs);
    map.insert(QStringLiteral("filePath"), row.filePath);
    map.insert(QStringLiteral("lastHeard"), row.lastHeard);
    map.insert(QStringLiteral("chanCsvPath"), row.chanCsvPath);
    map.insert(QStringLiteral("groupCsvPath"), row.groupCsvPath);
    map.insert(QStringLiteral("keyCsvPath"), row.keyCsvPath);
    map.insert(QStringLiteral("keyCsvHex"), row.keyCsvHex);
    map.insert(QStringLiteral("p25BandplanCsvPath"), row.p25BandplanCsvPath);
    map.insert(QStringLiteral("srcCsvPath"), row.srcCsvPath);
    map.insert(QStringLiteral("dmrChannels"), row.dmrChannels);
    return map;
}

bool
SavedSystemsModel::add(const QVariantMap& system) {
    return addAll({system}, QString()) >= 0;
}

bool
SavedSystemsModel::addWithKeyFrom(const QString& sourceUid, const QVariantMap& system) {
    return rowForUid(sourceUid) >= 0 && addAll({system}, sourceUid) >= 0;
}

int
SavedSystemsModel::addAll(const QVariantList& systems, const QString& keySourceUid) {
    m_lastSave.clear();
    if (!isSettled()) {
        return -1;
    }
    const int keySource = keySourceUid.isEmpty() ? -1 : rowForUid(keySourceUid);
    if (systems.isEmpty() || (!keySourceUid.isEmpty() && keySource < 0)) {
        return -1;
    }
    QList<Row> added;
    added.reserve(systems.size());
    std::vector<dsd_library::PickedFile> files;
    const auto form = systems.first().toMap().value(QStringLiteral("form")).value<OpenedRecord>();
    for (const QVariant& system : systems) {
        QVariantMap draft = system.toMap();
        const std::vector<dsd_library::PickedFile> picked = take_picked(&draft);
        files.insert(files.end(), picked.begin(), picked.end());
        Row row;
        if (!newRow(system, keySource, &row)) {
            return -1;
        }
        if (form && form->rows.size() == static_cast<std::size_t>(systems.size())) {
            row.uid = to_qstring(form->rows[static_cast<std::size_t>(added.size())]->uid); // it is saved by now
        }
        added.append(row);
    }
    return appendRows(added, files, nullptr, form);
}

bool
SavedSystemsModel::takeRetainedKey(int source, const QVariantMap& system, QVariantMap* fields) const {
    *fields = system;
    if (source < 0) {
        return true;
    }
    const Row& stored = m_rows.at(source);
    if (system.contains(QStringLiteral("encKeyValue"))) {
        return false;
    }
    if (!stored.decryptionProfileUid.isEmpty()
        && system.value(QStringLiteral("decryptionProfileUid")).toString() == stored.decryptionProfileUid) {
        return true;
    }
    if (stored.encKeyType.isEmpty() || stored.encKeyValue.isEmpty()
        || system.value(QStringLiteral("encKeyType")).toString() != stored.encKeyType) {
        return false;
    }
    // This map stays in C++; the row persists the private value under its own fresh UID.
    fields->insert(QStringLiteral("encKeyValue"), stored.encKeyValue);
    return true;
}

bool
SavedSystemsModel::newRow(const QVariant& system, int keySource, Row* row) const {
    QVariantMap draft;
    QVariantMap fields;
    if (system.typeId() != QMetaType::QVariantMap
        || !radio_settings_valid(system.toMap().value(QStringLiteral("radioSettings")))
        || !new_row_fields(system.toMap(), &draft) || !takeRetainedKey(keySource, draft, &fields)) {
        return false;
    }
    *row = rowFromMap(fields, Row());
    row->uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    row->filePath = migratedReplay(QString(), row->filePath);
    fillPlaceNames(*row, QVariantMap());
    return true;
}

bool
SavedSystemsModel::addShared(const QList<Row>& added, const std::vector<dsd_library::PickedFile>& files,
                             const dsd_library::Library::Check& check, const OpenedRecord& form) {
    std::vector<dsd_library::Row> drafts;
    QStringList ids;
    for (const Row& row : added) {
        dsd_library::Row draft{m_lists->shown().mark(), to_text(row.uid), {}};
        if (!shared_fields(dsd_library::Store::Systems, storedForm(row), &draft.fields)) {
            return isSaved({}); // Failed
        }
        drafts.push_back(std::move(draft));
        ids.append(row.uid);
    }
    sharePlayedPathsToo(added);
    const bool saved = isSaved(m_lists->add(dsd_library::Store::Systems, form, std::move(drafts), files, check));
    m_lastSave.insert(QStringLiteral("uids"), ids);
    if (!saved && form && !form->rows.empty()) {
        m_lists->readAgain(); // they are there, and some of the edits can be in
    }
    return saved;
}

int
SavedSystemsModel::showAdded(const QList<Row>& added) {
    QList<Row> fresh;
    QString first;
    for (const Row& row : added) {
        if (m_lists != nullptr && !m_lists->saved(dsd_library::Store::Systems, row.uid)) {
            continue; // another program removed it since
        }
        first = first.isEmpty() ? row.uid : first;
        const int at = rowForUid(row.uid);
        if (at < 0) {
            fresh.append(m_lists != nullptr ? savedRow(row.uid, row) : row);
        } else {
            m_rows[at] = savedRow(row.uid, row);
            Q_EMIT dataChanged(index(at), index(at));
        }
    }
    if (!fresh.isEmpty()) {
        beginInsertRows(QModelIndex(), count(), count() + static_cast<int>(fresh.size()) - 1);
        m_rows.append(fresh);
        endInsertRows();
    }
    sharePlayedPaths();
    Q_EMIT sitesChanged();
    if (!fresh.isEmpty()) {
        Q_EMIT countChanged();
    }
    return rowForUid(first);
}

int
SavedSystemsModel::appendRows(const QList<Row>& added, const std::vector<dsd_library::PickedFile>& files,
                              const dsd_library::Library::Check& check, const OpenedRecord& form) {
    // Adopts in order and stops at the first refusal.
    if (!std::all_of(added.cbegin(), added.cend(), [this](const Row& row) { return adoptReplay(row.filePath); })) {
        return -1;
    }
    if (m_lists != nullptr ? !addShared(added, files, check, form) : !saveRows(m_rows + added)) {
        return -1;
    }
    return showAdded(added);
}

namespace {

/* The fields a site added to a group takes from the group's lead row (addSitesLike()): its receiver and tuner, its
   options, files and encryption. Never its identity, recency, avoid, Tier III channels or radio controls. */
const QStringList&
lead_copied_fields() {
    static const QStringList fields{QStringLiteral("sourceType"),
                                    QStringLiteral("host"),
                                    QStringLiteral("port"),
                                    QStringLiteral("filePath"),
                                    QStringLiteral("rtlSerial"),
                                    QStringLiteral("airspy"),
                                    QStringLiteral("gainDb"),
                                    QStringLiteral("ppm"),
                                    QStringLiteral("hangtime"),
                                    QStringLiteral("bandwidthKhz"),
                                    QStringLiteral("biasTee"),
                                    QStringLiteral("extraArgs"),
                                    QStringLiteral("rememberTalkgroups"),
                                    QStringLiteral("keyCsvPath"),
                                    QStringLiteral("keyCsvHex"),
                                    QStringLiteral("encKeyType"),
                                    QStringLiteral("encForceKey"),
                                    QStringLiteral("decryptionProfileUid"),
                                    QStringLiteral("p25BandplanCsvPath"),
                                    QStringLiteral("srcCsvPath")};
    return fields;
}

/* The fields it takes from its own site, as an import gives them. */
const QStringList&
site_fields() {
    static const QStringList fields{
        QStringLiteral("freqMhz"),      QStringLiteral("decodeFlag"),   QStringLiteral("trunking"),
        QStringLiteral("chanCsvPath"),  QStringLiteral("groupCsvPath"), QStringLiteral("rrSid"),
        QStringLiteral("rrSiteId"),     QStringLiteral("siteName"),     QStringLiteral("siteLat"),
        QStringLiteral("siteLon"),      QStringLiteral("hasSitePos"),   QStringLiteral("place"),
        QStringLiteral("rrSiteFreqsHz")};
    return fields;
}

/* addSitesLike()'s refusal: @p code, the sentence for it (naming @p site where it can, with the start check's
   @p reason for "start-refused") and the site. */
QVariantMap
add_sites_refused(const QString& code, const QString& site, const QString& reason = QString()) {
    QString message;
    if (code == QLatin1String("lead-changed")) {
        message = QCoreApplication::translate("SavedSystemsModel",
                                              "This system was removed or changed. Open it again to add sites.");
    } else if (code == QLatin1String("already-saved")) {
        message = QCoreApplication::translate("SavedSystemsModel", "%1 is already saved on this card.").arg(site);
    } else if (code == QLatin1String("start-refused")) {
        message = site.isEmpty()
                      ? QCoreApplication::translate("SavedSystemsModel", "A new site cannot be added. %1").arg(reason)
                      : QCoreApplication::translate("SavedSystemsModel", "%1 cannot be added. %2").arg(site, reason);
    } else if (code == QLatin1String("not-saved")) {
        message = QCoreApplication::translate("SavedSystemsModel", "Could not save the new sites.");
    } else {
        message = QCoreApplication::translate("SavedSystemsModel",
                                              "The chosen sites do not match this system. Load its sites again.");
    }
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), code},
            {QStringLiteral("message"), message},
            {QStringLiteral("site"), site}};
}

} // namespace

QVariantMap
SavedSystemsModel::addSitesRefusal(int lead, const QString& expectedKey, const QString& expectedReceiver,
                                   const QVariantList& sites) const {
    // The group is the system on every receiver; the receiver the new sites copy from the lead is checked apart.
    if (lead < 0 || expectedKey.isEmpty() || groupKey(lead) != expectedKey
        || receiverIdentity(lead) != expectedReceiver) {
        return add_sites_refused(QStringLiteral("lead-changed"), QString());
    }
    if (sites.isEmpty()) {
        return add_sites_refused(QStringLiteral("invalid-site"), QString());
    }
    QSet<int> saved;
    for (const QVariant& row : groupRows(expectedKey)) {
        saved.insert(m_rows.at(row.toInt()).rrSiteId);
    }
    QSet<int> seen;
    for (const QVariant& value : sites) {
        const QVariantMap site = value.toMap();
        const QString name = site.value(QStringLiteral("siteName")).toString();
        const int sid = stored_int_or(site.value(QStringLiteral("rrSid")), 0);
        const int id = stored_int_or(site.value(QStringLiteral("rrSiteId")), 0);
        if (value.typeId() != QMetaType::QVariantMap || sid != m_rows.at(lead).rrSid || id <= 0 || seen.contains(id)) {
            return add_sites_refused(QStringLiteral("invalid-site"), name);
        }
        if (saved.contains(id)) {
            return add_sites_refused(QStringLiteral("already-saved"), name);
        }
        seen.insert(id);
    }
    return {};
}

bool
SavedSystemsModel::buildSitesLike(int lead, const QVariantList& sites, QList<Row>* added, QVariantMap* refusal) const {
    const Row& from = m_rows.at(lead);
    const QVariantMap leadFields = mapFromRow(from);
    const QString title = site_group_title(leadFields);
    // addAll()'s retained-key rule copies a private key; a lead without one is no key source (it would be refused).
    const int keySource = !from.encKeyType.isEmpty() && !from.encKeyValue.isEmpty() ? lead : -1;
    for (const QVariant& value : sites) {
        const QVariantMap site = value.toMap();
        const QString name = site.value(QStringLiteral("siteName")).toString();
        QVariantMap system;
        for (const QString& field : lead_copied_fields()) {
            system.insert(field, leadFields.value(field));
        }
        for (const QString& field : site_fields()) {
            if (site.contains(field)) {
                system.insert(field, site.value(field));
            }
        }
        system.insert(QStringLiteral("name"), name.isEmpty() ? title : title + QStringLiteral(" — ") + name);
        Row row;
        if (!newRow(system, keySource, &row)) {
            *refusal = add_sites_refused(QStringLiteral("invalid-site"), name);
            return false;
        }
        // The check judges the row as a start of it would run: its private key included, which stays in C++.
        QVariantMap checked = mapFromRow(row);
        checked.insert(QStringLiteral("encKeyValue"), row.encKeyValue);
        const QString reason =
            m_savedRowCheck ? m_savedRowCheck(checked)
                            : QCoreApplication::translate("SavedSystemsModel", "Its settings could not be checked.");
        if (!reason.isEmpty()) {
            *refusal = add_sites_refused(QStringLiteral("start-refused"), name, reason);
            return false;
        }
        added->append(row);
    }
    return true;
}

std::vector<dsd_library::PickedFile>
SavedSystemsModel::filesOfSites(int lead, const QVariantList& sites) const {
    std::vector<dsd_library::PickedFile> files;
    for (const QString& path :
         {m_rows.at(lead).keyCsvPath, m_rows.at(lead).p25BandplanCsvPath, m_rows.at(lead).srcCsvPath}) {
        if (!path.isEmpty()) {
            files.push_back(dsd_library::pick_file(to_text(path)));
        }
    }
    for (const QVariant& value : sites) {
        const QVariantMap site = value.toMap();
        for (const QString& kind : {QStringLiteral("chanCsv"), QStringLiteral("groupCsv")}) {
            const QString path = site.value(kind + QStringLiteral("Path")).toString();
            const QString mark = site.value(kind + QStringLiteral("Mark")).toString();
            if (!path.isEmpty()) {
                // A list that a system has already comes without a mark: it is used as it is, for that system too.
                const bool used = mark.isEmpty() && !systemsReferencingPath(path).isEmpty();
                files.push_back(used ? dsd_library::pick_file(to_text(path)) : picked_file(path, mark));
            }
        }
    }
    return files;
}

namespace {

/* addSitesLike()'s check on the library that the sites go into: the system @p lead still has what they copy of it, and
   none of @p sites of its RadioReference system was saved meanwhile. */
dsd_library::Library::Check
sites_fit(const SharedRow& lead, const QVariantList& sites) {
    return [lead, sites](const dsd_library::Library& now) {
        const dsd_library::Row* const stored = now.find(dsd_library::Store::Systems, lead->uid);
        if (stored == nullptr) {
            return false;
        }
        const QJsonArray both = shared_objects(dsd_library::Store::Systems, {*lead, *stored});
        const QJsonObject changed = changed_members(both.at(0).toObject(), both.at(1).toObject());
        const QStringList changes = changed.keys();
        const QStringList others{QStringLiteral("encKeyValue"), QStringLiteral("name"), QStringLiteral("rrSid")};
        if (std::any_of(changes.cbegin(), changes.cend(), [&others](const QString& field) {
                return others.contains(field) || lead_copied_fields().contains(field);
            })) {
            return false;
        }
        QSet<int> ids;
        for (const QVariant& site : sites) {
            ids.insert(stored_int_or(site.toMap().value(QStringLiteral("rrSiteId")), 0));
        }
        const int system = stored_int_or(both.at(1).toObject().value(QStringLiteral("rrSid")).toVariant(), 0);
        const QJsonArray saved = shared_objects(dsd_library::Store::Systems, now.rows(dsd_library::Store::Systems));
        return std::none_of(saved.cbegin(), saved.cend(), [&ids, system](const QJsonValue& value) {
            const QJsonObject row = value.toObject();
            return stored_int_or(row.value(QStringLiteral("rrSid")).toVariant(), 0) == system
                   && ids.contains(stored_int_or(row.value(QStringLiteral("rrSiteId")).toVariant(), 0));
        });
    };
}

} // namespace

QVariantMap
SavedSystemsModel::addSitesLike(const QString& leadUid, const QString& leadGroupKey, const QString& leadReceiver,
                                const QVariantList& sites) {
    m_lastSave.clear();
    if (!isSettled()) {
        QVariantMap busy = add_sites_refused(QStringLiteral("not-saved"), QString());
        sayLastSave(&busy);
        return busy;
    }
    const int lead = rowForUid(leadUid);
    QVariantMap refusal = addSitesRefusal(lead, leadGroupKey, leadReceiver, sites);
    QList<Row> added;
    if (!refusal.isEmpty() || !buildSitesLike(lead, sites, &added, &refusal)) {
        return refusal;
    }
    const int first = m_lists == nullptr ? appendRows(added, {}, nullptr, nullptr)
                                         : appendRows(added, filesOfSites(lead, sites),
                                                      sites_fit(m_rows.at(lead).stored, sites), nullptr);
    if (first < 0) {
        refusal = add_sites_refused(QStringLiteral("not-saved"), QString());
        sayLastSave(&refusal);
        return refusal;
    }
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("first"), first},
            {QStringLiteral("count"), static_cast<int>(added.size())}};
}

QVariantMap
SavedSystemsModel::openedNow(const QVariant& opened) {
    const SharedRow form = opened_row(opened.value<OpenedRecord>());
    if (!form) {
        return {};
    }
    (void)m_lists->settle(dsd_library::Store::Systems); // refused, the save will say so
    return mapFromRow(sharedRow(opened_row(opened.value<OpenedRecord>())));
}

QVariant
SavedSystemsModel::newForm() const {
    return m_lists != nullptr ? QVariant::fromValue(open_record(nullptr)) : QVariant();
}

bool
SavedSystemsModel::isSaved(const dsd_library::Saved& saved, const QString& name) {
    m_lastSave = shared_answer(saved, name);
    put_question(dsd_library::Store::Systems, saved, &m_lastSave);
    if (saved.status == dsd_library::Status::MaybeSaved) {
        keepMaybePlayed();
        m_lists->readAgain();
    }
    return saved.status == dsd_library::Status::Ok;
}

void
SavedSystemsModel::readAfterClash() {
    if (was_changed_meanwhile(m_lastSave)) {
        m_lists->readAgain(); // what the user then asks for is for what is there now
    }
}

bool
SavedSystemsModel::isSettled() {
    if (m_lists == nullptr) {
        return true;
    }
    if (m_lists->settle(dsd_library::Store::Systems)) {
        m_lists->readIfUnread(dsd_library::Store::Systems); // the rows are those of the last reading that went well
        return true;
    }
    dsd_library::Saved busy;
    busy.status = dsd_library::Status::Busy;
    return isSaved(busy);
}

void
SavedSystemsModel::sayUnread() {
    dsd_library::Saved unread;
    unread.status = dsd_library::Status::CannotRead;
    m_lastSave = shared_answer(unread);
    m_lists->readAgain();
}

void
SavedSystemsModel::sayLastSave(QVariantMap* refusal) const {
    if (m_lastSave.contains(QStringLiteral("text"))) {
        refusal->insert(QStringLiteral("message"), m_lastSave.value(QStringLiteral("text")));
    }
}

bool
SavedSystemsModel::openedRow(int* row, QVariantMap* edit, Row* was) {
    OpenedRecord form = take_opened(edit);
    const QString shown = m_rows.value(*row).uid;
    if (!isSettled()) {
        return false;
    }
    if (m_lists == nullptr || !form) {
        *row = m_lists != nullptr ? rowForUid(shown) : *row;
        if (*row < 0 || *row >= m_rows.size()) {
            return false;
        }
        *was = m_rows.at(*row);
        was->form = open_record(was->stored);
        return true;
    }
    const SharedRow opened = form->rows.front();
    const QString uid = to_qstring(opened->uid);
    if (rowForUid(uid) < 0 && !m_storeLoaded) {
        m_lists->readAgain();
    }
    *row = rowForUid(uid);
    if (*row < 0) {
        dsd_library::Saved gone;
        gone.status = !m_storeLoaded                            ? dsd_library::Status::CannotRead
                      : opened->mark == m_lists->shown().mark() ? dsd_library::Status::Deleted
                                                                : dsd_library::Status::OtherLibrary;
        return isSaved(gone);
    }
    *was = sharedRow(opened);
    was->form = form;
    return true;
}

bool
SavedSystemsModel::editedRow(const Row& was, const QVariantMap& system, Row* edited) const {
    if (!radio_settings_valid(system.value(QStringLiteral("radioSettings")))) {
        return false;
    }
    // WP-D4: tuning/CSV content that no longer describes the imported site, or a re-import whose provenance the caller
    // dropped, ends the stored provenance; only what this edit carries of its own (a re-import's) describes it now.
    QVariantMap fields;
    if (!edit_fields(mapFromRow(was), system, &fields)) {
        return false;
    }
    // Missing encKeyValue means Keep; a present empty value explicitly clears it.
    *edited = rowFromMap(fields, was);
    fillPlaceNames(*edited, was.place);
    // A draft opened before the replay migration finished still names the cached file: it saves as the copy.
    edited->filePath = migratedReplay(edited->uid, edited->filePath);
    return true;
}

bool
SavedSystemsModel::storeRow(int row, const Row& was, const Row& edited,
                            const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check,
                            const SharedRow& over) {
    if (m_lists == nullptr) {
        auto next = m_rows;
        next[row] = edited;
        if (!saveRows(next)) {
            return false;
        }
        m_rows = std::move(next);
        return true;
    }
    sharePlayedPathsToo({edited});
    if (!isSaved(m_lists->edit(dsd_library::Store::Systems, was.form, storedForm(was), storedForm(edited), files, check,
                               false, over))) {
        return false;
    }
    m_rows[row] = savedRow(edited.uid, edited);
    sharePlayedPaths();
    return true;
}

bool
SavedSystemsModel::update(int row, const QVariantMap& system) {
    return updateIf(row, system, nullptr);
}

bool
SavedSystemsModel::updateIf(int row, const QVariantMap& system, const dsd_library::Library::Check& check) {
    m_lastSave.clear();
    QVariantMap edit = system;
    const std::vector<dsd_library::PickedFile> files = take_picked(&edit);
    const auto over = edit.take(QStringLiteral("over")).value<SharedRow>();
    Row was;
    Row edited;
    if (!openedRow(&row, &edit, &was) || !editedRow(was, edit, &edited)) {
        return false;
    }
    const QString file = edited.filePath;
    if ((file != was.filePath && !adoptReplay(file)) || !storeRow(row, was, edited, files, check, over)) {
        readAfterClash();
        return false;
    }
    const QModelIndex idx = index(row);
    Q_EMIT dataChanged(idx, idx);
    Q_EMIT sitesChanged();
    if (file != was.filePath) {
        releaseReplayIfUnused(was.filePath);
    }
    return true;
}

bool
SavedSystemsModel::updateRadioSettings(const QString& uid, const QVariantMap& asked) {
    m_lastSave.clear();
    QVariantMap changes = asked;
    const OpenedRecord opened = take_opened(&changes);
    if (!isSettled()) {
        return false;
    }
    const int row = rowForUid(uid);
    if (row < 0 || changes.isEmpty() || !radio_settings_valid(changes)) {
        return false;
    }
    const Row before = opened ? sharedRow(opened->rows.front()) : m_rows.at(row);
    auto settings = before.radioSettings;
    if (changes.contains(QStringLiteral("decodeFlag"))) {
        settings.remove(QStringLiteral("modulation"));
    }
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        settings.insert(it.key(), it.value());
    }
    QVariantMap fields{{QStringLiteral("radioSettings"), settings}};
    if (opened) {
        fields.insert(QStringLiteral("opened"), QVariant::fromValue(opened));
    }
    if (changes.contains(QStringLiteral("decodeFlag"))) {
        fields.insert(QStringLiteral("decodeFlag"), changes.value(QStringLiteral("decodeFlag")));
    }
    return update(row, fields);
}

bool
SavedSystemsModel::groupListAttachable(const QString& uid, const QVariantMap& tuning) const {
    const int row = rowForUid(uid);
    if (row < 0 || !m_rows.at(row).groupCsvPath.isEmpty()) {
        return false;
    }
    const QVariantMap stored = get(row);
    // Compared as text: QML hands a bool or a string over as the variant it made, the store as its own. The frequency
    // as the Hz it tunes: another spelling is the same tuning, another frequency (of the same site too) is not.
    const bool sameTuning =
        std::all_of(std::begin(kTuningProvenanceKeys), std::end(kTuningProvenanceKeys), [&](const char* key) {
            const QString name = QLatin1String(key);
            return tuning.contains(name)
                   && (name == QLatin1String("freqMhz")
                           ? same_frequency(stored.value(name).toString(), tuning.value(name).toString())
                           : tuning.value(name).toString() == stored.value(name).toString());
        });
    // Still the RadioReference site the session started: a re-import of another site at the same tuning is not.
    const bool sameSite = std::all_of(std::begin(kSiteIdentityKeys), std::end(kSiteIdentityKeys), [&](const char* key) {
        const QString name = QLatin1String(key);
        int captured = 0;
        return stored_int(tuning.value(name), &captured) && captured == stored.value(name).toInt();
    });
    // And the receiver: the same source and endpoint, every field of it captured.
    const bool receiverCaptured = std::all_of(std::begin(kReceiverKeys), std::end(kReceiverKeys),
                                              [&](const char* key) { return tuning.contains(QLatin1String(key)); });
    return sameTuning && sameSite && receiverCaptured && receiver_identity(tuning) == receiver_identity(stored);
}

bool
SavedSystemsModel::tuningChangeEndsSite(const QVariantMap& previous, const QVariantMap& draft) {
    return tuning_change_ends_site(previous, draft);
}

bool
SavedSystemsModel::attachGroupList(const QString& uid, const QString& path, const QVariantMap& tuning,
                                   const QString& mark) {
    m_lastSave.clear();
    if (!isSettled() || path.isEmpty() || !groupListAttachable(uid, tuning)) {
        return false;
    }
    const int row = rowForUid(uid);
    auto next = m_rows;
    next[row].groupCsvPath = path;
    if (m_lists == nullptr) {
        if (!saveRows(next)) {
            return false;
        }
    } else {
        QVariantMap started = tuning;
        const OpenedRecord opened = take_opened(&started);
        dsd_library::Row attached;
        if (!opened
            || !shared_fields(dsd_library::Store::Systems, {{QStringLiteral("groupCsvPath"), path}},
                              &attached.fields)) {
            return false;
        }
        attached.uid = opened->rows.front()->uid;
        const dsd_library::PickedFile list = picked_file(path, mark, QStringLiteral("groupCsvPath"));
        if (!isSaved(m_lists->change(dsd_library::Store::Systems, {attached}, [&](dsd_library::Library& library) {
                return library.attach_list(*opened->rows.front(), list);
            }))) {
            return false;
        }
        next[row] = savedRow(uid, next.at(row));
    }
    m_rows = std::move(next);
    sharePlayedPaths();
    tellChanged(row, row, {}, false);
    return true;
}

bool
SavedSystemsModel::clearRadioSetting(const QString& uid, const QString& key) {
    m_lastSave.clear();
    if (!isSettled()) {
        return false;
    }
    const int row = rowForUid(uid);
    const bool control =
        key == QLatin1String("squelch") || key == QLatin1String("modulation") || key == QLatin1String("decodeFlag");
    if (row < 0 || !control) {
        return false;
    }
    auto settings = m_rows.at(row).radioSettings;
    if (!settings.contains(key)) {
        return true;
    }
    settings.remove(key);
    return update(row, QVariantMap{{QStringLiteral("radioSettings"), settings}});
}

void
SavedSystemsModel::dropRow(int row, QList<Row>&& next) {
    const Row gone = m_rows.at(row);
    beginRemoveRows(QModelIndex(), row, row);
    m_rows = std::move(next);
    endRemoveRows();
    sharePlayedPaths();
    // The Tier III channels file its starts wrote (SessionArgsBuilder) goes with it.
    if (!canonicalUid(gone.uid).isEmpty()) {
        removeDmrChannelsFile(gone.uid);
    }
    Q_EMIT sitesChanged();
    Q_EMIT countChanged();
    releaseReplayIfUnused(gone.filePath);
    Q_EMIT systemRemoved(gone.uid);
}

bool
SavedSystemsModel::removeShared(int row, const QStringList& agreed, const OpenedRecord& opened) {
    const Row shown = m_rows.value(row);
    const bool unread = isUnreadable();
    if (!isSettled()) {
        return false;
    }
    const SharedRow asked = opened_row(opened);
    const SharedRow gone = asked ? asked : shown.stored; // as the user saw it, whatever was read since
    if (!gone) {
        if (unread) {
            sayUnread();
        }
        return false;
    }
    std::vector<dsd_library::Text> lists;
    std::transform(agreed.cbegin(), agreed.cend(), std::back_inserter(lists), to_text);
    const dsd_library::Saved removed = m_lists->remove(dsd_library::Store::Systems, *gone, lists);
    if (!isSaved(removed, sharedRow(gone).name)) {
        readAfterClash();
        return false;
    }
    const int at = rowForUid(to_qstring(gone->uid));
    if (at >= 0) {
        auto next = m_rows;
        next.removeAt(at);
        dropRow(at, std::move(next));
    } else if (isUnreadable()) {
        m_lists->readAgain();
    }
    return true;
}

bool
SavedSystemsModel::remove(int row, const QStringList& agreed, const QVariant& opened) {
    m_lastSave.clear();
    if (m_lists != nullptr) {
        return removeShared(row, agreed, opened.value<OpenedRecord>());
    }
    if (row < 0 || row >= m_rows.size()) {
        return false;
    }
    // Saved first: a removal that did not reach the disk comes back at the next launch, so the card (and anything
    // that follows rows out of the model) must keep it.
    auto next = m_rows;
    next.removeAt(row);
    if (!saveRows(next)) {
        return false;
    }
    dropRow(row, std::move(next));
    return true;
}

namespace {

/* updateReceiver()'s refusal: @p reason (its code), the receiver or option @p field at fault and the sentence. */
QVariantMap
receiver_refused(const char* reason, const QString& field, const QString& message) {
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("reason"), QString::fromLatin1(reason)},
            {QStringLiteral("field"), field},
            {QStringLiteral("message"), message}};
}

/* Whether a quick receiver edit can write or replace @p kind: an RTL-SDR, rtl_tcp or an Airspy. */
bool
quick_receiver_kind(const QString& kind) {
    return kind == QLatin1String("usb") || kind == QLatin1String("rtltcp") || kind == QLatin1String("airspy");
}

/* Why a row saved on @p current cannot take the receiver @p receiver, or an empty map: the kinds, then the chosen
   kind's own fields as the app receiver holds them (app_receiver_error()). */
QVariantMap
receiver_choice_refusal(const QString& current, const QVariantMap& receiver) {
    if (!quick_receiver_kind(current)) {
        return receiver_refused(
            "unsupported", QString(),
            QCoreApplication::translate("SavedSystemsModel", "Change this site's receiver in its editor."));
    }
    const QVariant kindValue = receiver.value(QStringLiteral("kind"));
    const QString kind = kindValue.toString();
    if (kindValue.typeId() != QMetaType::QString || !quick_receiver_kind(kind)) {
        return receiver_refused("invalid", QStringLiteral("kind"),
                                QCoreApplication::translate("SavedSystemsModel", "Choose RTL-SDR, RTL-TCP or Airspy."));
    }
    const QString error = app_receiver_error(receiver);
    if (error.isEmpty()) {
        return {};
    }
    QString field = QStringLiteral("airspy");
    if (kind == QLatin1String("usb")) {
        field = QStringLiteral("rtlSerial");
    } else if (kind == QLatin1String("rtltcp")) {
        field = error == QLatin1String(kAppReceiverHostText) ? QStringLiteral("host") : QStringLiteral("port");
    }
    return receiver_refused("invalid", field, error);
}

} // namespace

bool
SavedSystemsModel::duplicatesSite(int row, const Row& candidate) const {
    if (!site_grouped(candidate.rrSid, candidate.rrSiteId)) {
        return false;
    }
    const auto receiverOf = [](const Row& at) {
        return receiver_identity(at.sourceType, at.host, at.port, at.airspy.value(QStringLiteral("serial")).toString(),
                                 at.rtlSerial, at.filePath);
    };
    const QString receiver = receiverOf(candidate);
    for (int i = 0; i < m_rows.size(); ++i) {
        const Row& other = m_rows.at(i);
        if (i != row && other.rrSid == candidate.rrSid && other.rrSiteId == candidate.rrSiteId
            && receiverOf(other) == receiver) {
            return true;
        }
    }
    return false;
}

bool
SavedSystemsModel::receiverSwitched(int row, const Row& was, const QVariantMap& receiver, Row* switched,
                                    QVariantMap* refusal) const {
    *refusal = receiver_choice_refusal(was.sourceType, receiver);
    if (!refusal->isEmpty()) {
        return false;
    }
    // The wizard's Source step: the chosen kind's endpoint; the other kinds' fields stay for a switch back, but for
    // the dongle serial, which only a USB row keeps.
    Row next = was;
    next.sourceType = receiver.value(QStringLiteral("kind")).toString();
    next.rtlSerial =
        next.sourceType == QLatin1String("usb") ? receiver.value(QStringLiteral("rtlSerial")).toString() : QString();
    if (next.sourceType == QLatin1String("rtltcp")) {
        next.host = receiver.value(QStringLiteral("host")).toString().trimmed();
        map_take_port(receiver, QStringLiteral("port"), &next.port);
    } else if (next.sourceType == QLatin1String("airspy")) {
        next.airspy = receiver.value(QStringLiteral("airspy")).toMap();
    }
    // Judged as a start of it would run: its private key included, which stays in C++.
    QVariantMap checked = mapFromRow(next);
    checked.insert(QStringLiteral("encKeyValue"), next.encKeyValue);
    if (!m_receiverOptionCheck || !m_savedRowCheck) {
        *refusal =
            receiver_refused("start-refused", QString(),
                             QCoreApplication::translate("SavedSystemsModel", "Its settings could not be checked."));
        return false;
    }
    const QVariantMap conflict = m_receiverOptionCheck(checked, next.sourceType);
    if (!conflict.isEmpty()) {
        *refusal = receiver_refused("options", conflict.value(QStringLiteral("field")).toString(),
                                    conflict.value(QStringLiteral("message")).toString());
        return false;
    }
    const QString reason = m_savedRowCheck(checked);
    if (!reason.isEmpty()) {
        *refusal = receiver_refused("start-refused", QString(), reason);
        return false;
    }
    // Unchanged as stored, a save is a no-op that makes no duplicate (a pair saved before stays savable); a switch that
    // would make one is refused.
    if (storedForm(next) != storedForm(was) && duplicatesSite(row, next)) {
        const QString site = next.siteName.isEmpty() ? next.name : next.siteName;
        *refusal = receiver_refused(
            "duplicate", QString(),
            QCoreApplication::translate("SavedSystemsModel", "%1 is already saved on this receiver.").arg(site));
        return false;
    }
    *switched = std::move(next);
    return true;
}

QVariantMap
SavedSystemsModel::updateReceiver(const QString& uid, const QVariantMap& receiver) {
    m_lastSave.clear();
    int row = rowForUid(uid);
    QVariantMap choice = receiver;
    Row was;
    QVariantMap refusal;
    if (!openedRow(&row, &choice, &was)) {
        const bool gone = m_lastSave.isEmpty() || !m_lastSave.value(QStringLiteral("reason")).toString().isEmpty();
        refusal = receiver_refused(gone ? "gone" : "not-saved", QString(),
                                   QCoreApplication::translate("SavedSystemsModel", "This site is no longer saved."));
        sayLastSave(&refusal);
        return refusal;
    }
    Row switched;
    if (!receiverSwitched(row, was, choice, &switched, &refusal)) {
        return refusal;
    }
    QVariantMap ok{{QStringLiteral("ok"), true}};
    // Compared as stored: QVariant equality takes a number for the string of its digits, and a switch that repairs a
    // restored Airspy serial stored as a number to its string must be saved.
    if (storedForm(switched) == storedForm(was)) {
        return ok;
    }
    if (!storeRow(row, was, switched, {}, nullptr)) {
        refusal = receiver_refused("not-saved", QString(),
                                   QCoreApplication::translate("SavedSystemsModel", "Could not save the receiver."));
        sayLastSave(&refusal);
        return refusal;
    }
    const QModelIndex idx = index(row);
    Q_EMIT dataChanged(idx, idx);
    Q_EMIT sitesChanged();
    return ok;
}

QStringList
SavedSystemsModel::tuningProvenanceFields() const {
    QStringList fields;
    for (const char* key : kTuningProvenanceKeys) {
        fields.append(QLatin1String(key));
    }
    return fields;
}

QStringList
SavedSystemsModel::importProvenanceFields() const {
    QStringList fields;
    for (const char* key : kFreshProvenanceKeys) {
        fields.append(QLatin1String(key));
    }
    return fields;
}

QStringList
SavedSystemsModel::groupListTuningFields() const {
    QStringList fields = tuningProvenanceFields();
    for (const char* key : kSiteIdentityKeys) {
        fields.append(QLatin1String(key));
    }
    for (const char* key : kReceiverKeys) {
        fields.append(QLatin1String(key));
    }
    if (m_lists != nullptr) {
        fields.append(QStringLiteral("opened"));
    }
    return fields;
}

QVariantMap
SavedSystemsModel::get(int row) const {
    if (row < 0 || row >= m_rows.size()) {
        return QVariantMap();
    }
    QVariantMap map = mapFromRow(m_rows.at(row));
    if (m_rows.at(row).stored) {
        map.insert(QStringLiteral("opened"), QVariant::fromValue(open_record(m_rows.at(row).stored)));
    }
    return map;
}

QString
SavedSystemsModel::groupKey(int row) const {
    if (row < 0 || row >= m_rows.size()) {
        return QString();
    }
    const Row& at = m_rows.at(row);
    if (!site_grouped(at.rrSid, at.rrSiteId)) {
        return QString();
    }
    return site_group_key(at.rrSid);
}

QString
SavedSystemsModel::siteGroupKey(int row) const {
    return groupKey(row);
}

QString
SavedSystemsModel::receiverIdentity(int row) const {
    if (row < 0 || row >= m_rows.size()) {
        return QString();
    }
    const Row& at = m_rows.at(row);
    return receiver_identity(at.sourceType, at.host, at.port, at.airspy.value(QStringLiteral("serial")).toString(),
                             at.rtlSerial, at.filePath);
}

SavedSystemsModel::SiteLabel
SavedSystemsModel::siteLabelOf(const QString& uid) const {
    const auto cached = m_siteLabels.constFind(uid);
    if (cached != m_siteLabels.cend()) {
        return *cached;
    }
    const int row = rowForUid(uid);
    if (row < 0) {
        return {};
    }
    QVariantList card = siblingRows(row);
    if (card.isEmpty()) {
        card.append(row);
    }
    QList<SiteLabelKey> keys;
    keys.reserve(card.size());
    for (const QVariant& entry : card) {
        const Row& at = m_rows.at(entry.toInt());
        SiteLabelKey key;
        key.name = at.siteName.isEmpty() ? at.name : at.siteName;
        key.receiver = receiverIdentity(entry.toInt());
        key.receiverText =
            site_receiver_text(at.sourceType, at.host, at.port, at.airspy.value(QStringLiteral("serial")).toString(),
                               at.rtlSerial, at.filePath);
        key.terminal = added_by_terminal(at.stored);
        keys.append(key);
    }
    const QStringList suffixes = site_disambiguations(keys);
    for (qsizetype i = 0; i < card.size(); ++i) {
        SiteLabel label;
        label.disambiguation = suffixes.at(i);
        label.label = site_label_join(keys.at(i).name, suffixes.at(i));
        m_siteLabels.insert(m_rows.at(card.at(i).toInt()).uid, label);
    }
    ++m_siteLabelBuilds;
    return m_siteLabels.value(uid);
}

#ifdef DSD_NEO_TEST_HOOKS
int
SavedSystemsModel::siteLabelBuildsForTest() const {
    return m_siteLabelBuilds;
}
#endif

QString
SavedSystemsModel::siteDisambiguation(const QString& uid) const {
    return siteLabelOf(uid).disambiguation;
}

QString
SavedSystemsModel::receiverLabel(const QString& uid) const {
    const int row = rowForUid(uid);
    if (row < 0) {
        return QString();
    }
    const Row& at = m_rows.at(row);
    return site_receiver_text(at.sourceType, at.host, at.port, at.airspy.value(QStringLiteral("serial")).toString(),
                              at.rtlSerial, at.filePath);
}

QString
SavedSystemsModel::siteLabel(const QString& uid) const {
    return siteLabelOf(uid).label;
}

QString
SavedSystemsModel::siteGroupTitle(int row) const {
    const QVariantList rows = siblingRows(row);
    return rows.isEmpty() ? QString() : site_group_title(mapFromRow(m_rows.at(rows.constFirst().toInt())));
}

QVariantList
SavedSystemsModel::siblingRows(int row) const {
    return groupRows(groupKey(row));
}

QVariantList
SavedSystemsModel::groupRows(const QString& key) const {
    QVariantList rows;
    for (int i = 0; !key.isEmpty() && i < m_rows.size(); ++i) {
        if (groupKey(i) == key) {
            rows.append(i);
        }
    }
    return rows;
}

bool
SavedSystemsModel::roamable(int row) const {
    if (row < 0 || row >= m_rows.size()) {
        return false;
    }
    const Row& at = m_rows.at(row);
    return site_roamable(at.rrSid, at.rrSiteId, at.trunking, at.sourceType, at.extraArgs);
}

int
SavedSystemsModel::nearestRow(int row, double lat, double lon) const {
    return site_nearest_among(siblingRows(row), [this](int index) { return get(index); }, lat, lon);
}

int
SavedSystemsModel::siteCount(int row) const {
    return siblingRows(row).size();
}

double
SavedSystemsModel::distanceKm(int row, double lat, double lon) const {
    const auto site = get(row);
    return site.value("hasSitePos").toBool()
               ? site_distance_km(lat, lon, site.value("siteLat").toDouble(), site.value("siteLon").toDouble())
               : -1;
}

bool
SavedSystemsModel::setAvoidSite(int row, bool avoid) {
    return update(row, {{"avoidSite", avoid}});
}

int
SavedSystemsModel::rowForUid(const QString& uid) const {
    if (!uid.isEmpty()) {
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).uid == uid) {
                return i;
            }
        }
    }
    return -1;
}

QSet<QString>
SavedSystemsModel::uids() const {
    QSet<QString> out;
    out.reserve(m_rows.size());
    for (const Row& row : m_rows) {
        out.insert(row.uid);
    }
    return out;
}

QSet<QString>
SavedSystemsModel::rememberingUids() const {
    QSet<QString> out;
    for (const Row& row : m_rows) {
        if (row.rememberTalkgroups) {
            out.insert(row.uid);
        }
    }
    return out;
}

QVariantMap
SavedSystemsModel::getByUid(const QString& uid) const {
    return get(rowForUid(uid));
}

qint64
SavedSystemsModel::realtimeNowMs() const {
    return m_realtime_now_ms();
}

#ifdef DSD_NEO_TEST_HOOKS
void
SavedSystemsModel::setRealtimeClockForTest(qint64 (*clock)()) {
    m_realtime_now_ms = clock != nullptr ? clock : &realtimeMSecsSinceEpoch;
}
#endif

QVariantMap
SavedSystemsModel::localDay() const {
    const LocalDayWatch::Day day = LocalDayWatch::current();
    return {{QStringLiteral("startMs"), day.startMs}, {QStringLiteral("revision"), day.revision}};
}

void
SavedSystemsModel::touch(int row) {
    if (row < 0 || row >= m_rows.size()) {
        return;
    }
    if (m_lists != nullptr) {
        const QString uid = m_rows.at(row).uid;
        if (!m_lists->settle(dsd_library::Store::Systems)) {
            return;
        }
        row = rowForUid(uid);
        if (row < 0) {
            return;
        }
    }
    // Recency is advisory, so a failed save is not reported; it stays out of memory, though, so the recency shown now
    // is the one the next launch shows.
    auto next = m_rows;
    next[row].lastHeard = m_realtime_now_ms() / 1000;
    if (m_lists == nullptr) {
        if (!saveRows(next)) {
            return;
        }
    } else {
        const dsd_library::Row& heard = *m_rows.at(row).stored;
        const dsd_library::Status saved = m_lists->heard(dsd_library::Store::Systems, heard, next.at(row).lastHeard);
        if (saved == dsd_library::Status::MaybeSaved) {
            m_lists->readAgain();
        }
        if (saved != dsd_library::Status::Ok) {
            return;
        }
        next[row] = savedRow(next.at(row).uid, next.at(row));
    }
    m_rows = std::move(next);
    sharePlayedPaths();
    tellChanged(row, row, {LastHeardRole}, false);
}

QStringList
SavedSystemsModel::systemsReferencingPath(const QString& path) const {
    QStringList names;
    if (path.isEmpty()) {
        return names;
    }
    for (const Row& row : m_rows) {
        if (row.chanCsvPath == path || row.groupCsvPath == path || row.keyCsvPath == path
            || row.p25BandplanCsvPath == path || row.srcCsvPath == path) {
            names.append(row.name);
        }
    }
    return names;
}

QStringList
SavedSystemsModel::csvPaths() const {
    QStringList paths;
    for (const Row& row : m_rows) {
        for (const QString* path :
             {&row.chanCsvPath, &row.groupCsvPath, &row.keyCsvPath, &row.p25BandplanCsvPath, &row.srcCsvPath}) {
            if (!path->isEmpty() && !paths.contains(*path)) {
                paths.append(*path);
            }
        }
    }
    return paths;
}

bool
SavedSystemsModel::clearCsvPath(const QString& path, bool fromRadioReference) {
    return clearPathProvenance(path, true, fromRadioReference);
}

bool
SavedSystemsModel::invalidatePathProvenance(const QString& path) {
    return clearPathProvenance(path, false);
}

bool
SavedSystemsModel::clearPathProvenance(const QString& path, bool clearFields, bool fromRadioReference) {
    if (path.isEmpty()) {
        return true;
    }
    const QVariantMap cleared = rr_provenance_cleared(QVariantMap());
    auto next = m_rows;
    int first = -1;
    int last = -1;
    for (int i = 0; i < next.size(); i++) {
        Row& row = next[i];
        bool names = false;
        // Whether the file named anything that decides the site: every field but a user file's group list does.
        bool describesSite = false;
        for (QString Row::* field :
             {&Row::chanCsvPath, &Row::groupCsvPath, &Row::keyCsvPath, &Row::p25BandplanCsvPath, &Row::srcCsvPath}) {
            if (row.*field == path) {
                names = true;
                describesSite = describesSite || fromRadioReference || field != &Row::groupCsvPath;
                if (clearFields) {
                    (row.*field).clear();
                }
            }
        }
        if (!names) {
            continue;
        }
        // The file no longer describes the site, and the site leaves its group with the only chooser that could lift
        // its avoid. A row with nothing to clear (and no field cleared) is left out: no save, no signal for it.
        const Row clearedRow = describesSite ? rowFromMap(cleared, row) : row;
        if (clearFields || mapFromRow(clearedRow) != mapFromRow(row)) {
            row = clearedRow;
            first = first < 0 ? i : first;
            last = i;
        }
    }
    if (first < 0) {
        return true;
    }
    // Saved first, so a failure leaves every reference in place for a retry to clear.
    if (!saveRows(next)) {
        return false;
    }
    commitChangedRange(std::move(next), first, last, {}, true);
    return true;
}

QStringList
SavedSystemsModel::leftOut(const QList<Row>& next, const QList<int>& changed) const {
    QStringList left;
    for (const int row : changed) {
        if (m_lists != nullptr && next.at(row).stored == m_rows.at(row).stored) {
            left.append(next.at(row).uid);
        }
    }
    return left;
}

dsd_library::Status
SavedSystemsModel::storeRows(QList<Row>* next, const QList<int>& changed) {
    if (m_lists == nullptr) {
        return saveRows(*next) ? dsd_library::Status::Ok : dsd_library::Status::Failed;
    }
    std::vector<dsd_library::RecordEdit> edits;
    QList<int> edited;
    for (const int row : changed) {
        const Row& was = m_rows.at(row);
        dsd_library::RecordEdit edit{*was.stored, {}};
        const QJsonObject fields = changed_members(storedForm(was), storedForm(next->at(row)));
        if (shared_changes(dsd_library::Store::Systems, edit.opened, fields, &edit.draft) == dsd_library::Status::Ok) {
            edits.push_back(std::move(edit));
            edited.append(row);
        } else {
            (*next)[row] = was; // left out
        }
    }
    sharePlayedPathsToo(*next);
    std::vector<dsd_library::Row> tried;
    std::transform(edits.cbegin(), edits.cend(), std::back_inserter(tried), [](const dsd_library::RecordEdit& edit) {
        return dsd_library::Row{edit.opened.mark, edit.opened.uid, edit.draft};
    });
    dsd_library::SavedAll saved;
    const dsd_library::Status status = m_lists
                                           ->change(dsd_library::Store::Systems, tried,
                                                    [&](dsd_library::Library& library) {
                                                        saved = library.save_all(dsd_library::Store::Systems, edits);
                                                        dsd_library::Saved all;
                                                        all.status = saved.status;
                                                        return all;
                                                    })
                                           .status;
    if (status == dsd_library::Status::MaybeSaved) {
        keepMaybePlayed();
        m_lists->readAgain();
    }
    if (status != dsd_library::Status::Ok) {
        return status;
    }
    for (std::size_t i = 0; i < saved.each.size(); ++i) {
        const int row = edited.at(static_cast<qsizetype>(i));
        (*next)[row] = saved.each[i].status == dsd_library::Status::Ok ? savedRow(m_rows.at(row).uid, next->at(row))
                                                                       : m_rows.at(row);
    }
    return status;
}

void
SavedSystemsModel::tellChanged(int first, int last, const QList<int>& roles, bool sites) {
    Q_EMIT dataChanged(index(first), index(last), m_lists == nullptr ? roles : QList<int>());
    if (sites || m_lists != nullptr) {
        Q_EMIT sitesChanged();
    }
}

void
SavedSystemsModel::commitChangedRange(QList<Row>&& next, int first, int last, const QList<int>& roles, bool sites) {
    m_rows = std::move(next);
    sharePlayedPaths();
    // One signal for the whole span: each dataChanged re-runs whatever follows the model over every row.
    tellChanged(first, last, roles, sites);
}

bool
SavedSystemsModel::applyPlaceNames(int stid, const QString& stateName, const QHash<int, QString>& countyNames) {
    if (stid <= 0) {
        return true;
    }
    if (m_lists != nullptr && !m_lists->settle(dsd_library::Store::Systems)) {
        return false;
    }
    auto next = m_rows;
    int first = -1;
    int last = -1;
    QList<int> changed;
    for (int i = 0; i < next.size(); i++) {
        if (apply_place_names(next[i].place, stid, stateName, countyNames)) {
            first = first < 0 ? i : first;
            last = i;
            changed.append(i);
        }
    }
    if (first < 0) {
        return true;
    }
    // A failure leaves every row as it was; the next resolve of this state tries again.
    if (storeRows(&next, changed) != dsd_library::Status::Ok) {
        return false;
    }
    const bool all = leftOut(next, changed).isEmpty();
    commitChangedRange(std::move(next), first, last, {PlaceRole}, false);
    return all;
}

bool
SavedSystemsModel::namePlace(QVariantMap& place, int stid, const QString& stateName,
                             const QHash<int, QString>& countyNames) {
    return stid > 0 && apply_place_names(place, stid, stateName, countyNames);
}

int
SavedSystemsModel::rowForSite(const SiteRefresh& refresh) const {
    const int row = rowForUid(refresh.uid);
    const bool same = row >= 0 && refresh.rrSid > 0 && m_rows.at(row).rrSid == refresh.rrSid
                      && m_rows.at(row).rrSiteId == refresh.rrSiteId;
    return same ? row : -1;
}

int
SavedSystemsModel::refreshSites(const QList<SiteRefresh>& refreshes, QStringList* left) {
    if (m_lists != nullptr && !m_lists->settle(dsd_library::Store::Systems)) {
        return -1;
    }
    auto next = m_rows;
    int applied = 0;
    int first = -1;
    int last = -1;
    QList<int> changed;
    for (const SiteRefresh& refresh : refreshes) {
        const int row = rowForSite(refresh);
        if (row < 0) {
            if (m_lists != nullptr && left != nullptr) {
                left->append(refresh.uid); // gone, or another site by now
            }
            continue;
        }
        applied++;
        // update()'s metadata path: the ids stay, so rename_generated_name() sees the row's own site.
        QVariantMap fields = refresh.fields;
        fields.insert(QStringLiteral("rrSid"), refresh.rrSid);
        fields.insert(QStringLiteral("rrSiteId"), refresh.rrSiteId);
        rename_generated_name(get(row), fields, &fields);
        Row updated = rowFromMap(fields, m_rows.at(row));
        fillPlaceNames(updated, m_rows.at(row).place);
        if (mapFromRow(updated) != mapFromRow(m_rows.at(row))) {
            next[row] = updated;
            first = first < 0 ? row : qMin(first, row);
            last = qMax(last, row);
            if (!changed.contains(row)) {
                changed.append(row);
            }
        }
    }
    if (first < 0) {
        return applied;
    }
    if (storeRows(&next, changed) != dsd_library::Status::Ok) {
        return -1;
    }
    if (left != nullptr) {
        left->append(leftOut(next, changed));
    }
    commitChangedRange(std::move(next), first, last, {}, true);
    return applied;
}

QString
SavedSystemsModel::keyValueForUid(const QString& uid) const {
    const int row = rowForUid(uid);
    return row >= 0 ? m_rows.at(row).encKeyValue : QString();
}

void
SavedSystemsModel::setReplayStore(ReplayStore* replays) {
    m_replays = replays;
}

bool
SavedSystemsModel::adoptReplay(const QString& path) {
    if (path.isEmpty() || m_replays.isNull() || ReplayStore::adopt(path)) {
        return true;
    }
    // Saved naming a copy the manifest still calls pending, a later start could delete what this system uses.
    LOG_WARN("A replay copy could not be marked as used; the system was not saved.\n");
    return false;
}

QString
SavedSystemsModel::migratedReplay(const QString& uid, const QString& path) const {
    return m_replays.isNull() || path.isEmpty() ? path : m_replays->migratedPath(uid, path);
}

void
SavedSystemsModel::releaseReplayIfUnused(const QString& path) {
    if (path.isEmpty() || m_replays.isNull() || ReplayStore::names(filePaths(), path)) {
        return;
    }
    if (m_lists != nullptr) {
        // What is shown can be older than what the save or removal has just seen, which another program may have added to.
        const dsd_library::Library& seen = m_lists->saves();
        if (seen.state(dsd_library::Store::Systems) != dsd_library::StoredRows::State::Whole) {
            return;
        }
        QStringList named;
        const QJsonArray systems = shared_objects(dsd_library::Store::Systems, seen.rows(dsd_library::Store::Systems));
        for (const auto& system : systems) {
            named.append(system.toObject().value(QStringLiteral("filePath")).toString());
        }
        if (ReplayStore::names(named, path)) {
            return;
        }
    }
    // A release that fails keeps the copy: a leak, never a loss.
    if (!ReplayStore::release(path)) {
        LOG_WARN("A replay copy no system uses could not be marked unused; it is kept.\n");
    }
}

QStringList
SavedSystemsModel::filePaths() const {
    QStringList paths;
    for (const Row& row : m_rows) {
        if (!row.filePath.isEmpty() && !paths.contains(row.filePath)) {
            paths.append(row.filePath);
        }
    }
    return paths;
}

QStringList
SavedSystemsModel::playedPaths(const QList<Row>& rows) {
    QStringList paths;
    for (const Row& row : rows) {
        // A system that was switched to a receiver keeps the path of its file, and does not play it.
        if (row.sourceType == QLatin1String("file") && !row.filePath.isEmpty() && !paths.contains(row.filePath)) {
            paths.append(row.filePath);
        }
    }
    return paths;
}

void
SavedSystemsModel::sharePlayedPaths() {
    QStringList paths = playedPaths(m_rows);
    std::copy_if(m_maybePlayed.cbegin(), m_maybePlayed.cend(), std::back_inserter(paths),
                 [&paths](const QString& path) { return !paths.contains(path); });
    const std::lock_guard<std::mutex> lock(m_sharedFilePaths->mutex);
    m_sharedFilePaths->paths = std::move(paths);
    m_sharedFilePaths->known = m_storeLoaded;
}

SavedSystemsModel::FilePathsAnswer
SavedSystemsModel::filePathsAnswer() const {
    return [shared = m_sharedFilePaths](QStringList* paths) {
        const std::lock_guard<std::mutex> lock(shared->mutex);
        if (shared->known) {
            *paths = shared->paths;
        }
        return shared->known;
    };
}

bool
SavedSystemsModel::moveFilePaths(const QList<FilePathMove>& moves, QStringList* applied) {
    applied->clear();
    if (m_lists != nullptr && !m_lists->settle(dsd_library::Store::Systems)) {
        // An earlier move can have named any of them.
        std::transform(moves.cbegin(), moves.cend(), std::back_inserter(*applied),
                       [](const FilePathMove& move) { return move.to; });
        return false;
    }
    auto next = m_rows;
    QList<int> changed;
    QStringList used;
    for (const FilePathMove& move : moves) {
        const int row = rowForUid(move.uid);
        if (row < 0 || next.at(row).filePath != move.from) {
            continue; // edited, removed or reseeded since: the row stays as the user made it
        }
        next[row].filePath = move.to;
        changed.append(row);
        if (!used.contains(move.to)) {
            used.append(move.to);
        }
    }
    if (changed.isEmpty()) {
        return true;
    }
    const dsd_library::Status saved = storeRows(&next, changed);
    if (saved != dsd_library::Status::Ok) {
        if (saved == dsd_library::Status::MaybeSaved) {
            *applied = used;
        }
        return false;
    }
    m_rows = std::move(next);
    for (const int row : changed) {
        tellChanged(row, row, {FilePathRole}, false);
    }
    sharePlayedPaths();
    const QStringList named = filePaths();
    std::copy_if(used.cbegin(), used.cend(), std::back_inserter(*applied),
                 [&named](const QString& path) { return named.contains(path); });
    return true;
}

namespace {

/* Whether a stored rrSiteFreqsHz value @p stored (absent included) is already what the row keeps of it, @p kept. */
bool
site_freqs_stored_as(const QVariant& stored, const QList<qint64>& kept) {
    if (!stored.isValid()) {
        return true;
    }
    const QVariantList list = stored.toList();
    if (stored.typeId() != QMetaType::QVariantList || list.size() != kept.size()) {
        return false;
    }
    for (qsizetype i = 0; i < list.size(); ++i) {
        if (list.at(i).toLongLong() != kept.at(i)) {
            return false;
        }
    }
    return true;
}

} // namespace

SavedSystemsModel::Row
SavedSystemsModel::loadedRow(const QVariantMap& stored, bool* repaired) {
    Row row = rowFromMap(stored, Row());
    bool migrated = stored.contains(QStringLiteral("encKeyType"))
                    && stored.value(QStringLiteral("encKeyType")).typeId() != QMetaType::QString;
    // A gain rowFromMap() held to the editor's range is saved held, RadioReference rows' too.
    int storedGain = 0;
    migrated |= stored_int(stored.value(QStringLiteral("gainDb")), &storedGain) && storedGain != row.gainDb;
    // The P25 Simulcast chip used to carry "-f1 -mq", which pinned Phase 1 only;
    // -mq alone keeps the engine's default decode set, Auto, which includes both
    // Phase 1 and Phase 2.
    if (row.decodeFlag == QLatin1String("-f1 -mq")) {
        row.decodeFlag = QStringLiteral("-mq");
    }
    migrated |= normalizeLoaded(row);
    // Site frequencies validSiteFreqsHz() dropped, sorted or merged are saved so, as the other repairs are.
    migrated |= !site_freqs_stored_as(stored.value(QStringLiteral("rrSiteFreqsHz")), row.rrSiteFreqsHz);
    // A place validPlace() dropped is saved dropped, as the other repairs are.
    const QVariant storedPlace = stored.value(QStringLiteral("place"));
    migrated |= storedPlace.isValid() && row.place.isEmpty() && storedPlace != QVariant(QVariantMap());
    *repaired |= migrated;
    return row;
}

SavedSystemsModel::Row
SavedSystemsModel::sharedRow(const SharedRow& stored, const QJsonObject& object) {
    bool repaired = false;
    Row row = loadedRow(object.toVariantMap(), &repaired);
    row.uid = to_qstring(stored->uid);
    row.stored = stored;
    return row;
}

SavedSystemsModel::Row
SavedSystemsModel::sharedRow(const SharedRow& stored) {
    return sharedRow(stored, shared_objects(dsd_library::Store::Systems, {*stored}).at(0).toObject());
}

SavedSystemsModel::Row
SavedSystemsModel::savedRow(const QString& uid, const Row& otherwise) const {
    const SharedRow stored = m_lists->saved(dsd_library::Store::Systems, uid);
    if (stored) {
        return sharedRow(stored);
    }
    dsd_library::Row record{m_lists->saves().mark(), to_text(uid), {}};
    (void)shared_fields(dsd_library::Store::Systems, storedForm(otherwise), &record.fields); // it was just saved
    Row row = otherwise;
    row.stored = std::make_shared<const dsd_library::Row>(std::move(record));
    return row;
}

void
SavedSystemsModel::showShared() {
    const dsd_library::Library& library = m_lists->shown();
    const auto state = library.state(dsd_library::Store::Systems);
    const bool other_state = std::exchange(m_shownState, state) != state;
    m_storeLoaded = state == dsd_library::StoredRows::State::Whole;
    // A reading that failed takes nothing off the screen: the last rows stay, and nothing starts or goes by them.
    if (isUnreadable() && !m_rows.isEmpty()) {
        if (other_state) {
            Q_EMIT countChanged(); // `unreadable`
        }
        return;
    }
    const std::vector<dsd_library::Row>& stored = library.rows(dsd_library::Store::Systems);
    if (m_storeLoaded) {
        m_maybePlayed.clear();
    }
    if (std::equal(stored.begin(), stored.end(), m_rows.cbegin(), m_rows.cend(),
                   [](const dsd_library::Row& read, const Row& shown) { return same_record(shown.stored, read); })) {
        sharePlayedPaths(); // known from now on, or not any more
        if (other_state) {
            Q_EMIT countChanged(); // `unreadable`
        }
        return;
    }
    const QJsonArray objects = shared_objects(dsd_library::Store::Systems, stored);
    QList<Row> rows;
    rows.reserve(objects.size());
    for (std::size_t i = 0; i < stored.size(); ++i) {
        rows.append(sharedRow(std::make_shared<const dsd_library::Row>(stored[i]),
                              objects.at(static_cast<qsizetype>(i)).toObject()));
    }
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
    Q_EMIT sitesChanged();
    Q_EMIT countChanged();
}

void
SavedSystemsModel::load() {
    QList<Row> rows;
    QSet<QString> seen;
    bool migrated = false;
    JsonStoreLoad status = JsonStoreLoad::Unreadable;
    const QJsonArray array = json_store_load_array(QLatin1String(kStoreFileName), &status);
    m_storeLoaded = status != JsonStoreLoad::Unreadable;
    // auto, not QJsonValue: iterating a QJsonArray yields a QJsonValueConstRef
    // proxy, and binding that to a QJsonValue reference converts — copying every
    // element into a temporary the loop then reads through.
    for (const auto& value : array) {
        if (!value.isObject()) {
            continue;
        }
        const QVariantMap stored = value.toObject().toVariantMap();
        Row row = loadedRow(stored, &migrated);
        if (seen.contains(row.uid)) {
            row.uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
        }
        seen.insert(row.uid);
        migrated |= stored.value(QStringLiteral("uid")).toString() != row.uid;
        rows.append(row);
    }
    beginResetModel();
    m_rows = rows;
    endResetModel();
    if (migrated) {
        if (!save()) {
            LOG_WARN("Saved-system migration could not be persisted; identities may change on restart.\n");
        }
    }
    Q_EMIT sitesChanged();
    Q_EMIT countChanged();
}

bool
SavedSystemsModel::normalizeLoaded(Row& row) {
    if (row.rrSid > 0 && row.rrSiteId > 0) {
        return false;
    }
    // Outside a group, a site's avoid could never be lifted (the chooser that lifts it lists only a group's sites; a
    // lone RadioReference site keeps it, its "1 site" chooser opens), and its name and position are what older edits
    // left behind when they cleared only the ids. A place stays: a conventional multi-repeater row has one, no ids.
    constexpr double kCoordinateEpsilon = 1e-9;
    const bool orphan = row.avoidSite || !row.siteName.isEmpty() || row.hasSitePos || !row.rrSiteFreqsHz.isEmpty()
                        || std::abs(row.siteLat) > kCoordinateEpsilon || std::abs(row.siteLon) > kCoordinateEpsilon;
    row.avoidSite = false;
    row.rrSiteFreqsHz.clear();
    row.siteName.clear();
    row.siteLat = 0;
    row.siteLon = 0;
    row.hasSitePos = false;
    return orphan;
}

bool
SavedSystemsModel::save() {
    return saveRows(m_rows);
}

void
SavedSystemsModel::keepMaybePlayed() {
    const std::lock_guard<std::mutex> lock(m_sharedFilePaths->mutex);
    m_maybePlayed = m_sharedFilePaths->paths;
}

void
SavedSystemsModel::sharePlayedPathsToo(const QList<Row>& rows) const {
    const QStringList played = playedPaths(rows);
    const std::lock_guard<std::mutex> lock(m_sharedFilePaths->mutex);
    for (const QString& path : played) {
        if (!m_sharedFilePaths->paths.contains(path)) {
            m_sharedFilePaths->paths.append(path);
        }
    }
}

bool
SavedSystemsModel::saveRows(const QList<Row>& rows) {
    if (m_lists != nullptr) {
        LOG_ERROR("The saved systems that the programs share are not replaced as a whole. Nothing was saved.\n");
        return false;
    }
    m_lastSave = own_lists_refusal();
    if (!m_lastSave.isEmpty()) {
        return false;
    }
    QJsonArray array;
    for (const Row& row : rows) {
        array.append(storedForm(row));
    }
    // In the answer before the store names them, so that there is no moment in which only the store does.
    sharePlayedPathsToo(rows);
    if (!json_store_save_array(QLatin1String(kStoreFileName), array)) {
        return false; // they stay in it until a save works: this one may have been made all the same
    }
    QStringList played = playedPaths(rows);
    const std::lock_guard<std::mutex> lock(m_sharedFilePaths->mutex);
    m_sharedFilePaths->paths = std::move(played);
    return true;
}

QJsonObject
SavedSystemsModel::storedForm(const Row& row) const {
    auto stored = mapFromRow(row);
    stored.insert(QStringLiteral("encKeyValue"), row.encKeyValue);
    return QJsonObject::fromVariantMap(stored);
}

} // namespace dsd_qt
