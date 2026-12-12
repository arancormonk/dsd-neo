// SPDX-License-Identifier: GPL-3.0-or-later
#include <QCoreApplication>
#include <QDir>
#include <QList>
#include <QMap>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>
#include "../test_support/qt_test_paths.h"
#include "saved_systems_model.h"
#include "site_groups.h"

namespace {

int g_failures = 0;

void
check(bool ok, const char* label) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        ++g_failures;
    }
}

/* One RadioReference system saved for several receivers is one group, whatever receiver each site is saved on; GPS
 * roaming tells the receivers apart as a scan list does (site_roam_peer()): a USB dongle, an rtl_tcp server by host
 * (any case, blanks trimmed) and port, an Airspy by serial. */
void
check_receiver_groups() {
    dsd_qt::SavedSystemsModel model;
    while (model.count() > 0 && model.remove(0)) {}
    const auto site = [&model](int siteId, double lat, const QVariantMap& receiver) {
        QVariantMap row{
            {"name", "SARA"}, {"rrSid", 20},      {"rrSiteId", siteId}, {"siteName", QString::number(siteId)},
            {"siteLat", lat}, {"siteLon", -91.0}, {"hasSitePos", true}, {"freqMhz", QString::number(850 + siteId)}};
        for (auto it = receiver.cbegin(); it != receiver.cend(); ++it) {
            row.insert(it.key(), it.value());
        }
        return model.add(row);
    };
    const QVariantMap usb{{"sourceType", "usb"}};
    // Rows 0..5: USB, rtl_tcp "A " and "a" on one port, Airspy B1 and B2, USB again.
    check(site(1, 42.0, usb) && site(2, 41.1, {{"sourceType", "rtltcp"}, {"host", "A "}, {"port", 1234}})
              && site(3, 40.0, {{"sourceType", "rtltcp"}, {"host", "a"}, {"port", 1234}})
              && site(4, 41.0, {{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "B1"}}}})
              && site(5, 41.0, {{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "B2"}}}})
              && site(6, 41.5, usb),
          "receivers: add the sites");
    const QVariantList all{0, 1, 2, 3, 4, 5};
    check(model.siblingRows(0) == all && model.siblingRows(3) == all && model.siteCount(5) == 6,
          "receivers: every receiver's sites are one group");
    const auto peers = [&model](int of) {
        QVariantList rows;
        for (int row = 0; row < model.count(); ++row) {
            if (dsd_qt::site_roam_peer(model.get(row), model.groupKey(of), model.receiverIdentity(of))) {
                rows.append(row);
            }
        }
        return rows;
    };
    check(peers(0) == QVariantList({0, 5}), "receivers: a USB site's roaming peers are the USB sites");
    check(peers(1) == QVariantList({1, 2}) && peers(2) == QVariantList({1, 2}),
          "receivers: one rtl_tcp server, its host in any case and blanks trimmed");
    check(peers(3) == QVariantList{3} && peers(4) == QVariantList{4}, "receivers: two Airspy serials are two");
    check(!dsd_qt::site_roam_peer(model.get(0), QString(), model.receiverIdentity(0))
              && !dsd_qt::site_roam_peer(model.get(0), QStringLiteral("21"), model.receiverIdentity(0)),
          "receivers: no peer of no group or another group");
    check(model.receiverIdentity(1) == "rtltcp|a:1234" && model.receiverIdentity(-1).isEmpty()
              && model.receiverIdentity(model.count()).isEmpty(),
          "receivers: the model names a row's receiver");
    // The rtl_tcp site at 41.1 is the closest to the fix, on any receiver.
    check(model.nearestRow(0, 41.1, -91) == 1 && model.nearestRow(3, 41.1, -91) == 1,
          "receivers: nearest ranks every site of the group");
    QVariantList maps;
    for (int row = 0; row < model.count(); ++row) {
        maps.append(model.get(row));
    }
    check(dsd_qt::site_sibling_rows(maps, 0) == model.siblingRows(0)
              && dsd_qt::site_sibling_rows(maps, 1) == model.siblingRows(1)
              && dsd_qt::site_nearest_row(maps, 0, 41.1, -91) == 1,
          "receivers: the field-map helpers group as the model does");
    // The model keys a row from its fields as site_group_key() keys its field map.
    check(model.add({{"name", "Manual"}, {"sourceType", "file"}, {"filePath", "/x.wav"}})
              && model.add({{"name", "Replay"},
                            {"rrSid", 20},
                            {"rrSiteId", 7},
                            {"sourceType", "file"},
                            {"filePath", "/x/Cap.wav"}})
              && model.add({{"name", "UDP"}, {"rrSid", 20}, {"rrSiteId", 8}, {"sourceType", "udp"}, {"port", 7355}}),
          "receivers: add rows of other sources");
    bool same = model.groupKey(-1).isEmpty() && model.groupKey(model.count()).isEmpty();
    for (int row = 0; row < model.count(); ++row) {
        same = same && model.groupKey(row) == dsd_qt::site_group_key(model.get(row));
    }
    check(same && model.groupKey(6).isEmpty() && model.groupKey(7) == "20" && model.groupKey(8) == "20",
          "receivers: the model's key is site_group_key() of its row");
    while (model.count() > 0 && model.remove(0)) {}
}

