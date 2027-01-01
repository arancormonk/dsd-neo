// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_SITE_GROUPS_H_
#define DSD_NEO_UI_QT_SITE_GROUPS_H_
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>
#include <functional>

namespace dsd_qt {
// Observe input without consuming it, so any intervening gesture cancels a queued restart.
class SiteInteractionGuard : public QObject {
    Q_OBJECT
    QML_NAMED_ELEMENT(SiteInteractionGuard)
  public:
    explicit SiteInteractionGuard(QObject* parent = nullptr);
  Q_SIGNALS:
    void interaction();

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
};

bool site_position_valid(double lat, double lon);
/*
 * The geodesic distance on the WGS84 ellipsoid (Vincenty's inverse), or the spherical great-circle distance where
 * Vincenty does not converge (near-antipodal points only). Negative means unavailable. All distances are kilometers.
 */
double site_distance_km(double lat, double lon, double siteLat, double siteLon);
/*
 * The receiver a saved system or scan list runs on, as its argv names it: the source, then the device the source opens
 * (an Airspy by its serial, an RTL-SDR by its serial when it names one, rtl_tcp and TCP audio by host and port, UDP
 * audio by its port, a file by its path). A host is matched without case or the blanks the argv trims, an Airspy serial
 * without case, an RTL-SDR serial exactly ("usb|<serial>"; plain "usb" without one, the key rows saved before a serial
 * could be set still have). Scan lists join on it, and GPS roaming keeps to the sites saved on one (site_roam_peer()).
 */
QString receiver_identity(const QVariantMap& system);
// The same from the fields themselves (sourceType, host, port, the Airspy serial, rtlSerial, filePath), for a caller
// holding them.
QString receiver_identity(const QString& source, const QString& host, int port, const QString& airspySerial,
                          const QString& rtlSerial, const QString& filePath);
// Whether a row with these ids is a RadioReference site, and so in a site group.
bool site_grouped(int rrSid, int rrSiteId);
/*
 * The site group @p row belongs to, "<rrSid>" for a RadioReference site (site_grouped()), else empty: a system's sites
 * are one group whatever receiver each is saved on. Every view of a group (siblings, nearest, site count, cards and
 * pins) groups by this key.
 */
QString site_group_key(const QVariantMap& row);
// The key of a grouped row (site_grouped()) of system @p rrSid.
QString site_group_key(int rrSid);
/*
 * Whether @p row is a site GPS roaming may weigh for a session of group @p groupKey (site_group_key()) started from a
 * row saved on @p receiver (receiver_identity()): in that group and saved on that receiver. A site of the group on
 * another receiver is never a roaming peer. Whether it can be started is site_roamable()'s.
 */
bool site_roam_peer(const QVariantMap& row, const QString& groupKey, const QString& receiver);
/*
 * Whether GPS site roaming (#786) may start @p row: a grouped site (site_grouped()) that trunks, on a receiver it can
 * retune and a saved start can open (an RTL-SDR, rtl_tcp or an Airspy; never SoapySDR, which a saved start has no
 * input for, network audio, a file or a replay), with no extra arguments of its own. Extra arguments can override the input, the frequency, scanning or the configuration, so a row
 * with any is never a roaming destination. Roaming also needs the app-wide extra arguments (Settings) to be empty,
 * which the caller checks: this reads the row alone.
 */
bool site_roamable(const QVariantMap& row);
// The same from the fields themselves.
bool site_roamable(int rrSid, int rrSiteId, bool trunking, const QString& source, const QString& extraArgs);
/*
 * A group's name, from its lead row: the name without the " — <siteName>" an import generated, else the name as it is.
 * The card and its pin both show it.
 */
QString site_group_title(const QVariantMap& lead);
/*
 * What tells a receiver apart where a card's source line does not already say it (Util.systemMeta() names a TCP or UDP
 * source's address and a file's path): the dongle ("USB", or "USB <serial>" when the row names one, exactly as the
 * decoder matches it), an RTL-TCP server's address ("RTL-TCP <host>:<port>"), an Airspy ("Airspy", or "Airspy
 * <SERIAL>"); empty for any other source.
 */
QString receiver_label(const QString& source, const QString& host, int port, const QString& airspySerial,
                       const QString& rtlSerial);
/*
 * Saved row @p row's receiver_label(), or for network audio and a file what its source line says of the source
 * ("TCP <host>:<port>", "UDP :<port>", the file's path); empty for any other source.
 */
QString site_receiver_text(const QVariantMap& row);
// The same from the fields themselves (sourceType, host, port, the Airspy serial, rtlSerial, filePath).
QString site_receiver_text(const QString& source, const QString& host, int port, const QString& airspySerial,
                           const QString& rtlSerial, const QString& filePath);

/* What site_disambiguations() reads of a row: its name in a list of its card's sites (its siteName, else its name),
 * its receiver_identity(), its site_receiver_text(), and whether the terminal program made it. */
struct SiteLabelKey {
    QString name;
    QString receiver;
    QString receiverText;
    bool terminal = false;
};

SiteLabelKey site_label_key(const QVariantMap& row);
/*
 * What names each row of @p card (the rows of one card, in row order) apart from the card's other rows of the same
 * name, in one pass: empty for a name no other row has. Rows of one name all saved on one receiver are numbered in row
 * order ("(1)", "(2)"). Rows of one name on several receivers are named by their receiver ("USB", "RTL-TCP
 * <host>:<port>", for network audio and a file its source), and copies on one receiver by that receiver and their
 * place among the copies on it ("USB (1)", "USB (2)"); a row whose receiver has no text is numbered among the rows of
 * its name that have none ("(1)"). Labels (site_label_join()) never collide: a receiver label that a site's own name
 * or another row also reads as is numbered too, and a number skips any label the card already shows, a site's name
 * ("North (1)") or a receiver that reads like it included, so "North", "North", "North (1)" read "North (2)",
 * "North (3)", "North (1)". Every label of the card's rows is so unique, and the same for the same rows in the same
 * order.
 *
 * Of several copies on one receiver the only one that the terminal program made says so ("from the terminal", "USB, from
 * the terminal"), and the others are named as if it were not there.
 */
QStringList site_disambiguations(const QList<SiteLabelKey>& card);
// Row @p index of @p card's site_disambiguations() entry; empty for an index out of range.
QString site_disambiguation(const QList<QVariantMap>& card, int index);
// @p name with @p suffix (a site_disambiguations() entry): "<name> (2)", "<name> · <receiver>", or @p name alone.
QString site_label_join(const QString& name, const QString& suffix);
/*
 * Row @p index of @p card as a list names it: its siteName (else its name), then its site_disambiguation(), as
 * "<name> · <receiver>" or "<name> (2)" (site_label_join()).
 */
QString site_disambiguated_name(const QList<QVariantMap>& card, int index);
// The rows of @p row's group (site_group_key()) in row order; empty for a row in no group.
QVariantList site_sibling_rows(const QVariantList& rows, int row);
int site_nearest_row(const QVariantList& rows, int row, double lat, double lon);
/*
 * The row of @p indices nearest to @p lat, @p lon that is not avoided and has a valid position, reading each row's
 * fields through @p rowAt; -1 when none can be ranked.
 */
int site_nearest_among(const QVariantList& indices, const std::function<QVariantMap(int)>& rowAt, double lat,
                       double lon);
/*
 * @p row with every piece of RadioReference provenance and geography cleared: rrSid, rrSiteId, avoidSite, siteName,
 * siteLat, siteLon, hasSitePos, place and rrSiteFreqsHz. The one rule for a row whose tuning, files or library file no longer
 * describe the site it was imported from.
 */
QVariantMap rr_provenance_cleared(const QVariantMap& row);
/*
 * A name generated from a site, "base — oldSite", renamed to "base — newSite"; any other name, or a site name
 * that is empty on either side, comes back as it is.
 */
QString site_generated_name(const QString& name, const QString& oldSite, const QString& newSite);
} // namespace dsd_qt
#endif
