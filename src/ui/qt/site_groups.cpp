// SPDX-License-Identifier: GPL-3.0-or-later
#include <QCoreApplication>
#include <QEvent>
#include <QHash>
#include <QLatin1Char>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include <functional>
#include "site_groups.h"
#include "stored_int.h"

namespace dsd_qt {
SiteInteractionGuard::SiteInteractionGuard(QObject* parent) : QObject(parent) {
    QCoreApplication::instance()->installEventFilter(this);
}

bool
SiteInteractionGuard::eventFilter(QObject* watched, QEvent* event) {
    switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::TouchBegin:
        case QEvent::KeyPress:
        case QEvent::Wheel:
        case QEvent::Shortcut: Q_EMIT interaction(); break;
        default: break;
    }
    return QObject::eventFilter(watched, event);
}

bool
site_position_valid(double lat, double lon) {
    return std::isfinite(lat) && std::isfinite(lon) && lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180
           && !(lat == 0 && lon == 0);
}

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kRadians = kPi / 180.;

// The great-circle distance on a sphere of the mean Earth radius: the fallback where Vincenty does not converge.
double
haversine_km(double lat, double lon, double siteLat, double siteLon) {
    const double a = std::sin((siteLat - lat) * kRadians / 2);
    const double b = std::sin((siteLon - lon) * kRadians / 2);
    const double h =
        std::max(0., std::min(1., a * a + std::cos(lat * kRadians) * std::cos(siteLat * kRadians) * b * b));
    return 6371.0088 * 2 * std::atan2(std::sqrt(h), std::sqrt(1 - h));
}

// The WGS84 ellipsoid.
constexpr double kWgs84A = 6378137.0;
constexpr double kWgs84F = 1 / 298.257223563;
constexpr double kWgs84B = (1 - kWgs84F) * kWgs84A;

// One iteration of Vincenty's inverse on the auxiliary sphere; the converged one gives the length.
struct VincentyPoint {
    double sinSigma = 0;
    double cosSigma = 0;
    double sigma = 0;
    double cosSqAlpha = 0;
    double cos2SigmaM = 0;
};

double
vincenty_length_km(const VincentyPoint& p) {
    const double uSq = p.cosSqAlpha * (kWgs84A * kWgs84A - kWgs84B * kWgs84B) / (kWgs84B * kWgs84B);
    const double bigA = 1 + uSq / 16384 * (4096 + uSq * (-768 + uSq * (320 - 175 * uSq)));
    const double bigB = uSq / 1024 * (256 + uSq * (-128 + uSq * (74 - 47 * uSq)));
    const double c2m = p.cos2SigmaM;
    const double deltaSigma =
        bigB * p.sinSigma
        * (c2m
           + bigB / 4
                 * (p.cosSigma * (-1 + 2 * c2m * c2m)
                    - bigB / 6 * c2m * (-3 + 4 * p.sinSigma * p.sinSigma) * (-3 + 4 * c2m * c2m)));
    return kWgs84B * bigA * (p.sigma - deltaSigma) / 1000;
}

/*
 * Vincenty's inverse on WGS84 into @p km; false where it does not converge (near-antipodal points). Convergence is an
 * absolute test on lambda, so a meridian (a zero longitude difference) needs no division by it.
 */