/* An RTL-SDR chosen by serial is a receiver of its own: matched exactly (case kept, as the decoder opens it), while a
 * dongle with no serial keeps the plain "usb" identity rows saved before the field existed have. The group is the
 * system on every dongle; roaming keeps to one. */
void
check_rtl_serial_groups() {
    using dsd_qt::receiver_identity;
    check(receiver_identity({{"sourceType", "usb"}, {"rtlSerial", ""}}) == "usb", "receiver: USB with no serial");
    check(receiver_identity({{"sourceType", "usb"}, {"rtlSerial", "00000001"}}) == "usb|00000001",
          "receiver: USB by serial");
    check(receiver_identity({{"sourceType", "usb"}, {"rtlSerial", "abc"}})
              != receiver_identity({{"sourceType", "usb"}, {"rtlSerial", "ABC"}}),
          "receiver: RTL-SDR serials differ by case");
    check(receiver_identity({{"sourceType", "usb"}, {"rtlSerial", " A"}}) == "usb| A",
          "receiver: an RTL-SDR serial is never trimmed");
    check(receiver_identity({{"sourceType", "rtltcp"}, {"host", "h"}, {"port", 1}, {"rtlSerial", "abc"}})
              == "rtltcp|h:1",
          "receiver: rtl_tcp ignores an RTL-SDR serial");

    dsd_qt::SavedSystemsModel model;
    while (model.count() > 0 && model.remove(0)) {}
    const auto site = [&model](int siteId, const QVariantMap& receiver) {
        QVariantMap row{
            {"name", "SARA"}, {"rrSid", 20}, {"rrSiteId", siteId}, {"freqMhz", QString::number(850 + siteId)}};
        for (auto it = receiver.cbegin(); it != receiver.cend(); ++it) {
            row.insert(it.key(), it.value());
        }
        return model.add(row);
    };
    // Rows 0..4: no serial, "abc", "ABC", "abc" again, and a row saved before the field existed.
    check(site(1, {{"sourceType", "usb"}, {"rtlSerial", ""}}) && site(2, {{"sourceType", "usb"}, {"rtlSerial", "abc"}})
              && site(3, {{"sourceType", "usb"}, {"rtlSerial", "ABC"}})
              && site(4, {{"sourceType", "usb"}, {"rtlSerial", "abc"}}) && site(5, {{"sourceType", "usb"}}),
          "rtl serial: add the sites");
    check(model.receiverIdentity(0) == "usb" && model.receiverIdentity(4) == "usb",
          "rtl serial: no serial keeps the legacy receiver");
    check(model.receiverIdentity(1) == "usb|abc" && model.receiverIdentity(2) == "usb|ABC",
          "rtl serial: the receiver names it");
    check(model.groupKey(0) == "20" && model.groupKey(1) == "20" && model.groupKey(2) == "20"
              && model.siblingRows(2) == QVariantList({0, 1, 2, 3, 4}),
          "rtl serial: every dongle's sites are one group");
    const auto peer = [&model](int row, int of) {
        return dsd_qt::site_roam_peer(model.get(row), model.groupKey(of), model.receiverIdentity(of));
    };
    check(peer(4, 0) && peer(3, 1) && !peer(2, 1) && !peer(1, 0) && !peer(2, 3),
          "rtl serial: each serial roams apart, case-distinct");
    check(model.get(1).value("rtlSerial").toString() == "abc", "rtl serial: the model keeps it as stored");
    while (model.count() > 0 && model.remove(0)) {}
}

