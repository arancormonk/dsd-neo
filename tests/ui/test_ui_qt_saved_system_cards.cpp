// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief SavedSystemCards: Listen's saved-system cards over the real SavedSystemsModel and AppPrefs.
 *
 * One card per site group (system and receiver), the display row Play starts, the group's last listened and key
 * state, every order and its sections, search (folded text, AND terms, frequencies in MHz and kHz), and the signals a
 * rebuild sends: moves rather than resets without a screen reader, positional rows with one (renamed in place, held
 * past the end, never reset, moved or removed), held background reorders, and one coalesced rebuild per turn.
 *
 * The card's last-heard time, frequency and key-configured flag used to be read in HomeScreen.qml's bindings, which read the lead row (`card.lastHeard`, `card.freqMhz`) and
 * only `encKeyType`/`keyCsvPath`. Each of those cases first reads what that binding read from the same rows, to show
 * the old value, then asserts the card's.
 */

#include <QAbstractItemModel>
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtEnvironmentVariables>
#include <QtGlobal>
#include <cmath>
#include <cstdio>
#include <memory>
#include <utility>

#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "decoder_host.h"
#include "dsd-neo/core/safe_api.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "listen_pins.h"
#include "realtime_clock.h"
#include "saved_system_cards.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "system_search_query.h"

using dsd_qt::AppPrefs;
using dsd_qt::ImportedFilesModel;
using dsd_qt::SavedSystemCards;
using dsd_qt::SavedSystemsModel;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok, int line) {
    if (!ok) {
        ++g_failures;
        DSD_FPRINTF(stderr, "FAIL (line %d): %s\n", line, what);
    }
}

#define check(what, condition) expect((what), !!(condition), __LINE__)

/* The host the library model needs; nothing here runs a decoder. */
class IdleHost : public dsd_qt::DecoderHost {
  public:
    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return QString();
    }

    bool
    start(const QStringList& argv) override {
        (void)argv;
        return false;
    }

    void
    stop() override {}
};

void
settle() {
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
}

QVariantMap
plain(const QString& name, const QString& freq) {
    return {{QStringLiteral("name"), name},
            {QStringLiteral("sourceType"), QStringLiteral("usb")},
            {QStringLiteral("freqMhz"), freq},
            {QStringLiteral("decodeFlag"), QStringLiteral("-ft")},
            {QStringLiteral("trunking"), true}};
}

/* A RadioReference site of system @p sid on the USB dongle, optionally with a position. */
QVariantMap
site(const QString& name, int sid, int siteId, const QString& freq, const QString& siteName = QString()) {
    QVariantMap row = plain(name, freq);
    row.insert(QStringLiteral("rrSid"), sid);
    row.insert(QStringLiteral("rrSiteId"), siteId);
    row.insert(QStringLiteral("siteName"), siteName);
    return row;
}

QVariantMap
positioned(QVariantMap row, double lat, double lon) {
    row.insert(QStringLiteral("siteLat"), lat);
    row.insert(QStringLiteral("siteLon"), lon);
    row.insert(QStringLiteral("hasSitePos"), true);
    return row;
}

QVariantMap
on_receiver(QVariantMap row, const QString& host) {
    row.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    row.insert(QStringLiteral("host"), host);
    row.insert(QStringLiteral("port"), 1234);
    return row;
}

QVariantMap
state(int stid, const QString& name) {
    return {{QStringLiteral("stid"), stid}, {QStringLiteral("name"), name}};
}

QVariantMap
county(int ctid, int stid, const QString& name) {
    return {{QStringLiteral("ctid"), ctid}, {QStringLiteral("stid"), stid}, {QStringLiteral("name"), name}};
}

QVariantMap
placed(QVariantMap row, const QVariantList& states, const QVariantList& counties) {
    row.insert(QStringLiteral("place"), QVariantMap{{QStringLiteral("states"), states},
                                                    {QStringLiteral("counties"), counties},
                                                    {QStringLiteral("candidateStates"), QVariantList()}});
    return row;
}

/* Fresh stores, the default order and no location fix; the cards over them. */
struct Fixture {
    AppPrefs prefs;
    std::unique_ptr<SavedSystemsModel> systems;
    std::unique_ptr<SavedSystemCards> cards;

    explicit Fixture(ImportedFilesModel* files = nullptr) {
        (void)dsd_qt::json_store_save_array(QStringLiteral("saved_systems.json"), QJsonArray());
        prefs.setSystemsSort(QStringLiteral("added"));
        prefs.setLocationFix(0, 0, 0);
        systems = std::make_unique<SavedSystemsModel>();
        cards = std::make_unique<SavedSystemCards>(systems.get(), &prefs, files);
    }

    void
    add(const QVariantList& rows) {
        if (systems->addAll(rows, QString()) < 0) {
            DSD_FPRINTF(stderr, "FAIL: could not add rows\n");
            ++g_failures;
        }
        settle();
    }

    QVariant
    at(int row, int role) const {
        return cards->data(cards->index(row), role);
    }

    /* @p role of each shown card (never a held row). */
    QStringList
    column(int role) const {
        QStringList values;
        for (int row = 0; row < cards->shownCount(); ++row) {
            values.append(at(row, role).toString());
        }
        return values;
    }

    int
    rowOfUid(int sourceRow) const {
        return cards->rowForKey(keyOf(sourceRow));
    }

    QString
    keyOf(int sourceRow) const {
        const QString group = systems->groupKey(sourceRow);
        return group.isEmpty() ? systems->get(sourceRow).value(QStringLiteral("uid")).toString() : group;
    }

    QString
    uidOf(int sourceRow) const {
        return systems->get(sourceRow).value(QStringLiteral("uid")).toString();
    }
};

/* The signals a model sent, and the key list a view that followed them holds. */
struct Recorder {
    SavedSystemCards& model;
    QList<QMetaObject::Connection> connections;
    QStringList mirror;
    QList<QList<int>> changedRoles;
    QList<int> changedRows;
    int moves = 0;
    int inserts = 0;
    int insertedRows = 0;
    int removes = 0;
    int resets = 0;
    bool singleMoves = true; // the mirror follows one-row moves, which is all the model sends

    QStringList
    keys() const {
        QStringList list;
        for (int row = 0; row < model.rowCount(); ++row) {
            list.append(model.data(model.index(row), SavedSystemCards::KeyRole).toString());
        }
        return list;
    }

    explicit Recorder(SavedSystemCards& cards) : model(cards), mirror(keys()) {
        connections.append(
            QObject::connect(&model, &QAbstractItemModel::rowsMoved, &model,
                             [this](const QModelIndex&, int start, int end, const QModelIndex&, int row) {
                                 ++moves;
                                 singleMoves = singleMoves && start == end;
                                 mirror.move(start, row > start ? row - 1 : row);
                             }));
        connections.append(QObject::connect(
            &model, &QAbstractItemModel::rowsInserted, &model, [this](const QModelIndex&, int first, int last) {
                ++inserts;
                insertedRows += last - first + 1;
                for (int i = first; i <= last; ++i) {
                    mirror.insert(i, model.data(model.index(i), SavedSystemCards::KeyRole).toString());
                }
            }));
        connections.append(QObject::connect(&model, &QAbstractItemModel::rowsRemoved, &model,
                                            [this](const QModelIndex&, int first, int last) {
                                                ++removes;
                                                mirror.remove(first, last - first + 1);
                                            }));
        connections.append(QObject::connect(&model, &QAbstractItemModel::modelReset, &model, [this]() {
            ++resets;
            mirror = keys();
        }));
        connections.append(QObject::connect(
            &model, &QAbstractItemModel::dataChanged, &model,
            [this](const QModelIndex& from, const QModelIndex& to, const QList<int>& roles) {
                for (int row = from.row(); row <= to.row(); ++row) {
                    changedRows.append(row);
                    changedRoles.append(roles);
                    // A positional row (screen reader) shows another card: a view renames it.
                    if ((roles.isEmpty() || roles.contains(SavedSystemCards::KeyRole)) && row < mirror.size()) {
                        mirror[row] = model.data(model.index(row), SavedSystemCards::KeyRole).toString();
                    }
                }
            }));
    }

    ~Recorder() {
        for (const QMetaObject::Connection& connection : connections) {
            QObject::disconnect(connection);
        }
    }

    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool
    followed() const {
        return singleMoves && mirror == keys();
    }

    /* Nothing but renames in place: no row made, moved, removed or reset. */
    bool
    inPlace() const {
        return moves == 0 && inserts == 0 && removes == 0 && resets == 0;
    }

    void
    clear() {
        moves = inserts = insertedRows = removes = resets = 0;
        changedRoles.clear();
        changedRows.clear();
    }
};

void
test_one_card_per_group() {
    Fixture f;
    f.add(
        {site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
         site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"), QStringLiteral("South")),
         on_receiver(site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
                     QStringLiteral("10.0.0.2")),
         on_receiver(site(QStringLiteral("Metro — East"), 100, 3, QStringLiteral("853.0125"), QStringLiteral("East")),
                     QStringLiteral("10.0.0.2")),
         plain(QStringLiteral("Marine 16"), QStringLiteral("156.8"))});
    check("a system's sites on two receivers are one card, plus the ungrouped row", f.cards->rowCount() == 2);
    check("totalCount counts cards", f.cards->totalCount() == 2 && f.cards->shownCount() == 2);
    check("each group card counts its sites",
          f.column(SavedSystemCards::SiteCountRole) == QStringList({QStringLiteral("4"), QStringLiteral("0")}));
    check("a group's key is its site group key", f.at(0, SavedSystemCards::KeyRole) == f.systems->groupKey(0)
                                                     && f.systems->groupKey(2) == f.systems->groupKey(0));
    check("an ungrouped row's key is its uid", f.at(1, SavedSystemCards::KeyRole) == f.uidOf(4));
    check("the lead is the group's lowest row", f.at(0, SavedSystemCards::LeadUidRole) == f.uidOf(0));
    check("rowForKey finds a shown card", f.cards->rowForKey(f.systems->groupKey(2)) == 0);
    check("rowForKey answers -1 for no card", f.cards->rowForKey(QStringLiteral("nothing")) == -1);
    check("an ungrouped row plays itself", f.at(1, SavedSystemCards::PlayUidRole) == f.uidOf(4));
    check("each card counts the receivers its sites are saved on",
          f.column(SavedSystemCards::ReceiverCountRole) == QStringList({QStringLiteral("2"), QStringLiteral("1")}));
    check("a group with two playable sites plays none directly",
          f.at(0, SavedSystemCards::PlayUidRole).toString().isEmpty());
}

/* HomeScreen's card read `lastHeard` from its delegate's row, the lead, so listening on any other site of the
   group never moved "Last listened". */