bool
vincenty_km(double lat, double lon, double siteLat, double siteLon, double& km) {
    double lonDiff = (siteLon - lon) * kRadians; // across the dateline the short way
    if (lonDiff > kPi) {
        lonDiff -= 2 * kPi;
    } else if (lonDiff < -kPi) {
        lonDiff += 2 * kPi;
    }
    const double tanU1 = (1 - kWgs84F) * std::tan(lat * kRadians);
    const double cosU1 = 1 / std::sqrt(1 + tanU1 * tanU1);
    const double sinU1 = tanU1 * cosU1;
    const double tanU2 = (1 - kWgs84F) * std::tan(siteLat * kRadians);
    const double cosU2 = 1 / std::sqrt(1 + tanU2 * tanU2);
    const double sinU2 = tanU2 * cosU2;
    double lambda = lonDiff;
    for (int iteration = 0; iteration < 200; ++iteration) {
        const double sinLambda = std::sin(lambda);
        const double cosLambda = std::cos(lambda);
        const double x = cosU2 * sinLambda;
        const double y = cosU1 * sinU2 - sinU1 * cosU2 * cosLambda;
        VincentyPoint p;
        p.sinSigma = std::sqrt(x * x + y * y);
        p.cosSigma = sinU1 * sinU2 + cosU1 * cosU2 * cosLambda;
        if (!(p.sinSigma > 0)) {
            km = 0;
            return p.cosSigma > 0; // the same point; else exactly antipodal
        }
        p.sigma = std::atan2(p.sinSigma, p.cosSigma);
        const double sinAlpha = cosU1 * cosU2 * sinLambda / p.sinSigma;
        p.cosSqAlpha = 1 - sinAlpha * sinAlpha;
        p.cos2SigmaM = p.cosSqAlpha > 0 ? p.cosSigma - 2 * sinU1 * sinU2 / p.cosSqAlpha : 0; // 0 on the equator
        const double c = kWgs84F / 16 * p.cosSqAlpha * (4 + kWgs84F * (4 - 3 * p.cosSqAlpha));
        const double previous = lambda;
        lambda = lonDiff
                 + (1 - c) * kWgs84F * sinAlpha
                       * (p.sigma
                          + c * p.sinSigma * (p.cos2SigmaM + c * p.cosSigma * (-1 + 2 * p.cos2SigmaM * p.cos2SigmaM)));
        if (std::fabs(lambda - previous) < 1e-12) {
            km = vincenty_length_km(p);
            return true;
        }
    }
    return false;
}
} // namespace

double
site_distance_km(double lat, double lon, double siteLat, double siteLon) {
    if (!site_position_valid(lat, lon) || !site_position_valid(siteLat, siteLon)) {
        return -1;
    }
    double km = 0;
    return vincenty_km(lat, lon, siteLat, siteLon, km) ? km : haversine_km(lat, lon, siteLat, siteLon);
}

QString
receiver_identity(const QString& source, const QString& host, int port, const QString& airspySerial,
                  const QString& rtlSerial, const QString& filePath) {
    if (source == QLatin1String("airspy")) {
        return source + QLatin1Char('|') + airspySerial.toUpper();
    }
    // An RTL-SDR's serial is matched exactly, as the decoder opens it; none keeps the plain "usb" every group key and
    // pin saved before a serial could be set was made with.
    if (source == QLatin1String("usb") && !rtlSerial.isEmpty()) {
        return source + QLatin1Char('|') + rtlSerial;
    }
    if (source == QLatin1String("rtltcp") || source == QLatin1String("tcp")) {
        return source + QLatin1Char('|') + host.trimmed().toLower() + QLatin1Char(':') + QString::number(port);
    }
    if (source == QLatin1String("udp")) {
        return source + QLatin1Char('|') + QString::number(port);
    }
    return source == QLatin1String("file") ? source + QLatin1Char('|') + filePath : source;
}

QString
receiver_identity(const QVariantMap& system) {
    return receiver_identity(
        system.value(QStringLiteral("sourceType")).toString(), system.value(QStringLiteral("host")).toString(),
        stored_int_or(system.value(QStringLiteral("port")), 0),
        system.value(QStringLiteral("airspy")).toMap().value(QStringLiteral("serial")).toString(),
        system.value(QStringLiteral("rtlSerial")).toString(), system.value(QStringLiteral("filePath")).toString());
}

bool
site_grouped(int rrSid, int rrSiteId) {
    return rrSid > 0 && rrSiteId > 0;
}

QString
site_group_key(int rrSid) {
    return QString::number(rrSid);
}