/* The receiver and group keys as written, and a group's title. */
void
check_keys_and_titles() {
    using dsd_qt::receiver_identity;
    using dsd_qt::site_group_key;
    using dsd_qt::site_group_title;
    check(receiver_identity({{"sourceType", "usb"}, {"host", "x"}, {"port", 1}}) == "usb", "receiver: USB");
    check(receiver_identity({{"sourceType", "rtltcp"}, {"host", " Radio.Lan "}, {"port", 1234}})
              == "rtltcp|radio.lan:1234",
          "receiver: rtl_tcp host and port");
    check(receiver_identity({{"sourceType", "tcp"}, {"host", "h"}, {"port", "7355"}}) == "tcp|h:7355",
          "receiver: TCP audio, a port stored as text");
    check(receiver_identity({{"sourceType", "udp"}, {"port", 7355}}) == "udp|7355", "receiver: UDP by port");
    check(receiver_identity({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "a1b2"}}}}) == "airspy|A1B2",
          "receiver: Airspy by serial, any case");
    check(receiver_identity({{"sourceType", "file"}, {"filePath", "/x/Cap.wav"}}) == "file|/x/Cap.wav",
          "receiver: a file by its path, case kept");
    const QVariantMap usbSite{{"sourceType", "usb"}, {"rrSid", 20}, {"rrSiteId", 1}};
    check(site_group_key(usbSite) == "20" && site_group_key(20) == "20", "group key: the system alone");
    QVariantMap tcpSite = usbSite;
    tcpSite["sourceType"] = "rtltcp";
    tcpSite["host"] = "192.0.2.10";
    tcpSite["port"] = 1234;
    check(site_group_key(tcpSite) == site_group_key(usbSite), "group key: any receiver");
    QVariantMap noSite = usbSite;
    noSite["rrSiteId"] = 0;
    QVariantMap noSystem = usbSite;
    noSystem["rrSid"] = 0;
    check(site_group_key(noSite).isEmpty() && site_group_key(noSystem).isEmpty(), "group key: none without both ids");

    const auto title = [](const QString& name, const QString& siteName) {
        return site_group_title({{"name", name}, {"siteName", siteName}});
    };
    check(title(QStringLiteral("SARA — Johnson Simulcast"), "Johnson Simulcast") == "SARA",
          "title: the generated site suffix goes");
    check(title("My SARA", "Johnson Simulcast") == "My SARA", "title: a custom name stays");
    check(title(QStringLiteral("SARA — Polk"), "Johnson Simulcast") == QStringLiteral("SARA — Polk"),
          "title: only the lead's own site name");
    check(title(QStringLiteral("SARA - Johnson"), "Johnson") == QStringLiteral("SARA - Johnson")
              && title(QStringLiteral("SARA — Johnson "), "Johnson") == QStringLiteral("SARA — Johnson "),
          "title: only the exact separator, at the very end");
    check(title(QStringLiteral("SARA — "), "") == QStringLiteral("SARA — "), "title: no site name, no cut");
    check(title(QStringLiteral(" — Johnson"), "Johnson") == QStringLiteral(" — Johnson"),
          "title: never cut to nothing");
}

/*
 * Reference geodesic distances on WGS84 (GeographicLib, Karney's algorithm), generated once and pinned here, in km.
 * Each is the distance from the first point to the second.
 */
struct GeodesicCase {
    const char* label;
    double lat;
    double lon;
    double siteLat;
    double siteLon;
    double km;
};

constexpr double kMillimeterKm = 1e-6;