void
test_b1_group_last_heard() {
    Fixture f;
    f.add({site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
           site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"), QStringLiteral("South"))});
    f.systems->touch(1);
    settle();
    const qint64 heard = f.systems->get(1).value(QStringLiteral("lastHeard")).toLongLong();
    const qint64 homeShowed = f.systems->data(f.systems->index(0), SavedSystemsModel::LastHeardRole).toLongLong();
    DSD_FPRINTF(stderr, "HomeScreen's card read the lead's lastHeard=%lld; the site listened has %lld\n",
                static_cast<long long>(homeShowed), static_cast<long long>(heard));
    check("the old binding read the lead's never-listened stamp", homeShowed == 0 && heard > 0);
    check("the card's lastHeard is the group's latest", f.at(0, SavedSystemCards::LastHeardRole).toLongLong() == heard);
}

/* With the lead avoided, Play started the other site while the card still printed the lead's frequency. */
void
test_b2_display_row() {
    Fixture f;
    f.add({site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
           site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.5000"), QStringLiteral("South"))});
    check("avoid the lead", f.systems->setAvoidSite(0, true));
    settle();
    const QString homeShowed = f.systems->get(0).value(QStringLiteral("freqMhz")).toString();
    DSD_FPRINTF(stderr, "HomeScreen's card printed the lead's freqMhz=%s; Play starts the site at 852.5000\n",
                qPrintable(homeShowed));
    check("the old binding read the avoided lead's frequency", homeShowed == QStringLiteral("851.0125"));
    check("the card's frequency is the site Play starts",
          f.at(0, SavedSystemCards::FreqMhzRole).toString() == QStringLiteral("852.5000"));
    check("Play starts that site", f.at(0, SavedSystemCards::PlayUidRole) == f.uidOf(1));
    check("the card's name is that site's", f.at(0, SavedSystemCards::NameRole) == QStringLiteral("Metro — South"));
    check("the lead is still the lead", f.at(0, SavedSystemCards::LeadUidRole) == f.uidOf(0));
    check("the title stays the group's", f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Metro"));
    check("avoid both: no single site to play", f.systems->setAvoidSite(1, true));
    settle();
    check("with no playable site the card shows the lead",
          f.at(0, SavedSystemCards::PlayUidRole).toString().isEmpty()
              && f.at(0, SavedSystemCards::FreqMhzRole) == QStringLiteral("851.0125"));
}

/* Picking a decryption profile clears encKeyType and keyCsvPath, which were all HomeScreen checked. */
void
test_b13_profile_key_configured() {
    Fixture f;
    QVariantMap profile = plain(QStringLiteral("Profile"), QStringLiteral("851.0"));
    profile.insert(QStringLiteral("decryptionProfileUid"), QStringLiteral("8e0f1f0a-5d7e-4d2a-9b3c-6f1e2d3c4b5a"));
    QVariantMap keyFile = plain(QStringLiteral("Key file"), QStringLiteral("852.0"));
    keyFile.insert(QStringLiteral("keyCsvPath"), QStringLiteral("/tmp/keys.csv"));
    f.add({profile, keyFile, plain(QStringLiteral("None"), QStringLiteral("853.0"))});
    const QVariantMap stored = f.systems->get(0);
    const bool homeShowed = !stored.value(QStringLiteral("encKeyType")).toString().isEmpty()
                            || !stored.value(QStringLiteral("keyCsvPath")).toString().isEmpty();
    DSD_FPRINTF(stderr, "HomeScreen's key check for a profile-only row read %s\n", homeShowed ? "true" : "false");
    check("the old binding missed the profile", !homeShowed);
    check("a profile-only system has a key configured", f.at(0, SavedSystemCards::KeyConfiguredRole).toBool());
    check("a key file is a key configured", f.at(1, SavedSystemCards::KeyConfiguredRole).toBool());
    check("no key, no profile: none configured", !f.at(2, SavedSystemCards::KeyConfiguredRole).toBool());
}

void
test_titles_and_pins() {
    Fixture f;
    dsd_qt::ScanListsModel lists;
    f.prefs.setPinned({});
    dsd_qt::ListenPins pins(&f.prefs, f.systems.get(), &lists);
    f.add({site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
           site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"), QStringLiteral("South")),
           site(QStringLiteral("Custom name"), 200, 1, QStringLiteral("855.0"), QStringLiteral("Hill")),
           plain(QStringLiteral("Marine 16"), QStringLiteral("156.8"))});
    check("a generated name loses its site", f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Metro"));
    check("a custom name stays", f.at(1, SavedSystemCards::TitleRole) == QStringLiteral("Custom name"));
    check("an ungrouped row is its name", f.at(2, SavedSystemCards::TitleRole) == QStringLiteral("Marine 16"));
    check("pin the group", pins.pin(QStringLiteral("system"), f.uidOf(0)).isEmpty());
    const QString pinLabel = pins.entries().value(0).toMap().value(QStringLiteral("label")).toString();
    check("the card and its pin name the group alike", pinLabel == f.at(0, SavedSystemCards::TitleRole).toString());
    f.prefs.setPinned({});
}

void
test_orders() {
    Fixture f;
    f.add({plain(QStringLiteral("Site 10"), QStringLiteral("851.0")),
           site(QStringLiteral("Alpha — North"), 100, 1, QStringLiteral("852.0"), QStringLiteral("North")),
           plain(QStringLiteral("Same"), QStringLiteral("853.0")),
           plain(QStringLiteral("Site 2"), QStringLiteral("854.0")),
           plain(QStringLiteral("Same"), QStringLiteral("855.0")),
           site(QStringLiteral("Alpha — South"), 100, 2, QStringLiteral("856.0"), QStringLiteral("South"))});
    const QString sameA = f.uidOf(2);
    const QString sameB = f.uidOf(4);
    const QStringList sames = sameA < sameB ? QStringList({sameA, sameB}) : QStringList({sameB, sameA});
    check("order added is the lowest row",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Site 10"), QStringLiteral("Alpha"), QStringLiteral("Same"),
                              QStringLiteral("Site 2"), QStringLiteral("Same")}));
    check("effectiveSort follows", f.cards->effectiveSort() == QStringLiteral("added"));

    f.prefs.setSystemsSort(QStringLiteral("name"));
    settle();
    check("name order is natural, ties by key",
          f.column(SavedSystemCards::TitleRole)
                  == QStringList({QStringLiteral("Alpha"), QStringLiteral("Same"), QStringLiteral("Same"),
                                  QStringLiteral("Site 2"), QStringLiteral("Site 10")})
              && f.at(1, SavedSystemCards::KeyRole) == sames.at(0)
              && f.at(2, SavedSystemCards::KeyRole) == sames.at(1));
    check("sortId mirrors the pref", f.cards->sortId() == QStringLiteral("name"));
    check("no sections outside place and nearest", f.column(SavedSystemCards::SectionRole).join(QString()).isEmpty());

    check("listen to Site 2", f.systems->update(3, {{QStringLiteral("lastHeard"), 2000}}));
    check("listen to Alpha's south site", f.systems->update(5, {{QStringLiteral("lastHeard"), 3000}}));
    f.prefs.setSystemsSort(QStringLiteral("recent"));
    settle();
    check("last listened first, never listened after by name",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Alpha"), QStringLiteral("Site 2"), QStringLiteral("Same"),
                              QStringLiteral("Same"), QStringLiteral("Site 10")}));
}

void
test_place_sections() {
    Fixture f;
    const QVariantMap iowa = state(19, QStringLiteral("Iowa"));
    const QVariantMap illinois = state(17, QStringLiteral("Illinois"));
    f.add({placed(plain(QStringLiteral("Johnson County"), QStringLiteral("851.0")), {iowa},
                  {county(1, 19, QStringLiteral("Johnson"))}),
           placed(plain(QStringLiteral("Statewide"), QStringLiteral("852.0")), {iowa, illinois}, {}),
           placed(plain(QStringLiteral("Two counties"), QStringLiteral("853.0")), {iowa},
                  {county(1, 19, QStringLiteral("Johnson")), county(2, 19, QStringLiteral("Linn"))}),
           plain(QStringLiteral("Nowhere"), QStringLiteral("854.0")),
           placed(plain(QStringLiteral("Black Hawk County"), QStringLiteral("855.0")), {iowa},
                  {county(3, 19, QStringLiteral("Black Hawk"))}),
           placed(plain(QStringLiteral("Iowa only"), QStringLiteral("856.0")), {iowa}, {}),
           placed(plain(QStringLiteral("Cook County"), QStringLiteral("857.0")), {illinois},
                  {county(4, 17, QStringLiteral("Cook"))}),
           placed(plain(QStringLiteral("Unnamed"), QStringLiteral("858.0")), {QVariantMap{{QStringLiteral("stid"), 5}}},
                  {})});
    f.prefs.setSystemsSort(QStringLiteral("place"));
    settle();
    check("state sections by name, then several states, then no place; one county by county, then several, then none",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Cook County"), QStringLiteral("Black Hawk County"),
                              QStringLiteral("Johnson County"), QStringLiteral("Two counties"),
                              QStringLiteral("Iowa only"), QStringLiteral("Statewide"), QStringLiteral("Nowhere"),
                              QStringLiteral("Unnamed")}));
    check("section names",
          f.column(SavedSystemCards::SectionRole)
              == QStringList({QStringLiteral("Illinois"), QStringLiteral("Iowa"), QStringLiteral("Iowa"),
                              QStringLiteral("Iowa"), QStringLiteral("Iowa"), QStringLiteral("Several states"),
                              QStringLiteral("No place"), QStringLiteral("No place")}));
    check("a section starts on its first card",
          f.column(SavedSystemCards::SectionStartRole)
              == QStringList({QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("false"),
                              QStringLiteral("false"), QStringLiteral("false"), QStringLiteral("true"),
                              QStringLiteral("true"), QStringLiteral("false")}));
    check("place labels",
          f.column(SavedSystemCards::PlaceLabelRole)
              == QStringList({QStringLiteral("Cook, Illinois"), QStringLiteral("Black Hawk, Iowa"),
                              QStringLiteral("Johnson, Iowa"), QStringLiteral("Iowa · 2 counties"),
                              QStringLiteral("Iowa"), QStringLiteral("Illinois, Iowa"), QString(), QString()}));
    check("a place links the card to RadioReference",
          f.at(0, SavedSystemCards::RrLinkedRole).toBool() && !f.at(6, SavedSystemCards::RrLinkedRole).toBool());
}

void
set_fix(AppPrefs& prefs, double lat, double lon) {
    prefs.setLocationFix(lat, lon, dsd_qt::realtimeMSecsSinceEpoch(), 10);
}