QString
site_group_key(const QVariantMap& row) {
    const int sid = row.value(QStringLiteral("rrSid")).toInt();
    if (!site_grouped(sid, row.value(QStringLiteral("rrSiteId")).toInt())) {
        return QString();
    }
    return site_group_key(sid);
}

bool
site_roam_peer(const QVariantMap& row, const QString& groupKey, const QString& receiver) {
    return !groupKey.isEmpty() && site_group_key(row) == groupKey && receiver_identity(row) == receiver;
}

bool
site_roamable(int rrSid, int rrSiteId, bool trunking, const QString& source, const QString& extraArgs) {
    // A saved start opens no SoapySDR input (SessionArgsBuilder has none), so a Soapy row is never a destination.
    const bool tunable =
        source == QLatin1String("usb") || source == QLatin1String("rtltcp") || source == QLatin1String("airspy");
    return site_grouped(rrSid, rrSiteId) && trunking && tunable && extraArgs.trimmed().isEmpty();
}

bool
site_roamable(const QVariantMap& row) {
    return site_roamable(row.value(QStringLiteral("rrSid")).toInt(), row.value(QStringLiteral("rrSiteId")).toInt(),
                         row.value(QStringLiteral("trunking")).toBool(),
                         row.value(QStringLiteral("sourceType")).toString(),
                         row.value(QStringLiteral("extraArgs")).toString());
}

QString
site_group_title(const QVariantMap& lead) {
    QString name = lead.value(QStringLiteral("name")).toString();
    const QString siteName = lead.value(QStringLiteral("siteName")).toString();
    const QString suffix = QStringLiteral(" — ") + siteName;
    if (siteName.isEmpty() || name.size() <= suffix.size() || !name.endsWith(suffix)) {
        return name;
    }
    return name.left(name.size() - suffix.size());
}

QString
receiver_label(const QString& source, const QString& host, int port, const QString& airspySerial,
               const QString& rtlSerial) {
    if (source == QLatin1String("usb")) {
        return rtlSerial.isEmpty() ? QStringLiteral("USB") : QStringLiteral("USB %1").arg(rtlSerial);
    }
    if (source == QLatin1String("rtltcp")) {
        return QStringLiteral("RTL-TCP %1:%2").arg(host.trimmed(), QString::number(port));
    }
    if (source == QLatin1String("airspy")) {
        const QString serial = airspySerial.trimmed().toUpper();
        return serial.isEmpty() ? QStringLiteral("Airspy") : QStringLiteral("Airspy %1").arg(serial);
    }
    return QString();
}

namespace {
/* A row's name in a list of its card's sites: its site name, else its own name. */
QString
site_row_name(const QVariantMap& row) {
    const QString site = row.value(QStringLiteral("siteName")).toString();
    return site.isEmpty() ? row.value(QStringLiteral("name")).toString() : site;
}
} // namespace

QString
site_receiver_text(const QString& source, const QString& host, int port, const QString& airspySerial,
                   const QString& rtlSerial, const QString& filePath) {
    if (source == QLatin1String("tcp")) {
        return QStringLiteral("TCP %1:%2").arg(host.trimmed(), QString::number(port));
    }
    if (source == QLatin1String("udp")) {
        return QStringLiteral("UDP :%1").arg(port);
    }
    if (source == QLatin1String("file")) {
        return filePath;
    }
    return receiver_label(source, host, port, airspySerial, rtlSerial);
}

QString
site_receiver_text(const QVariantMap& row) {
    return site_receiver_text(
        row.value(QStringLiteral("sourceType")).toString(), row.value(QStringLiteral("host")).toString(),
        stored_int_or(row.value(QStringLiteral("port")), 0),
        row.value(QStringLiteral("airspy")).toMap().value(QStringLiteral("serial")).toString(),
        row.value(QStringLiteral("rtlSerial")).toString(), row.value(QStringLiteral("filePath")).toString());
}

SiteLabelKey
site_label_key(const QVariantMap& row) {
    SiteLabelKey key;
    key.name = site_row_name(row);
    key.receiver = receiver_identity(row);
    key.receiverText = site_receiver_text(row);
    return key;
}

