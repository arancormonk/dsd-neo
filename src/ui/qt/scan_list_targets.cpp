// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <algorithm>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <iterator>
#include <string>
#include <vector>
#include "scan_list_targets.h"
#include "scan_protocol_catalog.h"
#include "session_input_qt.h"

namespace dsd_qt {
namespace {
/* @p note as it is read: the entry it is about, then the sentence. Null for none. */
QString
noteText(const dsd_session::ScanNote& note) {
    const QString sentence = session_sentence(note.message);
    return note.name.present ? to_qstring(note.name.text) + QStringLiteral(": ") + sentence : sentence;
}
} // namespace

ScanListTargets
scan_list_targets(const QVariantMap& list, const QVariantList& systems) {
    const dsd_session::BuiltScanTargets built = dsd_session::build_scan_targets(scan_targets_input(list, systems));
    ScanListTargets out;
    out.ok = built.refusal.message.id == dsd_session::MessageId::None;
    out.error = noteText(built.refusal);
    std::transform(built.warnings.begin(), built.warnings.end(), std::back_inserter(out.warnings), noteText);
    // Copied at once: a QByteArray that grows leaves the keys behind in the storage it had.
    out.csv = QByteArray(built.csv.data(), static_cast<qsizetype>(built.csv.size()));
    std::transform(built.paths.begin(), built.paths.end(), std::back_inserter(out.paths), to_qstring);
    out.firstFreqMhz = to_qstring(built.first_freq_mhz);
    out.targetHz = QList<quint32>(built.target_hz.begin(), built.target_hz.end());
    out.analog = built.analog;
    return out;
}

QString
scan_list_profile_error(const QVariantMap& list, const QVariantList& systems) {
    return noteText(dsd_session::scan_profile_refusal(scan_targets_input(list, systems)));
}

QString
scan_list_settings_error(const QVariantMap& list) {
    return session_sentence({dsd_session::scan_list_error(scan_targets_input(list, {})), {}});
}

int
scan_list_entry_analog_kind(const QVariantMap& entry, const QString& systemDecodeFlag) {
    const ScanProtocol* protocol = scan_list_entry_protocol(entry, systemDecodeFlag);
    return protocol == nullptr ? -1 : protocol->analog_kind;
}

QHash<QString, QString>
scan_list_entry_owners(const QVariantMap& list) {
    QHash<QString, QString> owners;
    if (list.value("targetSource", "entries").toString() != QStringLiteral("entries")) {
        return owners;
    }
    for (const auto& value : list.value("entries").toList()) {
        const auto entry = value.toMap();
        const QString id = entry.value("uid").toString();
        if (owners.contains(id)) {
            continue; // A uid's first entry is the one its target names.
        }
        owners.insert(id, entry.value("enabled", true).toBool() && entry.value("kind") == "system"
                              ? entry.value("systemUid").toString()
                              : QString());
    }
    return owners;
}

const ScanProtocol*
scan_list_entry_protocol(const QVariantMap& entry, const QString& systemDecodeFlag) {
    if (entry.value("kind") == "freq") {
        return scan_protocol_by_id(entry.value("protocol").toString());
    }
    return entry.value("kind") == "system" ? scan_protocol_for_flag(systemDecodeFlag) : nullptr;
}

bool
scan_list_entry_takes_keys(const QVariantMap& entry, const QString& systemDecodeFlag) {
    return dsd_session::scan_protocol_takes_keys(scan_list_entry_protocol(entry, systemDecodeFlag));
}
} // namespace dsd_qt