void
test_nearest() {
    Fixture f;
    f.add(
        {plain(QStringLiteral("No position"), QStringLiteral("851.0")),
         positioned(site(QStringLiteral("Far — A"), 300, 1, QStringLiteral("852.0"), QStringLiteral("A")), 44.0, -93.6),
         positioned(site(QStringLiteral("Near — Avoided"), 100, 1, QStringLiteral("853.0"), QStringLiteral("Avoided")),
                    41.6, -93.6),
         positioned(site(QStringLiteral("Near — Open"), 100, 2, QStringLiteral("854.0"), QStringLiteral("Open")), 42.0,
                    -93.6),
         positioned(site(QStringLiteral("Shut — A"), 200, 1, QStringLiteral("855.0"), QStringLiteral("A")), 41.6,
                    -93.6)});
    check("avoid Near's closer site", f.systems->setAvoidSite(2, true));
    check("avoid Shut's only site", f.systems->setAvoidSite(4, true));
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    check("desktop: nearest applies as name",
          f.cards->effectiveSort() == QStringLiteral("name") && f.cards->sortId() == QStringLiteral("nearest"));
    check("desktop: the pref is kept", f.prefs.systemsSort() == QStringLiteral("nearest"));
    f.cards->setLocationSupported(true);
    settle();
    check("no fix: still name", f.cards->effectiveSort() == QStringLiteral("name")
                                    && f.column(SavedSystemCards::DistanceStateRole).join(QString()).isEmpty());
    set_fix(f.prefs, 41.6, -93.6);
    settle();
    check("a fix: nearest applies", f.cards->effectiveSort() == QStringLiteral("nearest"));
    check("by the nearest site not avoided, then all avoided, then no coordinates",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Near"), QStringLiteral("Far"), QStringLiteral("Shut"),
                              QStringLiteral("No position")}));
    check("distance states", f.column(SavedSystemCards::DistanceStateRole)
                                 == QStringList({QStringLiteral("positioned"), QStringLiteral("positioned"),
                                                 QStringLiteral("allAvoided"), QStringLiteral("noCoordinates")}));
    check("sections", f.column(SavedSystemCards::SectionRole)
                          == QStringList({QString(), QString(), QStringLiteral("All sites avoided"),
                                          QStringLiteral("No coordinates")}));
    const double nearKm = f.at(0, SavedSystemCards::DistanceKmRole).toDouble();
    check("Near is measured from its open site, about 44.5 km", std::fabs(nearKm - 44.48) < 0.5);
    check("no distance without a ranked site", f.at(3, SavedSystemCards::DistanceKmRole).toDouble() < 0);
    f.prefs.setLocationFix(0, 0, 0);
    settle();
    check("the fix gone: back to name, the pref kept",
          f.cards->effectiveSort() == QStringLiteral("name") && f.prefs.systemsSort() == QStringLiteral("nearest"));
}

/* Review focus 4: an edited site no longer ranks by its old tower or county. */
void
test_edited_row_unplaced() {
    Fixture f;
    const QVariantMap iowa = state(19, QStringLiteral("Iowa"));
    f.add({placed(positioned(site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"),
                                  QStringLiteral("North")),
                             41.6, -93.6),
                  {iowa}, {county(1, 19, QStringLiteral("Johnson"))}),
           placed(positioned(site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"),
                                  QStringLiteral("South")),
                             41.7, -93.6),
                  {iowa}, {county(1, 19, QStringLiteral("Johnson"))})});
    f.cards->setLocationSupported(true);
    set_fix(f.prefs, 41.6, -93.6);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    check("retune the south site", f.systems->update(1, {{QStringLiteral("freqMhz"), QStringLiteral("860.0")}}));
    settle();
    const int edited = f.rowOfUid(1);
    check("the edited row is a card of its own", f.cards->rowCount() == 2 && edited >= 0);
    check("nearest: no coordinates",
          f.at(edited, SavedSystemCards::DistanceStateRole) == QStringLiteral("noCoordinates")
              && f.at(edited, SavedSystemCards::SectionRole) == QStringLiteral("No coordinates"));
    f.prefs.setSystemsSort(QStringLiteral("place"));
    settle();
    const int placedRow = f.rowOfUid(1);
    check("place: no place", f.at(placedRow, SavedSystemCards::SectionRole) == QStringLiteral("No place")
                                 && f.at(placedRow, SavedSystemCards::PlaceLabelRole).toString().isEmpty());
}

void
test_search() {
    Fixture f;
    f.add({placed(site(QStringLiteral("Metro County — North Tower"), 100, 1, QStringLiteral("851.0125"),
                       QStringLiteral("North Tower")),
                  {state(19, QStringLiteral("Iowa"))}, {county(1, 19, QStringLiteral("Johnson"))}),
           plain(QStringLiteral("Valley"), QStringLiteral("460.0000")),
           plain(QStringLiteral("Site 851"), QStringLiteral("155.0")),
           plain(QStringLiteral("São Paulo"), QStringLiteral("162.55"))});
    QVariantMap tetra = plain(QStringLiteral("Harbour"), QStringLiteral("390.0"));
    tetra.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fT"));
    f.add({tetra});
    f.cards->setProtocolLabels({{QStringLiteral("-ft"), QStringLiteral("P25")},
                                {QStringLiteral("-fT"), QStringLiteral("TETRA")},
                                {QString(), QStringLiteral("Auto")}});
    const auto shown = [&f](const QString& query) {
        f.cards->setQuery(query);
        settle();
        return f.column(SavedSystemCards::TitleRole);
    };
    check("AND terms", shown(QStringLiteral("metro north")) == QStringList({QStringLiteral("Metro County")}));
    check("AND terms exclude", shown(QStringLiteral("metro valley")).isEmpty());
    check("accents fold", shown(QStringLiteral("SAO")) == QStringList({QStringLiteral("São Paulo")}));
    check("a word and a frequency with its unit",
          shown(QStringLiteral("County 851 MHz")) == QStringList({QStringLiteral("Metro County")}));
    check("a bare number: the frequency and the name",
          shown(QStringLiteral("851")) == QStringList({QStringLiteral("Metro County"), QStringLiteral("Site 851")}));
    check("a decimal frequency", shown(QStringLiteral("851.0125")) == QStringList({QStringLiteral("Metro County")}));
    check("a frequency prefix", shown(QStringLiteral("851.012")) == QStringList({QStringLiteral("Metro County")}));
    check("kHz", shown(QStringLiteral("460000 kHz")) == QStringList({QStringLiteral("Valley")}));
    check("a name with digits", shown(QStringLiteral("Site 851")) == QStringList({QStringLiteral("Site 851")}));
    check("county and state names",
          shown(QStringLiteral("johnson")) == QStringList({QStringLiteral("Metro County")})
              && shown(QStringLiteral("iowa")) == QStringList({QStringLiteral("Metro County")}));
    check("a site name", shown(QStringLiteral("tower")) == QStringList({QStringLiteral("Metro County")}));
    check("the protocol label", shown(QStringLiteral("tetra")) == QStringList({QStringLiteral("Harbour")}));
    check("punctuation reads as a blank",
          shown(QStringLiteral("county—north")) == QStringList({QStringLiteral("Metro County")}));
    shown(QStringLiteral("p25"));
    check("counts while filtered", f.cards->shownCount() == 4 && f.cards->totalCount() == 5);
    check("cleared, everything", shown(QString()).size() == 5 && f.cards->shownCount() == 5);
}

void
test_search_adapter() {
    using dsd_qt::system_search_matches;
    using dsd_qt::system_search_terms;
    check("unit tokens join their number", system_search_terms(QStringLiteral("County 851 MHz  460 khz x"))
                                               == QStringList({QStringLiteral("County"), QStringLiteral("851 MHz"),
                                                               QStringLiteral("460 khz"), QStringLiteral("x")}));
    const QStringList freqs{QStringLiteral("851.0125"), QStringLiteral("460.0000")};
    check("bare 3+ digits is MHz", system_search_matches(QStringLiteral("851"), freqs));
    check("two digits is not", !system_search_matches(QStringLiteral("85"), freqs));
    check("decimal", system_search_matches(QStringLiteral("851.0125"), freqs));
    check("kHz", system_search_matches(QStringLiteral("460000 kHz"), freqs)
                     && system_search_matches(QStringLiteral("851012.5kHz"), freqs)
                     && !system_search_matches(QStringLiteral("851013 kHz"), freqs));
    check("text is no frequency", !system_search_matches(QStringLiteral("Site"), freqs));
    check("Hz from text", dsd_qt::system_search_hz(QStringLiteral("851.0125")) == 851012500
                              && dsd_qt::system_search_hz(QStringLiteral("851")) == 851000000
                              && dsd_qt::system_search_hz(QString()) == 0);
}

/* A saved frequency the tuner reads (session_args_freq_valid) is searchable as the tuner reads it: a sign, an exponent
 * or digits past the Hz all tune 851.0125 MHz, so "851" and "851.0125" find them. */
void
test_search_stored_frequency_spellings() {
    Fixture f;
    f.add({plain(QStringLiteral("Signed"), QStringLiteral("+851.0125")),
           plain(QStringLiteral("Exponent"), QStringLiteral("8.510125e2")),
           plain(QStringLiteral("Past the Hz"), QStringLiteral("851.0125004")),
           plain(QStringLiteral("Other"), QStringLiteral("460.0"))});
    const QStringList all{QStringLiteral("Exponent"), QStringLiteral("Past the Hz"), QStringLiteral("Signed")};
    const auto shown = [&f](const QString& query) {
        f.cards->setQuery(query);
        settle();
        QStringList titles = f.column(SavedSystemCards::TitleRole);
        titles.sort();
        return titles;
    };
    check("stored spellings: whole MHz finds them", shown(QStringLiteral("851")) == all);
    check("stored spellings: the decimal finds them", shown(QStringLiteral("851.0125")) == all);
    for (const QString& freq :
         {QStringLiteral("+851.0125"), QStringLiteral("8.510125e2"), QStringLiteral("851.0125004")}) {
        if (dsd_qt::system_search_hz(freq) != 851012500) {
            DSD_FPRINTF(stderr, "stored spellings: %s reads as %lld Hz\n", qPrintable(freq),
                        static_cast<long long>(dsd_qt::system_search_hz(freq)));
        }
        check("stored spellings: the tuner's Hz", dsd_qt::system_search_hz(freq) == 851012500);
    }
    for (const QString& freq : {QStringLiteral(" 851 "), QStringLiteral("851.0125 MHz"), QStringLiteral("0"),
                                QStringLiteral("-851"), QStringLiteral("nan"), QStringLiteral("5000"), QString()}) {
        check("stored spellings: the tuner's reading, refusals included",
              dsd_qt::system_search_hz(freq) == static_cast<qint64>(dsd_qt::session_args_freq_hz(freq)));
    }
}

