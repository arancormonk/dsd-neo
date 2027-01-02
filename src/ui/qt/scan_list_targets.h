// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_SCAN_LIST_TARGETS_H
#define DSD_NEO_UI_QT_SCAN_LIST_TARGETS_H
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <vector>

namespace dsd_session {
struct ScanProtocol;
}

namespace dsd_qt {
// No I/O or host dependency. QString copies cannot promise erasure; never display
// CSV/options or key-bearing maps. Owned UTF-8 CSV storage is erased on disposal.
struct ScanListTargets {
    ScanListTargets() = default;
    ScanListTargets(const ScanListTargets&) = delete;
    ScanListTargets& operator=(const ScanListTargets&) = delete;
    ScanListTargets(ScanListTargets&&) = default;
    ScanListTargets& operator=(ScanListTargets&&) = delete;
    bool ok = false;
    QByteArray csv;
    QString error;
    QStringList warnings;
    QStringList paths;
    QString firstFreqMhz;
    /* Issue #924: each target's frequency in Hz, in row order, so a start can check it against the receiver. */
    QList<quint32> targetHz;
    /* The analog ones among them, for the warning on a rate that cannot filter their width. */
    std::vector<dsd_session::AnalogScanTarget> analog;

    ~ScanListTargets() {
        volatile char* p = csv.data();
        for (qsizetype i = 0; i < csv.size(); ++i) {
            p[i] = 0;
        }
    }
};

/** @brief The target CSV for @p list's entries over saved @p systems, with Qt's types: dsd_session::build_scan_targets()
 * makes it and says why it cannot. */
ScanListTargets scan_list_targets(const QVariantMap& list, const QVariantList& systems);
/** Why the decryption profile of an entry of @p list that is on cannot go into a target, with the entry's name, or null
 * (dsd_session::scan_profile_refusal()). @p list and @p systems have what the profiles give, as scan_list_targets(). */
QString scan_list_profile_error(const QVariantMap& list, const QVariantList& systems);
/** Why no scan can run with the settings of @p list, an imported target file's included, or null
 * (dsd_session::scan_list_error()). */
QString scan_list_settings_error(const QVariantMap& list);
/** Issue #526: the analog demodulator (dsd_analog_demod) a scan entry runs -- a frequency entry's nfm or am protocol,
 * a saved system whose decode flags are exactly -fA or -fM, the only analog flags a scan list maps -- or -1 for a
 * digital entry. @p systemDecodeFlag is the saved system's decodeFlag for a system entry, ignored otherwise. An analog
 * entry carries no keys, talkgroups, decryption profile or modulation. */
int scan_list_entry_analog_kind(const QVariantMap& entry, const QString& systemDecodeFlag);
/** Issue #903: the saved system's uid behind each target id of scan list @p list, as the list's generated target file
 * names it, read in one pass over the entries: an id's first entry names its owner when it is an enabled saved-system
 * entry of a list of manual entries, and empty when it is a frequency entry or a disabled one. An id no entry has is
 * absent, and a list that runs an imported target file gives none. */
QHash<QString, QString> scan_list_entry_owners(const QVariantMap& list);
/** Issue #890: the protocol a scan entry runs, of the session plan's table (session_scan_protocols.h) -- a frequency
 * entry's protocol id, a saved system's decode flags @p systemDecodeFlag (scan_protocol_for_flag()) -- or nullptr for
 * one a scan list cannot map, which it refuses. */
const dsd_session::ScanProtocol* scan_list_entry_protocol(const QVariantMap& entry, const QString& systemDecodeFlag);
/** Issue #890: whether a scan entry's own decryption choice (inherit, a profile, no keys) applies to it: the editor
 * offers it only for a protocol whose row takes keys (P25, DMR, NXDN, and dPMR's scrambler), and hides it for one with
 * none of its own (YSF, D-STAR, M17, TETRA DMO, NFM, AM), whose stored choice is kept but never resolved. True for an
 * entry no protocol maps, which the list refuses anyway. */
bool scan_list_entry_takes_keys(const QVariantMap& entry, const QString& systemDecodeFlag);
} // namespace dsd_qt
#endif
