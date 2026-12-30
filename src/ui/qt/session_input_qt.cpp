// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "session_input_qt.h"

#include <QList>
#include <QMap>
#include <QMetaType>
#include <QStringView>
#include <QVariant>
#include <QVariantList>
#include <cstddef>
#include <dsd-neo/app_control/session_input.h>
#include <string>
#include <vector>

#include "app_receiver.h"
#include "stored_int.h"

namespace dsd_qt {

namespace {

dsd_session::Text
text_of(const QVariantMap& map, const char* key) {
    return to_text(map.value(key).toString());
}

dsd_session::OptionalText
optional_text(const QVariantMap& map, const char* key) {
    return {map.contains(key), text_of(map, key)};
}

dsd_session::OptionalInt
optional_int(const QVariant& stored) {
    dsd_session::OptionalInt out;
    out.valid = stored_int(stored, &out.value);
    return out;
}

dsd_session::OptionalReal
optional_real(const QVariant& stored) {
    dsd_session::OptionalReal out;
    const double value = stored.toDouble(&out.valid);
    if (out.valid) {
        out.value = value;
    }
    return out;
}

dsd_session::BiasTeeInput
bias_tee_input(const QVariant& stored) {
    dsd_session::BiasTeeInput out;
    out.is_bool = stored.typeId() == QMetaType::Bool;
    out.on = out.is_bool && stored.toBool();
    out.number = optional_int(stored);
    return out;
}

dsd_session::AirspyInput
airspy_input(const QVariantMap& airspy) {
    dsd_session::AirspyInput out;
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        out.settings[i] = optional_text(airspy, dsd_session::kAirspyKeys[i]);
    }
    out.serial_is_text = airspy.value("serial").typeId() == QMetaType::QString;
    out.gain_mode = to_text(airspy.value("gain_mode").toString().trimmed().toLower());
    return out;
}

dsd_session::TunerInput
tuner_input(const QVariantMap& map) {
    dsd_session::TunerInput out;
    out.source = text_of(map, "sourceType");
    out.source_is_text = map.value("sourceType").typeId() == QMetaType::QString;
    out.host = text_of(map, "host");
    out.port.valid = app_receiver_port_valid(map.value("port"));
    out.port.number = stored_int_or(map.value("port"), 0);
    out.rtl_serial = text_of(map, "rtlSerial");
    out.airspy = airspy_input(map.value("airspy").toMap());
    out.gain_db = optional_int(map.value("gainDb"));
    out.bandwidth_khz = optional_int(map.value("bandwidthKhz"));
    out.bias_tee = bias_tee_input(map.value("biasTee"));
    out.ppm = text_of(map, "ppm");
    out.freq_mhz = text_of(map, "freqMhz");
    out.app_receiver = map.value("appReceiver").toBool();
    return out;
}

dsd_session::RadioInput
radio_input(const QVariant& stored) {
    const QVariantMap settings = stored.toMap();
    dsd_session::RadioInput out;
    out.given = stored.isValid();
    // A QVariantHash that names a decode flag counts: typed_inputs() writes such settings back as a map before
    // radio_settings_valid() looks at their type.
    out.is_map = stored.typeId() == QMetaType::QVariantMap || settings.contains("decodeFlag");
    out.decode_flag = optional_text(settings, "decodeFlag");
    out.modulation = optional_text(settings, "modulation");
    out.modulation_number = settings.value("modulation").toInt();
    out.squelch = optional_text(settings, "squelch");
    const int known =
        (out.decode_flag.present ? 1 : 0) + (out.modulation.present ? 1 : 0) + (out.squelch.present ? 1 : 0);
    out.unknown_key = settings.size() > known;
    return out;
}

dsd_session::ProfileInput
profile_input(const QVariantMap& system) {
    dsd_session::ProfileInput out;
    out.protocol = text_of(system, "decryptionProtocol");
    out.keys_hex_csv = text_of(system, "keysHexCsvPath");
    out.keys_dec_csv = text_of(system, "keysDecCsvPath");
    out.dmr_tg_key_csv = text_of(system, "dmrTgKeyCsvPath");
    out.reference = text_of(system, "decryptionProfileRef");
    out.legacy = system.value("decryptionLegacy").toBool();
    out.dmr_tg_key_clear = system.value("dmrTgKeyClear").toBool();
    out.clear_keys = system.value("decryptionClearKeys").toBool();
    out.force = optional_int(system.value("decryptionForce"));
    for (const QString& argument : system.value("decryptionVendorArgs").toStringList()) {
        out.vendor_args.push_back(to_text(argument));
    }
    return out;
}

std::vector<dsd_session::SearchRange>
search_ranges(const QVariantList& ranges) {
    std::vector<dsd_session::SearchRange> out;
    for (const QVariant& value : ranges) {
        const QVariantMap range = value.toMap();
        dsd_session::SearchRange read;
        read.enabled = range.value("enabled").toBool();
        read.name = text_of(range, "name");
        read.start_mhz = optional_real(range.value("startMHz"));
        read.end_mhz = optional_real(range.value("endMHz"));
        out.push_back(read);
    }
    return out;
}

} // namespace