void
test_sort_signals() {
    Fixture f;
    QVariantList rows;
    for (int i = 0; i < 12; ++i) {
        rows.append(plain(QStringLiteral("System %1").arg(20 - i), QStringLiteral("851.%1").arg(i)));
    }
    f.add(rows);
    Recorder recorder(*f.cards);
    f.prefs.setSystemsSort(QStringLiteral("name"));
    settle();
    check("a sort change without a screen reader moves cards",
          recorder.moves > 0 && recorder.resets == 0 && recorder.inserts == 0 && recorder.removes == 0);
    check("a view following the moves ends in order", recorder.followed());
    check("the order is the name order", f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("System 9"));

    recorder.clear();
    f.cards->setScreenReaderActive(true);
    f.prefs.setSystemsSort(QStringLiteral("added"));
    settle();
    check("with a screen reader a sort change renames rows in place",
          recorder.inPlace() && recorder.changedRows.size() == 12);
    check("row by row to the order added",
          recorder.followed() && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("System 20"));

    recorder.clear();
    f.cards->setQuery(QStringLiteral("System 1"));
    settle();
    check("a filter with a screen reader holds the rows past its cards",
          recorder.inPlace() && recorder.followed() && f.cards->shownCount() == 10 && f.cards->rowCount() == 12
              && f.at(10, SavedSystemCards::HeldRole).toBool() && f.at(11, SavedSystemCards::HeldRole).toBool()
              && !f.at(9, SavedSystemCards::HeldRole).toBool());
    f.cards->setQuery(QString());
    settle();
    check("clearing it takes the held rows back, adding none",
          recorder.inPlace() && recorder.followed() && f.cards->shownCount() == 12 && f.cards->rowCount() == 12
              && !f.at(11, SavedSystemCards::HeldRole).toBool());
}

/* With a screen reader the rows are positional. A filter keeps the rows past its cards, held (each keeps the card
   it last showed and says it is held), and a longer list takes them back before a row is added; rows are added only
   past the most there ever were. rowForKey() never finds a held row. With the screen reader off the held rows go and
   the rows follow their cards again. */
void
test_positional_rows() {
    Fixture f;
    QVariantList rows;
    for (int i = 0; i < 6; ++i) {
        rows.append(plain(QStringLiteral("Unit %1").arg(i), QStringLiteral("851.%1").arg(i)));
    }
    f.add(rows);
    f.cards->setScreenReaderActive(true);
    Recorder recorder(*f.cards);
    f.cards->setQuery(QStringLiteral("Unit 4"));
    settle();
    check("positional: one card shown, five rows held",
          recorder.inPlace() && f.cards->shownCount() == 1 && f.cards->rowCount() == 6 && recorder.followed());
    check("positional: the first row shows the match", f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Unit 4")
                                                           && !f.at(0, SavedSystemCards::HeldRole).toBool());
    bool allHeld = true;
    for (int row = 1; row < 6; ++row) {
        allHeld = allHeld && f.at(row, SavedSystemCards::HeldRole).toBool();
    }
    check("positional: the rest are held", allHeld);
    check("positional: a held row keeps the card it showed",
          f.at(5, SavedSystemCards::TitleRole) == QStringLiteral("Unit 5"));
    check("positional: becoming held changes only that",
          !recorder.changedRoles.isEmpty() && recorder.changedRoles.last() == QList<int>({SavedSystemCards::HeldRole}));
    check("positional: rowForKey finds no held row",
          f.cards->rowForKey(f.keyOf(5)) == -1 && f.cards->rowForKey(f.keyOf(4)) == 0);

    recorder.clear();
    f.add({plain(QStringLiteral("Unit 6"), QStringLiteral("852.6")),
           plain(QStringLiteral("Unit 7"), QStringLiteral("852.7"))});
    f.cards->setQuery(QString());
    settle();
    check("positional: past the most rows there were, rows are added at the end only",
          recorder.moves == 0 && recorder.removes == 0 && recorder.resets == 0 && recorder.inserts == 1
              && recorder.insertedRows == 2 && f.cards->rowCount() == 8 && f.cards->shownCount() == 8
              && recorder.followed());
    check("positional: the held rows came back first",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Unit 0"), QStringLiteral("Unit 1"), QStringLiteral("Unit 2"),
                              QStringLiteral("Unit 3"), QStringLiteral("Unit 4"), QStringLiteral("Unit 5"),
                              QStringLiteral("Unit 6"), QStringLiteral("Unit 7")}));

    recorder.clear();
    check("remove two", f.systems->remove(0) && f.systems->remove(0));
    settle();
    check("positional: a removed system leaves its row held, not removed",
          recorder.inPlace() && f.cards->shownCount() == 6 && f.cards->rowCount() == 8 && recorder.followed()
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Unit 2"));

    recorder.clear();
    f.cards->setScreenReaderActive(false);
    settle();
    check("screen reader off: the held rows go", recorder.removes == 1 && recorder.resets == 0
                                                     && f.cards->rowCount() == 6 && f.cards->shownCount() == 6
                                                     && recorder.followed());
    recorder.clear();
    f.prefs.setSystemsSort(QStringLiteral("name"));
    f.cards->setQuery(QStringLiteral("Unit 7"));
    settle();
    check("and the rows follow their cards again",
          recorder.removes > 0 && f.cards->rowCount() == 1 && recorder.followed());
}

/* One name saved on several receivers outside RadioReference is a card per row with one title; each then names its
   receiver (the dongle, an RTL-TCP server's address, an Airspy's serial), and a card whose title no other shown card
   has names none. A TCP or UDP source's meta already says its address, so it names none either. Every card of a shared
   title is marked as such, which has Home draw every line of the full card for them (issue #901 r3 S1). */
void
test_receiver_label_for_shared_titles() {
    Fixture f;
    QVariantMap airspy = plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125"));
    airspy.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
    airspy.insert(QStringLiteral("airspy"),
                  QVariantMap{{QStringLiteral("serial"), QStringLiteral("a74068c82f531693")}});
    QVariantMap tcp = plain(QStringLiteral("Marine"), QStringLiteral(""));
    tcp.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    tcp.insert(QStringLiteral("host"), QStringLiteral("10.0.0.9"));
    tcp.insert(QStringLiteral("port"), 7355);
    f.add({plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125")),
           on_receiver(plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125")),
                       QStringLiteral(" 192.168.1.5 ")),
           airspy, plain(QStringLiteral("Marine"), QStringLiteral("156.8")), tcp,
           plain(QStringLiteral("Harbour"), QStringLiteral("157.1"))});
    check("receiver: three Metro cards, two Marine, one Harbour", f.cards->shownCount() == 6);
    check("receiver: each shared title names its receiver",
          f.column(SavedSystemCards::ReceiverLabelRole)
              == QStringList({QStringLiteral("USB"), QStringLiteral("RTL-TCP 192.168.1.5:1234"),
                              QStringLiteral("Airspy A74068C82F531693"), QStringLiteral("USB"), QString(), QString()}));
    check("receiver: the shared titles are marked",
          f.column(SavedSystemCards::SharedTitleRole)
              == QStringList({QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("true"),
                              QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("false")}));
    f.cards->setQuery(QStringLiteral("marine"));
    settle();
    check("receiver: a USB card named apart from a TCP one",
          f.column(SavedSystemCards::ReceiverLabelRole) == QStringList({QStringLiteral("USB"), QString()}));
    f.cards->setQuery(QStringLiteral("156.8"));
    settle();
    check("receiver: alone in the list, a card names none",
          f.column(SavedSystemCards::ReceiverLabelRole) == QStringList({QString()}));
    check("receiver: alone in the list, a card shares no title",
          f.column(SavedSystemCards::SharedTitleRole) == QStringList({QStringLiteral("false")}));
    check("receiver: each of these cards is one receiver",
          f.column(SavedSystemCards::ReceiverCountRole) == QStringList({QStringLiteral("1")}));
}

/* One name saved for two dongles chosen by serial is two cards with one title, each naming its dongle by the serial
   exactly as stored ("USB 00000001", case kept); one with no serial reads "USB". */