namespace {
/* What a row of a card is named apart by before labels are checked against each other: nothing, its receiver's text
 * alone, or a number in a series (counted per series key) after its receiver's text or alone. */
struct SiteSuffixPlan {
    QString base;
    QString series;
    bool numbered = false;
};

QString
site_suffix_text(const QString& base, int place) {
    // One arg() call for both: a receiver text that holds "%1" (a serial, a file path) stays as typed.
    return base.isEmpty() ? QStringLiteral("(%1)").arg(place)
                          : QStringLiteral("%1 (%2)").arg(base, QString::number(place));
}

/* The next place in @p plan's series (counted in @p places) whose label no row of the card holds or will hold:
 * none of @p taken, none of @p unnumbered. */
QString
site_next_free_suffix(const QString& name, const SiteSuffixPlan& plan, QHash<QString, int>& places,
                      const QSet<QString>& taken, const QHash<QString, int>& unnumbered) {
    QString suffix;
    QString label;
    do {
        suffix = site_suffix_text(plan.base, ++places[plan.series]);
        label = site_label_join(name, suffix);
    } while (taken.contains(label) || unnumbered.contains(label));
    return suffix;
}

QList<SiteSuffixPlan>
site_suffix_plans(const QList<SiteLabelKey>& card) {
    using Copy = QPair<QString, QString>;
    QHash<QString, int> named;
    QHash<QString, QSet<QString>> receivers;
    QHash<Copy, int> copies;
    for (const SiteLabelKey& key : card) {
        ++named[key.name];
        receivers[key.name].insert(key.receiver);
        ++copies[Copy(key.name, key.receiver)];
    }
    QList<SiteSuffixPlan> plans;
    plans.reserve(card.size());
    for (const SiteLabelKey& key : card) {
        SiteSuffixPlan plan;
        if (named.value(key.name) < 2) {
            plans.append(plan);
            continue;
        }
        // A name's rows on one receiver are one series, its rows with no receiver text another, and each
        // receiver's copies of it one more.
        if (receivers.value(key.name).size() == 1) {
            plan.series = QStringLiteral("n:") + key.name;
        } else if (key.receiverText.isEmpty()) {
            plan.series = QStringLiteral("t:") + key.name;
        } else {
            plan.base = key.receiverText;
            plan.series = QStringLiteral("r:") + key.name + QLatin1Char('\n') + key.receiver;
        }
        plan.numbered = plan.base.isEmpty() || copies.value(Copy(key.name, key.receiver)) > 1;
        plans.append(plan);
    }
    return plans;
}
} // namespace

QStringList
site_disambiguations(const QList<SiteLabelKey>& card) {
    const QList<SiteSuffixPlan> plans = site_suffix_plans(card);
    // Held before any number is given: every name a row shows as it is (taken), and every receiver label a row would
    // show without a number, with how many rows would (unnumbered). One that a single row and no name shows is that
    // row's; any other row gets a number, and a number skips every label held here or given before.
    QHash<QString, int> unnumbered;
    QSet<QString> taken;
    for (int i = 0; i < card.size(); ++i) {
        if (plans.at(i).base.isEmpty() && !plans.at(i).numbered) {
            taken.insert(card.at(i).name);
        } else if (!plans.at(i).numbered) {
            ++unnumbered[site_label_join(card.at(i).name, plans.at(i).base)];
        }
    }
    QStringList out;
    out.reserve(card.size());
    QHash<QString, int> places;
    for (int i = 0; i < card.size(); ++i) {
        const SiteSuffixPlan& plan = plans.at(i);
        const QString& name = card.at(i).name;
        if (!plan.numbered && plan.base.isEmpty()) {
            out.append(QString());
            continue;
        }
        if (!plan.numbered) {
            const QString label = site_label_join(name, plan.base);
            if (unnumbered.value(label) == 1 && !taken.contains(label)) {
                taken.insert(label);
                out.append(plan.base);
                continue;
            }
        }
        const QString suffix = site_next_free_suffix(name, plan, places, taken, unnumbered);
        taken.insert(site_label_join(name, suffix));
        out.append(suffix);
    }
    return out;
}