constexpr GeodesicCase kGeodesicCases[] = {
    {"WGS84 meridian", 10, 20, 11, 20, 110.611186562},
    {"WGS84 equator", 0, 20, 0, 21, 111.319490793},
    {"WGS84 coincident", 10, 20, 10, 20, 0},
    {"WGS84 at the pole", 90, 0, 89, 20, 111.693864914},
    {"WGS84 over the pole", 89.5, 20, 89.5, -160, 111.693950897},
    {"WGS84 near the pole", 89.2, 20, 89.6, 110, 99.901427378},
    {"WGS84 near the south pole", -90, 20, -89.5, -100, 55.846975448},
    {"WGS84 across the dateline", 10, 179.6, 10.2, -179.7, 79.849410112},
    {"WGS84 from the dateline", 10, 180, 10, -179.5, 54.819676789},
    {"WGS84 reversal east", 0, 30, 0, 30.896, 99.742263751},
    {"WGS84 reversal north", 0, 30, 0.9, 30, 99.516930425},
    // Near-antipodal, but it converges (after 182 iterations): still the ellipsoid, not the fallback.
    {"WGS84 near-antipodal converging", 0, 10, 0.5, -170.5, 19936.288578965},
};

void
check_geodesy() {
    using dsd_qt::site_distance_km;
    for (const GeodesicCase& c : kGeodesicCases) {
        check(std::abs(site_distance_km(c.lat, c.lon, c.siteLat, c.siteLon) - c.km) <= kMillimeterKm, c.label);
        check(std::abs(site_distance_km(c.siteLat, c.siteLon, c.lat, c.lon) - c.km) <= kMillimeterKm, c.label);
    }
    /* Vincenty does not converge here: the spherical distance (R = 6371.0088 km) stands in, within the sphere's error
     * of the geodesic (GeographicLib: 19944.127420750 km; exactly antipodal: 20003.931458625 km). */
    const double nearAntipodal = site_distance_km(0, 10, 0.5, -170.3);
    check(std::abs(nearAntipodal - 19950.277343497) <= kMillimeterKm
              && std::abs(nearAntipodal - 19944.127420750) <= 19944.127420750 * 0.006,
          "near-antipodal falls back to the sphere");
    const double antipodal = site_distance_km(10, 20, -10, -160);
    check(std::abs(antipodal - 20015.114307777) <= kMillimeterKm
              && std::abs(antipodal - 20003.931458625) <= 20003.931458625 * 0.006,
          "exactly antipodal falls back to the sphere");
    /* The sphere ranks (0, 30.896) first from (0, 30), at 99.631 km against 100.076 km; on the ellipsoid (0.9, 30) is
     * nearer. */
    const QVariantList indices{0, 1};
    const QList<QVariantMap> sites{
        {{"siteLat", 0.0}, {"siteLon", 30.896}, {"hasSitePos", true}},
        {{"siteLat", 0.9}, {"siteLon", 30.0}, {"hasSitePos", true}},
    };
    check(dsd_qt::site_nearest_among(
              indices, [&sites](int index) { return sites.at(index); }, 0, 30)
              == 1,
          "WGS84 orders the nearer site first");
}

/* #786: a row GPS roaming may start is a grouped site that trunks, on a receiver it can retune, with no extra options
 * of its own; the model answers the same for its rows, and nothing else (the app-wide options are the caller's). */