void
test_receiver_label_names_rtl_serial() {
    Fixture f;
    QVariantMap first = plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125"));
    first.insert(QStringLiteral("rtlSerial"), QStringLiteral("00000001"));
    QVariantMap second = first;
    second.insert(QStringLiteral("rtlSerial"), QStringLiteral("abc"));
    f.add({first, second, plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125"))});
    check("rtl serial: three Metro cards, one per dongle", f.cards->shownCount() == 3);
    QStringList labels = f.column(SavedSystemCards::ReceiverLabelRole);
    labels.sort();
    check("rtl serial: each card names its dongle by serial",
          labels == QStringList({QStringLiteral("USB"), QStringLiteral("USB 00000001"), QStringLiteral("USB abc")}));
}

/* Issue #924 (D6): while an app receiver is set, every radio card starts on it, but the cards stay the receivers they
   were saved on (one name saved for two dongles is still two cards). A shared title's receiver line then says which
   one it was saved on; a source with no receiver line (TCP audio) still names none. As saved, it names the receiver
   again. */
void
test_receiver_label_saved_on_while_an_app_receiver_is_set() {
    Fixture f;
    QVariantMap first = plain(QStringLiteral("Metro — North"), QStringLiteral("851.0125"));
    first.insert(QStringLiteral("rtlSerial"), QStringLiteral("00000102"));
    QVariantMap tcp = plain(QStringLiteral("Metro — North"), QStringLiteral(""));
    tcp.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    tcp.insert(QStringLiteral("host"), QStringLiteral("10.0.0.9"));
    tcp.insert(QStringLiteral("port"), 7355);
    f.add({first, on_receiver(first, QStringLiteral("192.168.1.5")), tcp});
    check("saved on: the cards stay apart", f.cards->shownCount() == 3);
    check("saved on: an app receiver", f.prefs.setAppReceiver({{QStringLiteral("kind"), QStringLiteral("airspy")}}));
    settle();
    check("saved on: still three cards", f.cards->shownCount() == 3);
    check("saved on: each names the receiver it was saved on",
          f.column(SavedSystemCards::ReceiverLabelRole)
              == QStringList({QStringLiteral("Saved on USB 00000102"),
                              QStringLiteral("Saved on RTL-TCP 192.168.1.5:1234"), QString()}));
    check("saved on: As saved", f.prefs.setAppReceiver({{QStringLiteral("kind"), QString()}}));
    settle();
    check("saved on: As saved names the receiver it starts on",
          f.column(SavedSystemCards::ReceiverLabelRole)
              == QStringList({QStringLiteral("USB 00000102"), QStringLiteral("RTL-TCP 192.168.1.5:1234"), QString()}));
}

/* A system whose sites are saved on more than one receiver is one card that counts its receivers and names the
   receiver of the row it describes (the one site Play starts, else the lead), whatever its title: "Saved on …" while
   an app receiver is set. Once every site is on one receiver it names none again. */
void
test_mixed_receiver_card() {
    Fixture f;
    QVariantMap north =
        site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North"));
    north.insert(QStringLiteral("rtlSerial"), QStringLiteral("00000102"));
    QVariantMap east = site(QStringLiteral("Metro — East"), 100, 3, QStringLiteral("853.0125"), QStringLiteral("East"));
    east.insert(QStringLiteral("rtlSerial"), QStringLiteral("00000102"));
    f.add(
        {north,
         on_receiver(site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"), QStringLiteral("South")),
                     QStringLiteral("192.0.2.10")),
         east, plain(QStringLiteral("Harbour"), QStringLiteral("157.1"))});
    check("mixed: one card for the system, one for the other row", f.cards->shownCount() == 2);
    check("mixed: the system's card counts two receivers, its sites three",
          f.at(0, SavedSystemCards::ReceiverCountRole) == 2 && f.at(0, SavedSystemCards::SiteCountRole) == 3);
    check("mixed: no shared title", f.column(SavedSystemCards::SharedTitleRole)
                                        == QStringList({QStringLiteral("false"), QStringLiteral("false")}));
    check("mixed: the lead's receiver is named, the other card's none",
          f.column(SavedSystemCards::ReceiverLabelRole) == QStringList({QStringLiteral("USB 00000102"), QString()}));

    Recorder recorder(*f.cards);
    check("mixed: avoid the two USB sites", f.systems->setAvoidSite(0, true) && f.systems->setAvoidSite(2, true));
    settle();
    check("mixed: the card plays and describes the one site left",
          f.at(0, SavedSystemCards::PlayUidRole) == f.uidOf(1)
              && f.at(0, SavedSystemCards::ReceiverLabelRole) == QStringLiteral("RTL-TCP 192.0.2.10:1234"));
    check("mixed: an app receiver", f.prefs.setAppReceiver({{QStringLiteral("kind"), QStringLiteral("airspy")}}));
    settle();
    check("mixed: the line says what the site was saved on",
          f.at(0, SavedSystemCards::ReceiverLabelRole) == QStringLiteral("Saved on RTL-TCP 192.0.2.10:1234"));
    check("mixed: As saved", f.prefs.setAppReceiver({{QStringLiteral("kind"), QString()}}));
    settle();
    recorder.clear();
    check("mixed: move the rtl_tcp site to the dongle",
          f.systems->update(1, {{QStringLiteral("sourceType"), QStringLiteral("usb")},
                                {QStringLiteral("rtlSerial"), QStringLiteral("00000102")}}));
    settle();
    check("mixed: still one card", f.cards->shownCount() == 2 && f.at(0, SavedSystemCards::SiteCountRole) == 3);
    check("mixed: one receiver, none named", f.at(0, SavedSystemCards::ReceiverCountRole) == 1
                                                 && f.at(0, SavedSystemCards::ReceiverLabelRole).toString().isEmpty());
    bool countSignalled = false;
    for (const QList<int>& roles : recorder.changedRoles) {
        countSignalled = countSignalled || roles.contains(SavedSystemCards::ReceiverCountRole);
    }
    check("mixed: the count's change is signalled", countSignalled && recorder.inPlace());
    check("mixed: the role is named for QML",
          f.cards->roleNames().value(SavedSystemCards::ReceiverCountRole) == QByteArrayLiteral("receiverCount"));
}

/* Two copies of one site on one receiver are one card of two sites on one receiver; each copy is named by its place in
   row order, and a site the card holds once by its name alone. */
void
test_two_copies_of_one_site() {
    Fixture f;
    const QVariantMap north =
        site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North"));
    f.add({north, site(QStringLiteral("Metro — South"), 100, 2, QStringLiteral("852.0125"), QStringLiteral("South")),
           north});
    check("copies: one card", f.cards->shownCount() == 1 && f.at(0, SavedSystemCards::SiteCountRole) == 3);
    check("copies: one receiver, none named", f.at(0, SavedSystemCards::ReceiverCountRole) == 1
                                                  && f.at(0, SavedSystemCards::ReceiverLabelRole).toString().isEmpty());
    check("copies: named by row order", f.systems->siteLabel(f.uidOf(0)) == QStringLiteral("North (1)")
                                            && f.systems->siteLabel(f.uidOf(2)) == QStringLiteral("North (2)"));
    check("copies: a site held once by its name", f.systems->siteLabel(f.uidOf(1)) == QStringLiteral("South")
                                                      && f.systems->siteDisambiguation(f.uidOf(1)).isEmpty());
    check("copies: one on another receiver",
          f.systems->update(2, {{QStringLiteral("sourceType"), QStringLiteral("rtltcp")},
                                {QStringLiteral("host"), QStringLiteral("192.0.2.10")},
                                {QStringLiteral("port"), 1234}}));
    settle();
    check("copies: then named by receiver",
          f.systems->siteDisambiguation(f.uidOf(0)) == QStringLiteral("USB")
              && f.systems->siteLabel(f.uidOf(2)) == QStringLiteral("North · RTL-TCP 192.0.2.10:1234")
              && f.at(0, SavedSystemCards::ReceiverCountRole) == 2);
    // Two copies on each receiver: every one reads apart, for its pin, its row and its removal.
    f.add({north, on_receiver(north, QStringLiteral("192.0.2.10"))});
    settle();
    check(
        "copies: two on each receiver, four labels",
        QStringList({f.systems->siteLabel(f.uidOf(0)), f.systems->siteLabel(f.uidOf(2)),
                     f.systems->siteLabel(f.uidOf(3)), f.systems->siteLabel(f.uidOf(4))})
            == QStringList({QStringLiteral("North · USB (1)"), QStringLiteral("North · RTL-TCP 192.0.2.10:1234 (1)"),
                            QStringLiteral("North · USB (2)"), QStringLiteral("North · RTL-TCP 192.0.2.10:1234 (2)")}));
}

/* Two RadioReference systems of one title on two receivers are unrelated cards: each keeps today's shared-title
   receiver line, and counts one receiver. */
void
test_unrelated_shared_titles_keep_their_label() {
    Fixture f;
    f.add(
        {site(QStringLiteral("Metro — North"), 100, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
         on_receiver(site(QStringLiteral("Metro — North"), 200, 1, QStringLiteral("851.0125"), QStringLiteral("North")),
                     QStringLiteral("192.0.2.10"))});
    check("unrelated: two cards", f.cards->shownCount() == 2);
    check("unrelated: each names its receiver",
          f.column(SavedSystemCards::ReceiverLabelRole)
              == QStringList({QStringLiteral("USB"), QStringLiteral("RTL-TCP 192.0.2.10:1234")}));
    check("unrelated: shared titles",
          f.column(SavedSystemCards::SharedTitleRole) == QStringList({QStringLiteral("true"), QStringLiteral("true")}));
    check("unrelated: one receiver each",
          f.column(SavedSystemCards::ReceiverCountRole) == QStringList({QStringLiteral("1"), QStringLiteral("1")}));
}

/* Issue #901 r3 S1: titles are compared as Home draws them, a run of line breaks (a newline, U+2028, U+2029, CR LF)
   read as one space. An imported "Fire\nDispatch" and a typed "Fire Dispatch" are drawn alike, so both are shared
   titles; "Fire  Dispatch" (two spaces) and "FireDispatch" are not the same title. */
void
test_shared_title_compares_the_drawn_title() {
    Fixture f;
    QVariantMap typed = plain(QStringLiteral("Fire Dispatch"), QStringLiteral("851.0"));
    typed.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    typed.insert(QStringLiteral("host"), QStringLiteral("10.0.0.1"));
    typed.insert(QStringLiteral("port"), 7355);
    QVariantMap imported = typed;
    imported.insert(QStringLiteral("name"), QStringLiteral("Fire\nDispatch"));
    imported.insert(QStringLiteral("host"), QStringLiteral("10.0.0.2"));
    f.add({typed, imported, plain(QStringLiteral("Harbor\u2028Watch"), QStringLiteral("151.0")),
           plain(QStringLiteral("Harbor\r\nWatch"), QStringLiteral("152.0")),
           plain(QStringLiteral("Harbor\u2029\nWatch"), QStringLiteral("153.0")),
           plain(QStringLiteral("Fire  Dispatch"), QStringLiteral("154.0")),
           plain(QStringLiteral("FireDispatch"), QStringLiteral("155.0"))});
    check("drawn title: seven cards", f.cards->shownCount() == 7);
    check("drawn title: line breaks read as a space",
          f.column(SavedSystemCards::SharedTitleRole)
              == QStringList({QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("true"),
                              QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("false"),
                              QStringLiteral("false")}));
    check("drawn title: the stored names are kept",
          f.at(1, SavedSystemCards::TitleRole).toString() == QStringLiteral("Fire\nDispatch"));
    /* Issue #901 r5 H4: a precomposed "Café" and "Cafe" with a combining acute draw alike, so they share a title
       (compared in NFC); each keeps its stored spelling. */
    Fixture g;
    g.add({plain(QStringLiteral("Caf\u00e9 Dispatch"), QStringLiteral("151.0")),
           plain(QStringLiteral("Cafe\u0301 Dispatch"), QStringLiteral("152.0")),
           plain(QStringLiteral("Cafe Dispatch"), QStringLiteral("153.0"))});
    check("drawn title: composed and decomposed accents share a title",
          g.column(SavedSystemCards::SharedTitleRole)
              == QStringList({QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("false")}));
    check("drawn title: the decomposed name is kept",
          g.at(1, SavedSystemCards::TitleRole).toString() == QStringLiteral("Cafe\u0301 Dispatch"));
}

/* Issue #901 r3 S1: marking shared titles counts each title once, so a rebuild over 1000 cards of one title costs
   about what one over 1000 titles does. Each rebuild below is a search keystroke that keeps every card (two queries
   that match them all, in turn); the fastest of nine per case (after a first) is compared, so one slow turn on a
   loaded machine does not decide. The bound is 3x plus 15 ms: a linear mark stays well inside it (the cards' other
   work is the same in both cases), while the per-pair comparison it replaced cost ~30-100x (137-430 ms against
   4 ms in a debug build). */
void
test_shared_titles_rebuild_linearly() {
    const auto fastest_rebuild = [](bool sameTitle) {
        Fixture f;
        QVariantList rows;
        for (int i = 0; i < 1000; ++i) {
            const QString name =
                sameTitle ? QStringLiteral("Dispatch") : QStringLiteral("Dispatch %1").arg(i, 4, 10, QLatin1Char('0'));
            rows.append(plain(name, QStringLiteral("85%1.%2").arg(i % 10).arg(i)));
        }
        f.add(rows);
        check("linear: 1000 cards", f.cards->shownCount() == 1000);
        check("linear: shared titles marked",
              f.at(0, SavedSystemCards::SharedTitleRole).toBool() == sameTitle
                  && f.at(999, SavedSystemCards::SharedTitleRole).toBool() == sameTitle);
        qint64 best = -1;
        for (int round = 0; round < 10; ++round) {
            QElapsedTimer timer;
            timer.start();
            f.cards->setQuery(round % 2 == 0 ? QStringLiteral("dispatch") : QStringLiteral("dispat"));
            settle();
            const qint64 ns = timer.nsecsElapsed();
            check("linear: the search keeps every card", f.cards->shownCount() == 1000);
            if (round > 0 && (best < 0 || ns < best)) {
                best = ns;
            }
        }
        return best;
    };
    const qint64 distinct = fastest_rebuild(false);
    const qint64 same = fastest_rebuild(true);
    DSD_FPRINTF(stderr, "timing (1000 cards): rebuild with distinct titles %.1f ms, with one shared title %.1f ms\n",
                static_cast<double>(distinct) / 1e6, static_cast<double>(same) / 1e6);
    check("linear: one shared title rebuilds within 3x of distinct titles", same <= 3 * distinct + 15000000);
}

void
test_metadata_edit_and_hold() {
    Fixture f;
    f.add({plain(QStringLiteral("A"), QStringLiteral("851.0")), plain(QStringLiteral("B"), QStringLiteral("852.0")),
           plain(QStringLiteral("C"), QStringLiteral("853.0"))});
    Recorder recorder(*f.cards);
    check("rename B", f.systems->update(1, {{QStringLiteral("name"), QStringLiteral("Bee")}}));
    settle();
    check("a metadata-only edit is one dataChanged on its card",
          recorder.changedRows == QList<int>({1}) && recorder.moves == 0 && recorder.resets == 0
              && recorder.changedRoles.value(0).contains(SavedSystemCards::NameRole)
              && recorder.changedRoles.value(0).contains(SavedSystemCards::TitleRole));

    f.prefs.setSystemsSort(QStringLiteral("recent"));
    settle();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    recorder.clear();
    check("listen to C", f.systems->update(2, {{QStringLiteral("lastHeard"), 5000}}));
    settle();
    check("a background reorder is held on screen",
          recorder.resets == 0 && recorder.moves == 0 && f.at(2, SavedSystemCards::TitleRole) == QStringLiteral("C"));
    check("its content still changes", recorder.changedRows.contains(2));
    f.add({plain(QStringLiteral("D"), QStringLiteral("854.0"))});
    check("an insert still shows at once", f.cards->rowCount() == 4 && recorder.inserts == 1 && recorder.followed());
    recorder.clear();
    f.cards->setHoldReorders(false);
    settle();
    check("released row by row",
          recorder.inPlace() && recorder.followed() && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("C"));

    f.cards->setHoldReorders(true);
    check("listen to A", f.systems->update(0, {{QStringLiteral("lastHeard"), 6000}}));
    settle();
    recorder.clear();
    f.cards->setQuery(QStringLiteral(" "));
    settle();
    check("the next user-asked change applies the held order row by row",
          recorder.inPlace() && recorder.followed() && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("A"));
}

/* A held order (screen reader, background reorder) never starts a section twice. Xray moves from Iowa to Missouri
   and is held where it was; Alpha, new in Kansas, goes first (it has no card before it in the new order), so Kansas
   shows above and below Missouri: only its first card starts the section. */
void
test_held_order_starts_each_section_once() {
    Fixture f;
    const QVariantMap kansas = state(20, QStringLiteral("Kansas"));
    f.add({placed(plain(QStringLiteral("Xray"), QStringLiteral("851.0")), {state(19, QStringLiteral("Iowa"))}, {}),
           placed(plain(QStringLiteral("Yankee"), QStringLiteral("852.0")), {kansas}, {})});
    f.prefs.setSystemsSort(QStringLiteral("place"));
    settle();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    check("Xray moves to Missouri",
          f.systems->update(
              0, {{QStringLiteral("place"),
                   QVariantMap{{QStringLiteral("states"), QVariantList{state(29, QStringLiteral("Missouri"))}},
                               {QStringLiteral("counties"), QVariantList()}}}}));
    settle();
    check("the reorder is held", recorder.resets == 0 && recorder.moves == 0
                                     && f.column(SavedSystemCards::TitleRole)
                                            == QStringList({QStringLiteral("Xray"), QStringLiteral("Yankee")}));
    f.add({placed(plain(QStringLiteral("Alpha"), QStringLiteral("853.0")), {kansas}, {})});
    check("the new card shows at once, the order still held",
          recorder.resets == 0 && recorder.followed()
              && f.column(SavedSystemCards::TitleRole)
                     == QStringList({QStringLiteral("Alpha"), QStringLiteral("Xray"), QStringLiteral("Yankee")}));
    check("sections as held",
          f.column(SavedSystemCards::SectionRole)
              == QStringList({QStringLiteral("Kansas"), QStringLiteral("Missouri"), QStringLiteral("Kansas")}));
    check("Kansas starts once",
          f.column(SavedSystemCards::SectionStartRole)
              == QStringList({QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("false")}));
    f.cards->setHoldReorders(false);
    settle();
    check("released: Kansas together, each section started once",
          f.column(SavedSystemCards::SectionRole)
                  == QStringList({QStringLiteral("Kansas"), QStringLiteral("Kansas"), QStringLiteral("Missouri")})
              && f.column(SavedSystemCards::SectionStartRole)
                     == QStringList({QStringLiteral("true"), QStringLiteral("false"), QStringLiteral("true")}));
}

/* Only a state's own section is tiered by its county count; "Several states" and "No place" are in name order. Equal
   titles in one place are ordered by key. */
void
test_place_other_sections_by_name() {
    Fixture f;
    const QVariantMap iowa = state(19, QStringLiteral("Iowa"));
    const QVariantMap illinois = state(17, QStringLiteral("Illinois"));
    const QVariantMap johnson = county(1, 19, QStringLiteral("Johnson"));
    f.add({placed(plain(QStringLiteral("Zulu"), QStringLiteral("851.0")), {iowa, illinois}, {johnson}),
           placed(plain(QStringLiteral("Alpha"), QStringLiteral("852.0")), {iowa, illinois},
                  {johnson, county(2, 19, QStringLiteral("Linn")), county(3, 17, QStringLiteral("Cook"))}),
           placed(plain(QStringLiteral("Mike"), QStringLiteral("853.0")), {iowa, illinois}, {}),
           placed(plain(QStringLiteral("Yankee"), QStringLiteral("854.0")), {QVariantMap{{QStringLiteral("stid"), 5}}},
                  {county(9, 5, QStringLiteral("Named county"))}),
           plain(QStringLiteral("Bravo"), QStringLiteral("855.0")),
           placed(plain(QStringLiteral("Twin"), QStringLiteral("856.0")), {iowa}, {johnson}),
           placed(plain(QStringLiteral("Twin"), QStringLiteral("857.0")), {iowa}, {johnson})});
    f.prefs.setSystemsSort(QStringLiteral("place"));
    settle();
    check("several states and no place in name order, not by county count",
          f.column(SavedSystemCards::TitleRole)
              == QStringList({QStringLiteral("Twin"), QStringLiteral("Twin"), QStringLiteral("Alpha"),
                              QStringLiteral("Mike"), QStringLiteral("Zulu"), QStringLiteral("Bravo"),
                              QStringLiteral("Yankee")}));
    const QString twinA = f.uidOf(5);
    const QString twinB = f.uidOf(6);
    check("place: equal titles in one place by key", f.at(0, SavedSystemCards::KeyRole) == qMin(twinA, twinB)
                                                         && f.at(1, SavedSystemCards::KeyRole) == qMax(twinA, twinB));
}

/* Equal distances and titles, and equal stamps and titles, are ordered by key. */
void
test_tie_breaks_by_key() {
    Fixture f;
    f.add({positioned(site(QStringLiteral("Twin — A"), 501, 1, QStringLiteral("851.0"), QStringLiteral("A")), 42.0,
                      -93.6),
           positioned(site(QStringLiteral("Twin — A"), 500, 1, QStringLiteral("852.0"), QStringLiteral("A")), 42.0,
                      -93.6)});
    f.cards->setLocationSupported(true);
    set_fix(f.prefs, 41.6, -93.6);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    const QString first = qMin(f.systems->groupKey(0), f.systems->groupKey(1));
    check("nearest: equal distance and title by key",
          f.cards->effectiveSort() == QStringLiteral("nearest") && f.at(0, SavedSystemCards::KeyRole) == first);

    Fixture g;
    g.add({plain(QStringLiteral("Same"), QStringLiteral("851.0")),
           plain(QStringLiteral("Same"), QStringLiteral("852.0"))});
    check("stamp both", g.systems->update(0, {{QStringLiteral("lastHeard"), 4000}})
                            && g.systems->update(1, {{QStringLiteral("lastHeard"), 4000}}));
    g.prefs.setSystemsSort(QStringLiteral("recent"));
    settle();
    check("last listened: equal stamp and title by key",
          g.at(0, SavedSystemCards::KeyRole) == qMin(g.uidOf(0), g.uidOf(1)));
}

/* Rows A..C named so the name order is the reverse of their distance order from 41.6, -93.6. */
void
add_distance_rows(Fixture& f) {
    f.add({positioned(site(QStringLiteral("Charlie — S"), 100, 1, QStringLiteral("851.0"), QStringLiteral("S")), 41.7,
                      -93.6),
           positioned(site(QStringLiteral("Bravo — S"), 200, 1, QStringLiteral("852.0"), QStringLiteral("S")), 42.6,
                      -93.6),
           positioned(site(QStringLiteral("Alpha — S"), 300, 1, QStringLiteral("853.0"), QStringLiteral("S")), 43.6,
                      -93.6)});
}

/* Each site's distance is measured once per fix: a rebuild for another change (a rename) reuses it, a moved site is
   measured again on its own, and a new fix measures every site again. */
void
test_distance_measured_once_per_fix() {
    Fixture f;
    f.add({positioned(site(QStringLiteral("Metro — East"), 100, 1, QStringLiteral("851.0"), QStringLiteral("East")),
                      10.2, 20.0),
           positioned(site(QStringLiteral("Metro — West"), 100, 2, QStringLiteral("852.0"), QStringLiteral("West")),
                      10.0, 20.5),
           positioned(site(QStringLiteral("County — S"), 200, 1, QStringLiteral("853.0"), QStringLiteral("S")), 10.6,
                      20.0),
           plain(QStringLiteral("No position"), QStringLiteral("854.0"))});
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    check("no fix: nothing measured", f.cards->distanceCount() == 0);
    set_fix(f.prefs, 10.0, 20.0);
    settle();
    check("a fix measures each positioned site once", f.cards->distanceCount() == 3);
    const double metroKm = f.at(0, SavedSystemCards::DistanceKmRole).toDouble();
    check("Metro is nearest, at its east site",
          f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Metro") && std::fabs(metroKm - 22.12) < 0.01);
    const int rebuilds = f.cards->rebuildCount();
    check("rename the county site", f.systems->update(2, {{QStringLiteral("name"), QStringLiteral("County — North")}}));
    settle();
    check("a rename rebuilds from the measured distances",
          f.cards->rebuildCount() > rebuilds && f.cards->distanceCount() == 3
              && std::fabs(f.at(0, SavedSystemCards::DistanceKmRole).toDouble() - metroKm) < 1e-9);
    check("move the east site", f.systems->update(0, {{QStringLiteral("siteLat"), 10.4}}));
    settle();
    check("a moved site is measured again, alone",
          f.cards->distanceCount() == 4
              && std::fabs(f.at(0, SavedSystemCards::DistanceKmRole).toDouble() - metroKm) > 1.0);
    set_fix(f.prefs, 10.1, 20.0);
    settle();
    check("a new fix measures every positioned site again", f.cards->distanceCount() == 7);
    const auto metroDistance = [&f]() {
        return f.at(f.cards->rowForKey(f.systems->groupKey(0)), SavedSystemCards::DistanceKmRole).toDouble();
    };
    const double eastKm = metroDistance();
    check("Metro is measured from its east site, 33.18 km", std::fabs(eastKm - 33.18) < 0.01);
    check("avoid the east site", f.systems->setAvoidSite(0, true));
    settle();
    check("avoided: Metro is its west site's distance, nothing measured",
          std::fabs(metroDistance() - 55.92) < 0.01 && f.cards->distanceCount() == 7);
    check("open the east site again", f.systems->setAvoidSite(0, false));
    settle();
    check("open again: the east site is measured again, alone",
          std::fabs(metroDistance() - eastKm) < 1e-9 && f.cards->distanceCount() == 8);
}

/* Only the fix the user asked for is a user-asked change. */
void
test_location_request_mark() {
    Fixture f;
    add_distance_rows(f);
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    check("no fix yet: name order", f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    const qint64 now = dsd_qt::realtimeMSecsSinceEpoch();
    f.prefs.setLocationFix(41.6, -93.6, now - 60000, 10);
    settle();
    check("a fix nobody asked for here is held on screen",
          recorder.resets == 0 && recorder.moves == 0
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
    f.cards->markLocationRequested();
    f.prefs.setLocationFix(41.6, -93.6, now, 10); // newer than the fix at the mark
    settle();
    check("the fix the user asked for applies row by row",
          recorder.inPlace() && recorder.followed()
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    recorder.clear();
    f.prefs.setLocationFix(0, 0, 0);
    settle();
    check("the mark is spent: an expiry is a background change, held",
          recorder.resets == 0 && recorder.moves == 0
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    check("and it goes back to name order", f.cards->effectiveSort() == QStringLiteral("name"));
}

/* The mark is spent by the location change it was for, even when another user-asked change is pending in the same
   turn; a later expiry is then a background change. A new fix at the same moment but another place re-measures. */
void
test_location_mark_spent_with_other_changes() {
    Fixture f;
    add_distance_rows(f);
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    f.cards->markLocationRequested();
    f.cards->setQuery(QStringLiteral(" ")); // a user-asked change pending in the same turn
    const qint64 at = dsd_qt::realtimeMSecsSinceEpoch();
    f.prefs.setLocationFix(41.6, -93.6, at, 10);
    settle();
    check("the asked-for fix applies distance order row by row",
          recorder.inPlace() && recorder.followed()
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    recorder.clear();
    f.prefs.setLocationFix(0, 0, 0);
    settle();
    check("the mark was spent: a later expiry is held", recorder.resets == 0 && recorder.moves == 0);
    f.cards->setScreenReaderActive(false);
    f.prefs.setLocationFix(41.6, -93.6, at, 10);
    settle();
    const double before = f.at(0, SavedSystemCards::DistanceKmRole).toDouble();
    f.prefs.setLocationFix(43.6, -93.6, at, 10);
    settle();
    const int alpha = f.cards->rowForKey(f.systems->groupKey(2));
    check("a fix at the same moment in another place re-measures",
          alpha >= 0 && f.at(alpha, SavedSystemCards::DistanceKmRole).toDouble() < 1.0 && before > 1.0);
}

/* A fix can lapse with no locationChanged: AppPrefs drops it lazily, at the first read 24 wall-clock hours on, and its
   expiry timer runs on the monotonic clock, which stops while a phone sleeps. The next rebuild, for whatever reason,
   notices it: the distances measured from it go and the order falls back to name. Here the stored stamp is moved back
   behind AppPrefs, and a search (which changes no card) is the rebuild. */
void
test_lapsed_fix_is_dropped_at_the_next_rebuild() {
    Fixture f;
    add_distance_rows(f);
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    set_fix(f.prefs, 41.6, -93.6);
    settle();
    check("measured from the fix", f.cards->effectiveSort() == QStringLiteral("nearest")
                                       && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie")
                                       && f.at(0, SavedSystemCards::DistanceKmRole).toDouble() >= 0);
    QSettings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
              AppPrefs::settingsApplication())
        .setValue(QStringLiteral("location/lastFixAt"), dsd_qt::realtimeMSecsSinceEpoch() - 25LL * 60 * 60 * 1000);
    f.cards->setQuery(QStringLiteral("S"));
    settle();
    check("the lapsed fix falls back to name order",
          f.cards->effectiveSort() == QStringLiteral("name")
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
    bool measured = false;
    for (int row = 0; row < f.cards->rowCount(); ++row) {
        measured = measured || f.at(row, SavedSystemCards::DistanceKmRole).toDouble() >= 0
                   || !f.at(row, SavedSystemCards::DistanceStateRole).toString().isEmpty();
    }
    check("no card keeps a distance from it", !measured);
}

/* A location request that ends without a fix (failed, cancelled, superseded) gives its mark back, so a later
   fix nobody asked for here is a background change, held on screen. */
void
test_location_request_cleared() {
    Fixture f;
    add_distance_rows(f);
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    settle();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    f.cards->markLocationRequested();
    f.cards->clearLocationRequest(); // the request failed
    set_fix(f.prefs, 41.6, -93.6);
    settle();
    check("a fix after a cleared request is held",
          recorder.resets == 0 && recorder.moves == 0
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
}

/* An old fix that lapses while the user's request is pending is no answer to it: the expiry (here AppPrefs' lazy one,
   at a read, and then the explicit clear) stays a background change, held, and the mark waits for the fix the request
   brings, which applies as a reset. */
void
test_location_mark_survives_an_expiry() {
    Fixture f;
    add_distance_rows(f);
    f.cards->setLocationSupported(true);
    f.prefs.setSystemsSort(QStringLiteral("nearest"));
    const qint64 now = dsd_qt::realtimeMSecsSinceEpoch();
    f.prefs.setLocationFix(41.6, -93.6, now - 60000, 10);
    settle();
    check("mark survives an expiry: measured from the old fix",
          f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    f.cards->markLocationRequested();
    QSettings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
              AppPrefs::settingsApplication())
        .setValue(QStringLiteral("location/lastFixAt"), now - 25LL * 60 * 60 * 1000);
    check("mark survives an expiry: the read drops the fix", f.prefs.lastFixAt() == 0);
    settle(); // the queued locationChanged of the lazy expiry
    check("mark survives an expiry: the lazy expiry is held",
          recorder.resets == 0 && recorder.moves == 0
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    f.prefs.setLocationFix(0, 0, 0);
    settle();
    check("mark survives an expiry: and so is a cleared fix", recorder.resets == 0 && recorder.moves == 0);
    recorder.clear();
    f.prefs.setLocationFix(43.6, -93.6, now, 10); // the answer to the request
    settle();
    check("mark survives an expiry: the answer applies row by row",
          recorder.inPlace() && recorder.followed() && f.cards->effectiveSort() == QStringLiteral("nearest")
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha")
              && f.at(0, SavedSystemCards::DistanceKmRole).toDouble() >= 0
              && f.at(0, SavedSystemCards::DistanceKmRole).toDouble() < 1.0);
    recorder.clear();
    f.prefs.setLocationFix(41.6, -93.6, now + 1000, 10);
    settle();
    check("mark survives an expiry: spent by the answer, a later fix is held",
          recorder.resets == 0 && recorder.moves == 0
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
}

/* A held reorder applies as moves once the screen reader is off; a background reorder with one on and no hold is a
   reset. */
void
test_reader_off_and_unheld_background() {
    Fixture f;
    add_distance_rows(f);
    f.prefs.setSystemsSort(QStringLiteral("recent"));
    settle();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(true);
    Recorder recorder(*f.cards);
    check("listen to Charlie", f.systems->update(0, {{QStringLiteral("lastHeard"), 7000}}));
    settle();
    check("held", recorder.resets == 0 && recorder.moves == 0
                      && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Alpha"));
    f.cards->setScreenReaderActive(false);
    settle();
    check("screen reader off: the held reorder applies as moves",
          recorder.resets == 0 && recorder.moves > 0 && recorder.followed()
              && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Charlie"));
    recorder.clear();
    f.cards->setScreenReaderActive(true);
    f.cards->setHoldReorders(false);
    check("listen to Bravo", f.systems->update(1, {{QStringLiteral("lastHeard"), 8000}}));
    settle();
    check("a background reorder with a screen reader and no hold applies row by row",
          recorder.inPlace() && recorder.followed() && f.at(0, SavedSystemCards::TitleRole) == QStringLiteral("Bravo"));
}

void
test_coalescing() {
    Fixture f;
    QVariantList rows;
    for (int i = 0; i < 100; ++i) {
        rows.append(plain(QStringLiteral("System %1").arg(i), QStringLiteral("851.%1").arg(i)));
    }
    f.add(rows);
    const int before = f.cards->rebuildCount();
    for (int i = 0; i < 100; ++i) {
        (void)f.systems->update(i, {{QStringLiteral("lastHeard"), 1000 + i}});
    }
    check("nothing rebuilt inside the turn", f.cards->rebuildCount() == before);
    settle();
    check("100 changes in one turn, one rebuild", f.cards->rebuildCount() == before + 1);
    check("and every card has its stamp", f.at(99, SavedSystemCards::LastHeardRole).toLongLong() == 1099);
}

/* a11y2 A/C: rebuilt() comes once per rebuild, changed or not, after its row signals and shownCountChanged, with
   the rows already settled: Home answers the changes it noted then, with one tree refresh for Android's bridge. */
void
test_rebuilt_after_the_rows() {
    Fixture f;
    QVariantList rows;
    for (int i = 0; i < 6; ++i) {
        rows.append(plain(QStringLiteral("Unit %1").arg(i), QStringLiteral("851.%1").arg(i)));
    }
    f.add(rows);
    f.cards->setScreenReaderActive(true);
    settle();
    QStringList order;
    int rebuilds = 0;
    QString firstAtRebuilt;
    int shownAtRebuilt = -1;
    QObject::connect(f.cards.get(), &QAbstractItemModel::dataChanged, f.cards.get(),
                     [&order]() { order.append(QStringLiteral("rows")); });
    QObject::connect(f.cards.get(), &SavedSystemCards::shownCountChanged, f.cards.get(),
                     [&order]() { order.append(QStringLiteral("shown")); });
    QObject::connect(f.cards.get(), &SavedSystemCards::rebuilt, f.cards.get(), [&]() {
        order.append(QStringLiteral("rebuilt"));
        ++rebuilds;
        firstAtRebuilt = f.at(0, SavedSystemCards::TitleRole).toString();
        shownAtRebuilt = f.cards->shownCount();
    });
    const int before = f.cards->rebuildCount();
    f.cards->setQuery(QStringLiteral("Unit 4"));
    f.prefs.setSystemsSort(QStringLiteral("name"));
    check("nothing rebuilt inside the turn", rebuilds == 0);
    settle();
    check("one rebuilt for one coalesced rebuild", rebuilds == 1 && f.cards->rebuildCount() == before + 1);
    check("after the rows and the count", !order.isEmpty() && order.last() == QStringLiteral("rebuilt")
                                              && order.contains(QStringLiteral("rows"))
                                              && order.contains(QStringLiteral("shown")));
    check("with the rows settled", firstAtRebuilt == QStringLiteral("Unit 4") && shownAtRebuilt == 1);
    order.clear();
    f.cards->setQuery(QStringLiteral("Unit"));
    f.cards->setQuery(QStringLiteral("Unit 4"));
    settle();
    check("a rebuild that changes nothing still says so",
          rebuilds == 2 && order == QStringList({QStringLiteral("rebuilt")}));
}

/* Random renames, filters and sorts: a view that follows only the signals always ends where the model is. */
void
test_signals_follow_random_changes() {
    Fixture f;
    QVariantList rows;
    for (int i = 0; i < 40; ++i) {
        rows.append(plain(QStringLiteral("S%1").arg((i * 17) % 40), QStringLiteral("851.%1").arg(i)));
    }
    f.add(rows);
    f.prefs.setSystemsSort(QStringLiteral("name"));
    settle();
    Recorder recorder(*f.cards);
    quint32 seed = 12345;
    const auto next = [&seed](int bound) {
        seed = seed * 1103515245U + 12345U;
        return static_cast<int>((seed >> 16) % static_cast<quint32>(bound));
    };
    bool followed = true;
    for (int round = 0; round < 40; ++round) {
        for (int edit = 0; edit < 3; ++edit) {
            (void)f.systems->update(next(40), {{QStringLiteral("name"), QStringLiteral("S%1").arg(next(60))}});
        }
        if (round % 5 == 0) {
            f.cards->setQuery(round % 10 == 0 ? QStringLiteral("1") : QString());
        }
        settle();
        followed = followed && recorder.followed();
    }
    check("a view following the signals stays in step", followed && recorder.resets == 0);
}

void
test_refresh_hint() {
    IdleHost host;
    const QString library = ImportedFilesModel::libraryRoot();
    (void)QDir().mkpath(library);
    const QString rrPath = library + QStringLiteral("/rr-chan.csv");
    const QString pickedPath = library + QStringLiteral("/picked-chan.csv");
    for (const QString& path : {rrPath, pickedPath}) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("1,851.0125\n") < 0) {
            check("write a library file", false);
        }
    }
    QJsonObject rr{{QStringLiteral("name"), QStringLiteral("rr-chan.csv")},
                   {QStringLiteral("path"), rrPath},
                   {QStringLiteral("type"), QStringLiteral("chan")},
                   {QStringLiteral("origin"), QStringLiteral("radioreference")},
                   {QStringLiteral("rrSid"), 100}};
    QJsonObject picked{{QStringLiteral("name"), QStringLiteral("picked-chan.csv")},
                       {QStringLiteral("path"), pickedPath},
                       {QStringLiteral("type"), QStringLiteral("chan")}};
    check("seed the library",
          dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), QJsonArray{rr, picked}));
    ImportedFilesModel files(&host);
    check("the library loaded", files.rowForPath(rrPath) >= 0);
    Fixture f(&files);
    QVariantMap fromRr = plain(QStringLiteral("From RR"), QStringLiteral("851.0"));
    fromRr.insert(QStringLiteral("chanCsvPath"), rrPath);
    QVariantMap fromPicked = plain(QStringLiteral("Picked"), QStringLiteral("852.0"));
    fromPicked.insert(QStringLiteral("chanCsvPath"), pickedPath);
    QVariantMap conventional = fromRr;
    conventional.insert(QStringLiteral("trunking"), false);
    QVariantMap grouped = site(QStringLiteral("Grouped — A"), 100, 1, QStringLiteral("853.0"), QStringLiteral("A"));
    grouped.insert(QStringLiteral("chanCsvPath"), rrPath);
    f.add({fromRr, fromPicked, conventional, grouped});
    check("a trunked ungrouped row on a RadioReference file asks for a refresh",
          f.column(SavedSystemCards::RefreshHintRole)
              == QStringList(
                  {QStringLiteral("true"), QStringLiteral("false"), QStringLiteral("false"), QStringLiteral("false")}));
    QFile::remove(rrPath);
    QFile::remove(pickedPath);
    (void)dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), QJsonArray());
}

/* 500 rows in 300 cards: a reverse sort and a search keystroke, measured to a settled model. */
void
test_timing() {
    Fixture f;
    QVariantList rows;
    for (int group = 0; group < 100; ++group) {
        for (int s = 1; s <= 3; ++s) {
            rows.append(site(QStringLiteral("Group %1 — Site %2").arg(999 - group).arg(s), 1000 + group, s,
                             QStringLiteral("85%1.%2").arg(s).arg(group), QStringLiteral("Site %1").arg(s)));
        }
    }
    for (int i = 0; i < 200; ++i) {
        rows.append(plain(QStringLiteral("System %1").arg(899 - i), QStringLiteral("460.%1").arg(i)));
    }
    f.add(rows);
    check("500 rows, 300 cards", f.systems->count() == 500 && f.cards->rowCount() == 300);
    Recorder recorder(*f.cards);
    QElapsedTimer timer;
    timer.start();
    f.prefs.setSystemsSort(QStringLiteral("name"));
    settle();
    const qint64 sortMs = timer.elapsed();
    check("the reverse sort followed", recorder.followed() && recorder.resets == 0);
    timer.restart();
    f.cards->setQuery(QStringLiteral("Group 95"));
    settle();
    const qint64 searchMs = timer.elapsed();
    check("the keystroke filtered: Group 950-959 and 995", f.cards->shownCount() == 11 && recorder.followed());
    f.systems->touch(0); // its save is the saved-systems model's, not measured here
    timer.restart();
    settle();
    const qint64 touchMs = timer.elapsed();
    DSD_FPRINTF(stderr,
                "timing (500 rows, 300 cards): reverse sort %lld ms (%d moves), search keystroke %lld ms, "
                "rebuild after one touch %lld ms\n",
                static_cast<long long>(sortMs), recorder.moves, static_cast<long long>(searchMs),
                static_cast<long long>(touchMs));
    // The same with a screen reader: positional rows, renamed in place.
    f.cards->setQuery(QString());
    settle();
    f.cards->setScreenReaderActive(true);
    recorder.clear();
    timer.restart();
    f.prefs.setSystemsSort(QStringLiteral("added"));
    settle();
    const qint64 readerSortMs = timer.elapsed();
    const int renamed = static_cast<int>(recorder.changedRows.size());
    check("screen reader: the reverse sort renamed rows in place", recorder.inPlace() && recorder.followed());
    timer.restart();
    f.cards->setQuery(QStringLiteral("Group 95"));
    settle();
    const qint64 readerSearchMs = timer.elapsed();
    check("screen reader: the keystroke held the rest",
          recorder.inPlace() && f.cards->shownCount() == 11 && f.cards->rowCount() == 300 && recorder.followed());
    DSD_FPRINTF(stderr,
                "timing with a screen reader: reverse sort %lld ms (%d rows renamed), search keystroke %lld ms\n",
                static_cast<long long>(readerSortMs), renamed, static_cast<long long>(readerSearchMs));
    if (qEnvironmentVariableIntValue("DSD_TEST_TIMING") == 1) {
        check("reverse sort under 50 ms", sortMs < 50);
        check("search keystroke under 50 ms", searchMs < 50);
        check("a rebuild after one change under 50 ms", touchMs < 50);
        check("screen reader: reverse sort under 50 ms", readerSortMs < 50);
        check("screen reader: search keystroke under 50 ms", readerSearchMs < 50);
    }
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-saved-system-cards-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    QTemporaryDir settingsDir;
    if (!settingsDir.isValid()) {
        DSD_FPRINTF(stderr, "FAIL: could not create settings dir\n");
        return 1;
    }
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());

    test_one_card_per_group();
    test_b1_group_last_heard();
    test_b2_display_row();
    test_b13_profile_key_configured();
    test_titles_and_pins();
    test_orders();
    test_place_sections();
    test_nearest();
    test_edited_row_unplaced();
    test_search();
    test_search_adapter();
    test_search_stored_frequency_spellings();
    test_sort_signals();
    test_positional_rows();
    test_receiver_label_for_shared_titles();
    test_receiver_label_names_rtl_serial();
    test_receiver_label_saved_on_while_an_app_receiver_is_set();
    test_mixed_receiver_card();
    test_two_copies_of_one_site();
    test_unrelated_shared_titles_keep_their_label();
    test_shared_title_compares_the_drawn_title();
    test_shared_titles_rebuild_linearly();
    test_metadata_edit_and_hold();
    test_held_order_starts_each_section_once();
    test_place_other_sections_by_name();
    test_tie_breaks_by_key();
    test_distance_measured_once_per_fix();
    test_location_request_mark();
    test_location_mark_spent_with_other_changes();
    test_location_request_cleared();
    test_location_mark_survives_an_expiry();
    test_lapsed_fix_is_dropped_at_the_next_rebuild();
    test_reader_off_and_unheld_background();
    test_coalescing();
    test_rebuilt_after_the_rows();
    test_signals_follow_random_changes();
    test_refresh_hint();
    test_timing();

    if (g_failures > 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "saved system cards: all checks passed\n");
    return 0;
}