dsd_session::Text
to_text(const QString& text) {
    return text.toStdU16String();
}

QString
to_qstring(const dsd_session::Text& text) {
    // Not QString::fromStdU16String(), which drops a leading U+FEFF.
    return QStringView(text).toString();
}

dsd_session::SystemInput
system_input(const QVariantMap& system) {
    dsd_session::SystemInput out;
    out.tuner = tuner_input(system);
    out.name = text_of(system, "name");
    out.file_path = text_of(system, "filePath");
    out.hangtime = text_of(system, "hangtime");
    out.extra_args = text_of(system, "extraArgs");
    out.decode_flag = optional_text(system, "decodeFlag");
    out.trunking = system.value("trunking").toBool();
    out.channel_csv = text_of(system, "chanCsvPath");
    out.group_csv = text_of(system, "groupCsvPath");
    out.key_csv = text_of(system, "keyCsvPath");
    out.key_csv_hex = system.value("keyCsvHex").toBool();
    out.bandplan_csv = text_of(system, "p25BandplanCsvPath");
    out.source_csv = text_of(system, "srcCsvPath");
    out.key_type = text_of(system, "encKeyType");
    out.key_value = text_of(system, "encKeyValue");
    out.force_key = optional_int(system.value("encForceKey", 0));
    out.profile = profile_input(system);
    out.radio = radio_input(system.value("radioSettings"));
    out.dmr_overrides_path = text_of(system, "dmrChanOverridesPath");
    out.signal_search = system.value("signalSearch").toBool();
    out.search_ranges = search_ranges(system.value("searchRanges").toList());
    return out;
}

dsd_session::ScanListInput
scan_list_input(const QVariantMap& list) {
    dsd_session::ScanListInput out;
    out.tuner = tuner_input(list);
    out.file_path = text_of(list, "filePath");
    out.group_csv = text_of(list, "groupCsvPath");
    out.source_csv = text_of(list, "srcCsvPath");
    out.gain_text = to_text(list.value("gainDb", -1).toString());
    out.bandwidth_text = to_text(list.value("bandwidthKhz", -1).toString());
    out.bias_text = to_text(list.value("biasTee", -1).toString());
    out.dwell_ms = optional_int(list.value("defaultDwellMs"));
    out.hold_ms = optional_int(list.value("defaultHoldMs"));
    out.dwell_text = text_of(list, "defaultDwellMs");
    out.hold_text = text_of(list, "defaultHoldMs");
    out.voice_only = list.value("voiceOnly").toBool();
    out.skip_silent = list.value("skipSilent").toBool();
    return out;
}

} // namespace dsd_qt