QString
site_disambiguation(const QList<QVariantMap>& card, int index) {
    if (index < 0 || index >= card.size()) {
        return QString();
    }
    QList<SiteLabelKey> keys;
    keys.reserve(card.size());
    for (const QVariantMap& row : card) {
        keys.append(site_label_key(row));
    }
    return site_disambiguations(keys).at(index);
}

QString
site_label_join(const QString& name, const QString& suffix) {
    if (suffix.isEmpty()) {
        return name;
    }
    return suffix.startsWith(QLatin1Char('(')) ? name + QLatin1Char(' ') + suffix
                                               : name + QStringLiteral(" · ") + suffix;
}

QString
site_disambiguated_name(const QList<QVariantMap>& card, int index) {
    if (index < 0 || index >= card.size()) {
        return QString();
    }
    return site_label_join(site_row_name(card.at(index)), site_disambiguation(card, index));
}

QVariantList
site_sibling_rows(const QVariantList& rows, int row) {
    QVariantList result;
    if (row < 0 || row >= rows.size()) {
        return result;
    }
    const QString key = site_group_key(rows[row].toMap());
    if (key.isEmpty()) {
        return result;
    }
    for (int i = 0; i < rows.size(); ++i) {
        if (site_group_key(rows[i].toMap()) == key) {
            result.append(i);
        }
    }
    return result;
}

int
site_nearest_row(const QVariantList& rows, int row, double lat, double lon) {
    return site_nearest_among(
        site_sibling_rows(rows, row), [&rows](int index) { return rows[index].toMap(); }, lat, lon);
}

int
site_nearest_among(const QVariantList& indices, const std::function<QVariantMap(int)>& rowAt, double lat, double lon) {
    int nearest = -1;
    double best = 0;
    for (const auto& index : indices) {
        const auto candidate = rowAt(index.toInt());
        if (candidate.value("avoidSite").toBool() || !candidate.value("hasSitePos").toBool()) {
            continue;
        }
        bool latOk = false;
        bool lonOk = false;
        const double siteLat = candidate.value("siteLat").toDouble(&latOk);
        const double siteLon = candidate.value("siteLon").toDouble(&lonOk);
        if (!latOk || !lonOk) {
            continue;
        }
        const double distance = site_distance_km(lat, lon, siteLat, siteLon);
        if (distance >= 0 && (nearest < 0 || distance < best)) {
            nearest = index.toInt();
            best = distance;
        }
    }
    return nearest;
}

QVariantMap
rr_provenance_cleared(const QVariantMap& row) {
    QVariantMap cleared = row;
    cleared.insert(QStringLiteral("rrSid"), 0);
    cleared.insert(QStringLiteral("rrSiteId"), 0);
    // Only the group's site chooser lifts an avoid; a site out of its group would stay avoided for good.
    cleared.insert(QStringLiteral("avoidSite"), false);
    cleared.insert(QStringLiteral("siteName"), QString());
    cleared.insert(QStringLiteral("siteLat"), 0.0);
    cleared.insert(QStringLiteral("siteLon"), 0.0);
    cleared.insert(QStringLiteral("hasSitePos"), false);
    cleared.insert(QStringLiteral("place"), QVariantMap());
    // The site's own frequencies, which let a retune within the site keep it.
    cleared.insert(QStringLiteral("rrSiteFreqsHz"), QVariantList());
    return cleared;
}

QString
site_generated_name(const QString& name, const QString& oldSite, const QString& newSite) {
    const QString separator = QStringLiteral(" — ");
    if (oldSite.isEmpty() || newSite.isEmpty() || !name.endsWith(separator + oldSite)) {
        return name;
    }
    return name.left(name.size() - oldSite.size()) + newSite;
}
} // namespace dsd_qt