void
check_roamable() {
    using dsd_qt::site_roamable;
    const QVariantMap base{{"name", "Valley — Hill"}, {"rrSid", 7},          {"rrSiteId", 70},
                           {"trunking", true},        {"sourceType", "usb"}, {"freqMhz", "851.0125"}};
    check(site_roamable(base), "roamable: a grouped trunking site on an RTL-SDR");
    for (const char* source : {"rtltcp", "airspy"}) {
        QVariantMap row = base;
        row["sourceType"] = source;
        check(site_roamable(row), "roamable: rtl_tcp and Airspy retune too");
    }
    for (const char* source : {"tcp", "udp", "file", ""}) {
        QVariantMap row = base;
        row["sourceType"] = source;
        check(!site_roamable(row), "roamable: network audio, a file or a replay cannot retune");
    }
    QVariantMap soapy = base;
    soapy["sourceType"] = "soapy";
    check(!site_roamable(soapy), "roamable: a saved SoapySDR row cannot be started, so never");
    QVariantMap row = base;
    row["trunking"] = false;
    check(!site_roamable(row), "roamable: trunking off");
    row = base;
    row["extraArgs"] = "-i rtl:0:851.0125";
    check(!site_roamable(row), "roamable: any extra option of its own");
    row["extraArgs"] = "  ";
    check(site_roamable(row), "roamable: blank extra options are none");
    row = base;
    row["rrSiteId"] = 0;
    check(!site_roamable(row), "roamable: a row in no site group");
    row = base;
    row["rrSid"] = 0;
    check(!site_roamable(row), "roamable: no RadioReference system");

    dsd_qt::SavedSystemsModel model;
    while (model.count() > 0 && model.remove(0)) {}
    model.add(base);
    QVariantMap other = base;
    other["rrSiteId"] = 71;
    other["extraArgs"] = "-Y";
    model.add(other);
    check(model.roamable(0) && !model.roamable(1), "roamable: the model reads each row's own fields");
    check(!model.roamable(-1) && !model.roamable(2), "roamable: out of range");
    check(model.groupRows(model.groupKey(0)) == QVariantList({0, 1}) && model.groupRows(QString()).isEmpty(),
          "groupRows: the rows of a key, none for no key");
    while (model.count() > 0 && model.remove(0)) {}
}

/* A site is named apart from the card's other sites of its name: by its receiver, by the source of network audio or a
 * file, and by its place in row order among copies saved on one receiver. A name the card holds once needs nothing. */
