// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "listen_pins.h"

#include <QAbstractItemModel>
#include <QDebug>
#include <QLatin1Char>
#include <QLatin1String>
#include <QMap>
#include <QSet>
#include <QVariant>
#include <QtGlobal>
#include <algorithm>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <iterator>
#include <utility>
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "site_groups.h"

namespace dsd_qt {

namespace {
const QLatin1String kSystem("system");
const QLatin1String kSite("site");
const QLatin1String kScan("scan");
const QLatin1String kSearch("search");
const QLatin1String kExplore("explore");

QString
pin_key(const QString& kind, const QString& uid) {
    return kind + QLatin1Char(':') + uid;
}

QVariantMap
stored_pin(const QString& kind, const QString& uid) {
    return {{QStringLiteral("kind"), kind}, {QStringLiteral("uid"), uid}};
}

/* Signal search and Explore are one of each: their pins carry no UID. */
bool
is_singleton(const QString& kind) {
    return kind == kSearch || kind == kExplore;
}

/* The UID of a site of @p row's group outside @p removed, or empty when every one is going. */
QString
remaining_sibling(const SavedSystemsModel& systems, int row, const QSet<int>& removed) {
    const QVariantList siblings = systems.siblingRows(row);
    const auto heir = std::find_if(siblings.cbegin(), siblings.cend(),
                                   [&removed](const QVariant& sibling) { return !removed.contains(sibling.toInt()); });
    return heir != siblings.cend() ? systems.get(heir->toInt()).value(QStringLiteral("uid")).toString() : QString();
}

/* The UID of the first site of group @p key, the one its Home card stands on, or empty when none is. */
QString
group_lead(const SavedSystemsModel& systems, const QString& key) {
    for (int row = 0; row < systems.count(); ++row) {
        if (systems.groupKey(row) == key) {
            return systems.data(systems.index(row), SavedSystemsModel::UidRole).toString();
        }
    }
    return QString();
}

QVariantMap
named(const QString& label, const QString& accessibleName) {
    return {{QStringLiteral("label"), label},
            {QStringLiteral("accessibleName"), accessibleName},
            {QStringLiteral("found"), true}};
}
} // namespace

QString
ListenPins::text(Text id, const QString& label, const QString& detail) {
    switch (id) {
        case Text::FullRefusal: return tr("Pinned is full (%1). Unpin one first.").arg(kCap);
        case Text::NotFoundRefusal: return tr("Not found. It may have been removed.");
        case Text::SiteLabel: return tr("%1 · %2").arg(label, detail);
        case Text::SearchLabel: return tr("Signal search");
        case Text::ExploreLabel: return tr("Explore");
        case Text::StartName: return tr("Start %1").arg(label);
        case Text::ChooseSiteName: return tr("Choose a site of %1").arg(label);
        case Text::StartScanListName: return tr("Start scan list %1").arg(label);
        case Text::OpenSearchName: return tr("Open Signal search");
        case Text::StartExploreName: return tr("Start Explore");
        case Text::SetUpExploreName: return tr("Set up Explore");
    }
    return QString();
}

QString
ListenPins::actionText(bool pinned) {
    return pinned ? tr("Unpin from Listen") : tr("Pin to Listen");
}

QString
ListenPins::actionName(bool pinned, const QString& label) {
    return pinned ? tr("Unpin %1 from Listen").arg(label) : tr("Pin %1 to Listen").arg(label);
}

ListenPins::ListenPins(AppPrefs* prefs, SavedSystemsModel* systems, ScanListsModel* lists, QObject* parent)
    : QObject(parent), m_prefs(prefs), m_systems(systems), m_lists(lists) {
    if (m_prefs != nullptr) {
        connect(m_prefs, &AppPrefs::pinnedChanged, this, [this]() { refresh(false); });
        // Explore's pin says whether a tap starts it or asks for its radio first (issue #924: or its frequency).
        connect(m_prefs, &AppPrefs::exploreChanged, this, [this]() { refresh(false); });
        connect(m_prefs, &AppPrefs::appReceiverChanged, this, [this]() { refresh(false); });
    }
    for (QAbstractItemModel* model :
         {static_cast<QAbstractItemModel*>(systems), static_cast<QAbstractItemModel*>(lists)}) {
        if (model == nullptr) {
            continue;
        }
        connect(model, &QAbstractItemModel::modelReset, this, [this]() { refresh(true); });
        connect(model, &QAbstractItemModel::dataChanged, this, [this]() { modelChanged(); });
        connect(model, &QAbstractItemModel::rowsInserted, this, [this]() { refresh(true); });
        connect(model, &QAbstractItemModel::rowsRemoved, this, [this]() { rowsRemoved(); });
    }
    /* Both models signal rowsAboutToBeRemoved only for a removal they have saved, so a pin is pruned only when its
       target will not come back; a store that loads empty prunes nothing. What stays is worked out while the rows are
       still there and stored once they are gone, so nothing this object signals lands inside the removal. */
    if (m_systems != nullptr) {
        connect(m_systems, &SavedSystemsModel::sitesChanged, this, [this]() { modelChanged(); });
        connect(m_systems, &QAbstractItemModel::rowsAboutToBeRemoved, this,
                [this](const QModelIndex&, int first, int last) {
                    m_pendingMoves.clear();
                    holdPrune(withoutSystems(first, last, &m_pendingMoves));
                });
    }
    if (m_lists != nullptr) {
        connect(m_lists, &QAbstractItemModel::rowsAboutToBeRemoved, this,
                [this](const QModelIndex&, int first, int last) {
                    m_pendingMoves.clear();
                    holdPrune(withoutLists(first, last, &m_pendingMoves));
                });
    }
    refresh(false);
}

ListenPins::~ListenPins() = default;

QVariantList
ListenPins::entries() const {
    return m_entries;
}

int
ListenPins::count() const {
    return static_cast<int>(m_entries.size());
}

bool
ListenPins::full() const {
    return storedCount() >= kCap;
}

/* How many pins there are: in the library with those that are not shown, which take a place all the same. */
int
ListenPins::storedCount() const {
    return m_prefs != nullptr && m_prefs->sharesLists() ? m_prefs->storedPins() : count();
}

void
ListenPins::refresh(bool topology) {
    // Before anything is resolved: the store it writes signals pinnedChanged at once, and the refresh that runs inside
    // it and this one both read the store without the repeat, so no entries with it are ever published.
    dropRepeatedSystems();
    QVariantList next;
    if (m_prefs != nullptr) {
        for (const QVariant& stored : counted()) {
            next.append(resolve(stored.toMap()));
        }
    }
    const int oldCount = count();
    const bool changed = next != m_entries;
    if (changed) {
        m_entries = next;
        Q_EMIT entriesChanged();
    }
    if (count() != oldCount) {
        Q_EMIT countChanged();
    }
    if (full() != m_wasFull) {
        m_wasFull = full();
        Q_EMIT fullChanged();
    }
    if (changed || topology) {
        ++m_revision;
        Q_EMIT revisionChanged();
    }
    rememberGroups();
}

/* A card has one system pin: of several whose rows are on one card the first counts, where it is. Groups that merge
   (one system's sites on two receivers, once two cards) leave such a repeat, as can a restored store. Site pins, pins
   of rows in no group and pins whose target is missing stay. */
QVariantList
ListenPins::withoutRepeats(const QVariantList& pins) const {
    QVariantList kept;
    QSet<QString> cards;
    for (const QVariant& value : pins) {
        const QVariantMap stored = value.toMap();
        const int row = m_systems != nullptr && stored.value(QStringLiteral("kind")).toString() == kSystem
                            ? m_systems->rowForUid(stored.value(QStringLiteral("uid")).toString())
                            : -1;
        const QString card = row >= 0 ? m_systems->groupKey(row) : QString();
        if (!card.isEmpty() && cards.contains(card)) {
            continue;
        }
        if (!card.isEmpty()) {
            cards.insert(card);
        }
        kept.append(value);
    }
    return kept;
}

/* The pins that count. In the library a repeat stays stored, whatever the user pins: the groups on the screen can be
   older than the pins, and another program may have made the repeat's card its own. */
QVariantList
ListenPins::counted() const {
    return withoutRepeats(m_prefs->pinned());
}

/* A repeat goes from the store too, but not from the library's. */
void
ListenPins::dropRepeatedSystems() {
    if (m_prefs == nullptr || m_systems == nullptr || m_prefs->sharesLists()) {
        return;
    }
    const QVariantList pins = m_prefs->pinned();
    const QVariantList kept = withoutRepeats(pins);
    if (kept.size() != pins.size()) {
        store(kept);
    }
}

/* Each saved row's group as this refresh saw it, so the next change can tell a row that left its group. */
void
ListenPins::rememberGroups() {
    m_groupOf.clear();
    for (int row = 0; m_systems != nullptr && row < m_systems->count(); ++row) {
        m_groupOf.insert(m_systems->data(m_systems->index(row), SavedSystemsModel::UidRole).toString(),
                         m_systems->groupKey(row));
    }
}

void
ListenPins::modelChanged() {
    followLeavers();
    refresh(true);
}

/* A system pin is the system, not the row it names. When that row leaves its group (an edit of its frequency, decode
   flag or a CSV field, or the removal of a library file it names) and the group still has sites, the pin
   moves to the group's lead, as a removal moves it; with none left it stays with the row. Each change is followed as it
   lands, so several in one turn (startup's missing-file clears) move the pin one step at a time. */
void
ListenPins::followLeavers() {
    if (m_prefs == nullptr || m_systems == nullptr) {
        return;
    }
    QVariantList pins = m_prefs->pinned();
    Moves moves;
    bool moved = false;
    for (QVariant& value : pins) {
        QVariantMap stored = value.toMap();
        const QString uid = stored.value(QStringLiteral("uid")).toString();
        const QString was = m_groupOf.value(uid);
        const int row = m_systems->rowForUid(uid);
        if (stored.value(QStringLiteral("kind")).toString() != kSystem || was.isEmpty() || row < 0
            || m_systems->groupKey(row) == was) {
            continue;
        }
        const QString lead = group_lead(*m_systems, was);
        if (!lead.isEmpty()) {
            moves.insert(pin_key(kSystem, uid), lead);
            stored.insert(QStringLiteral("uid"), lead);
            value = stored;
            moved = true;
        }
    }
    if (moved) {
        store(pins, moves);
    }
}

QVariantMap
ListenPins::resolve(const QVariantMap& stored) {
    const QString kind = stored.value(QStringLiteral("kind")).toString();
    const QString uid = stored.value(QStringLiteral("uid")).toString();
    const QString key = pin_key(kind, uid);
    QVariantMap entry = resolveTarget(kind, uid);
    if (entry.isEmpty()) {
        entry = {{QStringLiteral("label"), m_lastLabels.value(key)},
                 {QStringLiteral("accessibleName"), QString()},
                 {QStringLiteral("found"), false}};
    } else {
        m_lastLabels.insert(key, entry.value(QStringLiteral("label")).toString());
    }
    entry.insert(QStringLiteral("key"), key);
    entry.insert(QStringLiteral("kind"), kind);
    entry.insert(QStringLiteral("uid"), uid);
    return entry;
}

/* The label and accessible name of what @p kind and @p uid name, or empty when it is not saved. */
QVariantMap
ListenPins::resolveTarget(const QString& kind, const QString& uid) const {
    return kind == kScan      ? resolveScan(uid)
           : kind == kSearch  ? named(text(Text::SearchLabel), text(Text::OpenSearchName))
           : kind == kExplore ? resolveExplore()
                              : resolveSaved(kind, uid);
}

/* A system is named as its Home card is, by its group's title (site_group_title() of the lead, the row the card stands
   on), and starts as that card does: the one site it can play, else the site chooser. A site is that same title, then
   its own site name (else its own name), with its receiver where its card holds that name twice
   (SavedSystemsModel::siteLabel()); a row with no site name whose own name is the title, and the only row of that name
   on its card, is the title alone. Empty when the row is not saved. */
QVariantMap
ListenPins::resolveSaved(const QString& kind, const QString& uid) const {
    const int row = m_systems != nullptr ? m_systems->rowForUid(uid) : -1;
    if (row < 0) {
        return {};
    }
    const QVariantList siblings = m_systems->siblingRows(row);
    const int lead = siblings.isEmpty() ? row : siblings.first().toInt();
    const QString title = site_group_title(m_systems->get(lead));
    if (kind == kSite) {
        // The site as its card's lists name it (its site name, else its own name, then what tells it apart). A row with
        // no site name whose own name is the title says it once, but only while that name is unique on its card (no
        // disambiguation): a shortened label of a copy could read as another site's full one ("Valley · USB").
        const QVariantMap site = m_systems->get(row);
        const bool titleOnly = site.value(QStringLiteral("siteName")).toString().isEmpty()
                               && site.value(QStringLiteral("name")).toString() == title
                               && m_systems->siteDisambiguation(uid).isEmpty();
        const QString label = titleOnly ? title : text(Text::SiteLabel, title, m_systems->siteLabel(uid));
        return named(label, text(Text::StartName, label));
    }
    const auto playable = std::count_if(siblings.cbegin(), siblings.cend(), [this](const QVariant& sibling) {
        return !m_systems->get(sibling.toInt()).value(QStringLiteral("avoidSite")).toBool();
    });
    const bool chooses = !siblings.isEmpty() && playable != 1;
    return named(title, text(chooses ? Text::ChooseSiteName : Text::StartName, title));
}

QVariantMap
ListenPins::resolveScan(const QString& uid) const {
    const int row = m_lists != nullptr ? m_lists->rowForUid(uid) : -1;
    if (row < 0) {
        return {};
    }
    const QString label = m_lists->get(row).value(QStringLiteral("name")).toString();
    return named(label, text(Text::StartScanListName, label));
}

QVariantMap
ListenPins::resolveExplore() const {
    // As Home's Explore card reads it (Main.qml exploreReady): a radio chosen means a tap starts, none means it opens
    // the setup. Issue #924 (R4#8): while an app receiver is set, which Explore starts on, a frequency remembered.
    const bool configured =
        m_prefs != nullptr
        && !(m_prefs->appReceiverSet() ? m_prefs->exploreFreqMhz() : m_prefs->exploreSourceType()).isEmpty();
    return named(text(Text::ExploreLabel), text(configured ? Text::StartExploreName : Text::SetUpExploreName));
}

bool
ListenPins::exists(const QString& kind, const QString& uid) const {
    if (is_singleton(kind)) {
        return true;
    }
    if (kind == kScan) {
        return m_lists != nullptr && m_lists->rowForUid(uid) >= 0;
    }
    return (kind == kSystem || kind == kSite) && m_systems != nullptr && m_systems->rowForUid(uid) >= 0;
}

/* The UIDs a system pin can name for the card of @p uid: the row's own and each of its group's. *standalone says the
   row is in no group, where its card is the site itself. */
QStringList
ListenPins::groupUids(const QString& uid, bool* standalone) const {
    const int row = m_systems != nullptr ? m_systems->rowForUid(uid) : -1;
    const QVariantList siblings = row >= 0 ? m_systems->siblingRows(row) : QVariantList();
    *standalone = siblings.isEmpty();
    QStringList uids{uid};
    for (const QVariant& sibling : siblings) {
        uids.append(m_systems->get(sibling.toInt()).value(QStringLiteral("uid")).toString());
    }
    return uids;
}

/* The positions in @p pins that isPinned() matches for @p kind and @p uid, by what each is read as: a stored id can be
   spelled otherwise. */
QList<int>
ListenPins::matching(const QVariantList& pins, const QString& kind, const QString& uid) const {
    bool standalone = false;
    const QStringList members = kind == kSystem ? groupUids(uid, &standalone) : QStringList();
    QList<int> hits;
    for (int i = 0; i < pins.size(); ++i) {
        const QVariantMap stored = AppPrefs::pinAsRead(pins.at(i));
        const QString pinKind = stored.value(QStringLiteral("kind")).toString();
        const QString pinUid = stored.value(QStringLiteral("uid")).toString();
        const bool hit = kind == kSystem ? (pinKind == kSystem && members.contains(pinUid))
                                               || (standalone && pinKind == kSite && pinUid == uid)
                                         : pinKind == kind && (is_singleton(kind) || pinUid == uid);
        if (hit) {
            hits.append(i);
        }
    }
    return hits;
}

bool
ListenPins::isPinned(const QString& kind, const QString& uid) const {
    return !matching(m_entries, kind, uid).isEmpty();
}

QString
ListenPins::pin(const QString& kind, const QString& uid) {
    if (isPinned(kind, uid)) {
        return QString();
    }
    if (m_prefs == nullptr || !exists(kind, uid)) {
        return text(Text::NotFoundRefusal);
    }
    // Pins whose targets are missing count: they are never dropped behind the user's back.
    const QVariantList pins = counted();
    if (!m_prefs->sharesLists() && pins.size() >= kCap) {
        return text(Text::FullRefusal);
    }
    const QVariantMap added = stored_pin(kind, is_singleton(kind) ? QString() : uid);
    bool room = true;
    if (!m_prefs->sharesLists()) {
        if (!m_prefs->setPinned(pins + QVariantList{added})) {
            return m_prefs->lastSave().value(QStringLiteral("text")).toString();
        }
    } else if (!m_prefs->changePins([&](QVariantList* stored) {
                   if (!matching(*stored, kind, uid).isEmpty()) {
                       return; // an open save can have brought it, or the last one there was room for
                   }
                   room = stored->size() < kCap;
                   if (room) {
                       stored->append(added);
                   }
               })) {
        return m_prefs->lastSave().value(QStringLiteral("text")).toString();
    }
    if (!room) {
        const QString why = text(Text::FullRefusal);
        Q_EMIT pinRefused(why);
        return why;
    }
    // A UID the stored form cannot hold (a scan list's past its bound) is left out by the preference.
    return isPinned(kind, uid) ? QString() : text(Text::NotFoundRefusal);
}

void
ListenPins::unpin(const QString& kind, const QString& uid) {
    if (m_prefs == nullptr) {
        return;
    }
    const auto take_out = [&](QVariantList* pins) {
        const QList<int> hits = matching(*pins, kind, uid);
        for (auto it = hits.crbegin(); it != hits.crend(); ++it) {
            pins->removeAt(*it);
        }
    };
    if (m_prefs->sharesLists()) {
        (void)m_prefs->changePins(take_out);
        return;
    }
    QVariantList pins = counted();
    take_out(&pins);
    store(pins);
}

void
ListenPins::unpinKey(const QString& key) {
    if (m_prefs == nullptr) {
        return;
    }
    if (m_prefs->sharesLists()) {
        // With those of its card that are not shown, or one of them would be there then.
        for (const QVariant& value : std::as_const(m_entries)) {
            const QVariantMap entry = value.toMap();
            if (entry.value(QStringLiteral("key")).toString() == key) {
                unpin(entry.value(QStringLiteral("kind")).toString(), entry.value(QStringLiteral("uid")).toString());
                return;
            }
        }
        return;
    }
    QVariantList kept;
    for (const QVariant& value : counted()) {
        const QVariantMap stored = value.toMap();
        if (pin_key(stored.value(QStringLiteral("kind")).toString(), stored.value(QStringLiteral("uid")).toString())
            != key) {
            kept.append(stored);
        }
    }
    store(kept);
}

QVariantMap
ListenPins::action(const QString& kind, const QString& uid) const {
    const bool pinned = isPinned(kind, uid);
    const bool enabled = pinned || !full();
    const QString label = resolveTarget(kind, uid).value(QStringLiteral("label")).toString();
    const QString shown = actionText(pinned);
    return {{QStringLiteral("pinned"), pinned},
            {QStringLiteral("text"), shown},
            {QStringLiteral("accessibleName"), label.isEmpty() ? shown : actionName(pinned, label)},
            {QStringLiteral("enabled"), enabled},
            {QStringLiteral("description"), enabled ? QString() : text(Text::FullRefusal)}};
}

/* The pins once rows @p first to @p last of the saved systems are gone. A site's pin goes with its row; a system's
   moves to a site of its group that stays, so the card stays pinned, else it goes. */
QVariantList
ListenPins::withoutSystems(int first, int last, Moves* moves) const {
    if (m_prefs == nullptr || m_systems == nullptr) {
        return {};
    }
    QSet<int> removed;
    for (int row = first; row <= last; ++row) {
        removed.insert(row);
    }
    QVariantList kept;
    for (const QVariant& value : m_prefs->pinned()) {
        QVariantMap stored = value.toMap();
        const QString kind = stored.value(QStringLiteral("kind")).toString();
        const int row = kind == kSystem || kind == kSite
                            ? m_systems->rowForUid(stored.value(QStringLiteral("uid")).toString())
                            : -1;
        if (!removed.contains(row)) {
            kept.append(stored);
            continue;
        }
        const QString heir = kind == kSystem ? remaining_sibling(*m_systems, row, removed) : QString();
        moves->insert(pin_key(kind, stored.value(QStringLiteral("uid")).toString()), heir);
        if (!heir.isEmpty()) {
            stored.insert(QStringLiteral("uid"), heir);
            kept.append(stored);
        }
    }
    // A pin moved onto a site its group already had pinned is a repeat, which the preference keeps once.
    return kept;
}

/* The pins once rows @p first to @p last of the scan lists are gone. */
QVariantList
ListenPins::withoutLists(int first, int last, Moves* moves) const {
    if (m_prefs == nullptr || m_lists == nullptr) {
        return {};
    }
    QSet<QString> removed;
    for (int row = first; row <= last; ++row) {
        removed.insert(m_lists->get(row).value(QStringLiteral("uid")).toString());
    }
    QVariantList kept;
    for (const QVariant& value : m_prefs->pinned()) {
        const QVariantMap stored = value.toMap();
        if (stored.value(QStringLiteral("kind")).toString() != kScan
            || !removed.contains(stored.value(QStringLiteral("uid")).toString())) {
            kept.append(stored);
        } else {
            moves->insert(pin_key(kScan, stored.value(QStringLiteral("uid")).toString()), QString());
        }
    }
    return kept;
}

void
ListenPins::holdPrune(const QVariantList& kept) {
    m_pendingPins = kept;
    m_prunePending = m_prefs != nullptr;
}

void
ListenPins::rowsRemoved() {
    if (m_prunePending) {
        m_prunePending = false;
        store(m_pendingPins, m_pendingMoves);
    }
    modelChanged();
}

/* Through the live preference, so its pinnedChanged reaches refresh() and every view; unchanged pins write nothing. In the
   library only those in @p moves are others then, by their keys: each names what its value is, or is taken out. All other
   entries stay as they are stored. */
void
ListenPins::store(const QVariantList& pins, const Moves& moves) {
    if (!m_prefs->sharesLists()) {
        m_prefs->setPinned(pins);
        return;
    }
    (void)m_prefs->changePins([&moves](QVariantList* stored) {
        for (qsizetype i = stored->size() - 1; i >= 0; --i) {
            QVariantMap one = stored->at(i).toMap();
            const QVariantMap read = AppPrefs::pinAsRead(one);
            const auto move = moves.constFind(
                pin_key(read.value(QStringLiteral("kind")).toString(), read.value(QStringLiteral("uid")).toString()));
            if (move == moves.cend()) {
                continue;
            }
            if (move->isEmpty()) {
                stored->removeAt(i);
            } else {
                one.insert(QStringLiteral("uid"), *move);
                (*stored)[i] = one;
            }
        }
    });
}

} // namespace dsd_qt