void
check_disambiguation() {
    using dsd_qt::site_disambiguated_name;
    using dsd_qt::site_disambiguation;
    const auto row = [](const QString& site, const QVariantMap& receiver) {
        QVariantMap out{{"name", "Valley"}, {"siteName", site}, {"rrSid", 7}, {"rrSiteId", 1}};
        for (auto it = receiver.cbegin(); it != receiver.cend(); ++it) {
            out.insert(it.key(), it.value());
        }
        return out;
    };
    const QVariantMap usb{{"sourceType", "usb"}};
    const QList<QVariantMap> card{
        row("North", usb),
        row("North", {{"sourceType", "rtltcp"}, {"host", " 192.0.2.10 "}, {"port", 1234}}),
        row("South", usb),
        row("South", usb),
        row("East", {{"sourceType", "tcp"}, {"host", "192.0.2.20"}, {"port", 7355}}),
        row("East", {{"sourceType", "file"}, {"filePath", "/x/East.wav"}}),
        row("West", {{"sourceType", "usb"}, {"rtlSerial", "abc"}}),
        row("Hill", {{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "a1b2"}}}}),
        row("Hill", {{"sourceType", "usb"}, {"rtlSerial", "abc"}}),
        row("", usb),
    };
    check(site_disambiguation(card, 0) == "USB" && site_disambiguation(card, 1) == "RTL-TCP 192.0.2.10:1234",
          "disambiguation: two receivers name theirs");
    check(site_disambiguation(card, 2) == "(1)" && site_disambiguation(card, 3) == "(2)",
          "disambiguation: copies on one receiver go by row order");
    check(site_disambiguation(card, 4) == "TCP 192.0.2.20:7355" && site_disambiguation(card, 5) == "/x/East.wav",
          "disambiguation: network audio and a file name their source");
    check(site_disambiguation(card, 7) == "Airspy A1B2" && site_disambiguation(card, 8) == "USB abc",
          "disambiguation: serials as the card shows them");
    check(site_disambiguation(card, 6).isEmpty() && site_disambiguation(card, 9).isEmpty(),
          "disambiguation: a name the card holds once needs nothing");
    check(site_disambiguation(card, -1).isEmpty() && site_disambiguation(card, 10).isEmpty(),
          "disambiguation: out of range");
    // Copies of one name on several receivers: each copy by its receiver and its place on it, so no two rows of the
    // card read alike; a receiver with no text numbers its copies among the name's rows with none.
    const QVariantMap rtltcp{{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}};
    const QVariantMap soapy{{"sourceType", "soapy"}};
    const QList<QVariantMap> copies{row("North", usb),    row("North", rtltcp), row("North", usb),
                                    row("North", rtltcp), row("North", soapy),  row("North", soapy)};
    QStringList labels;
    for (int i = 0; i < copies.size(); ++i) {
        labels.append(site_disambiguated_name(copies, i));
    }
    check(labels
              == QStringList({"North · USB (1)", "North · RTL-TCP 192.0.2.10:1234 (1)", "North · USB (2)",
                              "North · RTL-TCP 192.0.2.10:1234 (2)", "North (1)", "North (2)"}),
          "disambiguation: copies on several receivers read apart");
    // A generated label never takes a name the card already shows, nor another generated label: a numbered copy
    // skips the number a site's own name (or a serial that reads like one) holds, in row order.
    const auto labelsOf = [](const QList<QVariantMap>& rows) {
        QStringList out;
        for (int i = 0; i < rows.size(); ++i) {
            out.append(site_disambiguated_name(rows, i));
        }
        return out;
    };
    check(labelsOf({row("North", usb), row("North", usb), row("North (2)", usb)})
              == QStringList({"North (1)", "North (3)", "North (2)"}),
          "disambiguation: a copy's number skips a name the card holds");
    check(labelsOf({row("North", usb), row("North", usb), row("North (1)", usb)})
              == QStringList({"North (2)", "North (3)", "North (1)"}),
          "disambiguation: from the first number on");
    check(labelsOf({row("North", usb), row("North", usb), row("North", {{"sourceType", "usb"}, {"rtlSerial", "(1)"}})})
              == QStringList({"North · USB (2)", "North · USB (3)", "North · USB (1)"}),
          "disambiguation: a copy's number skips a receiver that reads like it");
    check(labelsOf({row("North", usb), row("North", rtltcp), row("North · USB", usb)})
              == QStringList({"North · USB (1)", "North · RTL-TCP 192.0.2.10:1234", "North · USB"}),
          "disambiguation: a receiver label a site's own name holds is numbered");
    check(labelsOf({row("North", {{"sourceType", "usb"}, {"rtlSerial", "rack%1"}}),
                    row("North", {{"sourceType", "usb"}, {"rtlSerial", "rack%1"}}), row("North", rtltcp)})
              == QStringList({"North · USB rack%1 (1)", "North · USB rack%1 (2)", "North · RTL-TCP 192.0.2.10:1234"}),
          "disambiguation: a receiver text with a placeholder in it stays as typed");
    check(site_disambiguated_name(card, 1) == QStringLiteral("North · RTL-TCP 192.0.2.10:1234")
              && site_disambiguated_name(card, 3) == "South (2)" && site_disambiguated_name(card, 6) == "West"
              && site_disambiguated_name(card, 9) == "Valley" && site_disambiguated_name(card, 10).isEmpty(),
          "disambiguation: the name with it, a row with no site name by its own");

    dsd_qt::SavedSystemsModel model;
    while (model.count() > 0 && model.remove(0)) {}
    QVariantMap north = card.at(0);
    north["freqMhz"] = "851.0125";
    QVariantMap copy = north;
    copy["rrSiteId"] = 2;
    QVariantMap tcp = card.at(1);
    tcp["freqMhz"] = "851.0125";
    check(model.add(north) && model.add({{"name", "Loose"}, {"freqMhz", "852"}}) && model.add(copy) && model.add(tcp),
          "disambiguation: add the rows");
    const auto uid = [&model](int at) { return model.get(at).value("uid").toString(); };
    check(model.siteDisambiguation(uid(0)) == "USB (1)" && model.siteDisambiguation(uid(2)) == "USB (2)"
              && model.siteDisambiguation(uid(3)) == "RTL-TCP 192.0.2.10:1234",
          "disambiguation: the model reads the card of the row");
    check(model.siteLabel(uid(2)) == "North · USB (2)" && model.siteLabel(uid(1)) == "Loose"
              && model.siteDisambiguation(uid(1)).isEmpty(),
          "disambiguation: a row in no group is its own card");
    check(model.siteLabel(QStringLiteral("gone")).isEmpty() && model.siteDisambiguation(QString()).isEmpty(),
          "disambiguation: an unknown uid names nothing");
    check(model.receiverLabel(uid(0)) == "USB" && model.receiverLabel(uid(3)) == "RTL-TCP 192.0.2.10:1234"
              && model.receiverLabel(QStringLiteral("gone")).isEmpty(),
          "receiver label: every row's receiver, needed or not");
    check(dsd_qt::site_receiver_text(card.at(4)) == "TCP 192.0.2.20:7355"
              && dsd_qt::site_receiver_text(card.at(5)) == "/x/East.wav"
              && dsd_qt::site_receiver_text(card.at(7)) == "Airspy A1B2",
          "receiver label: network audio and a file name their source");
    while (model.count() > 0 && model.remove(0)) {}
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    app.setOrganizationName("dsd-neo-test");
    app.setApplicationName(QString("site-groups-%1").arg(app.applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dir).removeRecursively();
    using namespace dsd_qt;
    check_geodesy();
    check(site_distance_km(0, 0, 42, -91) < 0, "missing coordinate sentinel");
    check(site_distance_km(91, 0, 42, -91) < 0, "latitude range");
    check(site_distance_km(41, std::numeric_limits<double>::quiet_NaN(), 42, -91) < 0, "finite coordinates");
    SavedSystemsModel model;
    QVariantMap north{{"name", "North"}, {"rrSid", 12},      {"rrSiteId", 16863},  {"siteName", "North"},
                      {"siteLat", 42.0}, {"siteLon", -91.0}, {"hasSitePos", true}, {"freqMhz", "851"}};
    model.add(north);
    auto south = north;
    south["rrSiteId"] = 48391;
    south["siteLat"] = 41.;
    model.add(south);
    model.add({{"name", "Manual"}});
    model.add({{"rrSid", 12}, {"name", "Legacy"}});
    check(model.siteCount(0) == 2 && model.siblingRows(2).isEmpty() && model.siblingRows(3).isEmpty(),
          "only site provenance groups");
    check(model.nearestRow(0, 41.1, -91) == 1, "nearest sibling");
    model.setAvoidSite(1, true);
    check(model.nearestRow(0, 41.1, -91) == 0, "avoided site skipped");
    SavedSystemsModel reload;
    check(reload.get(1).value("avoidSite").toBool() && reload.siteCount(0) == 2, "avoid and grouping persist");
    model.update(0, {{"hasSitePos", false}});
    check(model.nearestRow(0, 41.1, -91) == -1, "no eligible site");
    model.update(1, {{"name", "Rename"}});
    check(model.siteCount(1) == 2, "rename retains provenance");
    model.update(1, {{"freqMhz", "852"}});
    check(model.get(1).value("rrSid").toInt() == 0 && model.get(1).value("rrSiteId").toInt() == 0,
          "tuning edit clears provenance");

    const QVariantMap cleared = rr_provenance_cleared(north);
    check(cleared.value("rrSid").toInt() == 0 && cleared.value("rrSiteId").toInt() == 0
              && !cleared.value("avoidSite").toBool() && cleared.value("siteName").toString().isEmpty()
              && std::abs(cleared.value("siteLat").toDouble()) < 1e-9
              && std::abs(cleared.value("siteLon").toDouble()) < 1e-9 && !cleared.value("hasSitePos").toBool()
              && cleared.contains("place") && cleared.value("place").toMap().isEmpty(),
          "provenance cleared: every RadioReference key, present and empty");
    check(cleared.value("name") == "North" && cleared.value("freqMhz") == "851", "provenance cleared: the rest kept");
    check(site_generated_name(QStringLiteral("SARA — Old"), "Old", "New") == QStringLiteral("SARA — New"),
          "generated name follows its site");
    check(site_generated_name(QStringLiteral("My SARA"), "Old", "New") == QStringLiteral("My SARA"),
          "a custom name stays");
    check(site_generated_name(QStringLiteral("SARA Old"), "Old", "New") == QStringLiteral("SARA Old"),
          "only the generated separator counts");
    check(site_generated_name(QStringLiteral("SARA — Old"), "", "New") == QStringLiteral("SARA — Old")
              && site_generated_name(QStringLiteral("SARA — Old"), "Old", "") == QStringLiteral("SARA — Old"),
          "an empty site name renames nothing");

    check_receiver_groups();
    check_keys_and_titles();
    check_rtl_serial_groups();
    check_roamable();
    check_disambiguation();
    QDir(dir).removeRecursively();
    return g_failures ? 1 : 0;
}
