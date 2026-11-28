// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "app_receiver.h"

#include <QByteArray>
#include <QChar>
#include <QLatin1String>
#include <QMetaType>
#include <QRegularExpression>
#include <QtGlobal>
#include <cmath>

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/input_spec.h>

#include "stored_int.h"

namespace dsd_qt {

namespace {

constexpr int kPortMax = 65535;

/* Whether @p port holds a decimal whole number from 1 to 65535: text only digits, a number only a whole one. A bool
   is no port. */
bool
port_valid(const QVariant& port) {
    const int type = port.typeId();
    if (type == QMetaType::QString || type == QMetaType::QByteArray) {
        // Decimal digits, any number of them ("001234" is 1234), converted with a check: one past range is no port.
        static const QRegularExpression digits(QStringLiteral("^[0-9]+$"));
        const QString text = port.toString().trimmed();
        bool ok = false;
        const qulonglong value = digits.match(text).hasMatch() ? text.toULongLong(&ok) : 0U;
        return ok && value >= 1U && value <= static_cast<qulonglong>(kPortMax);
    }
    if (type == QMetaType::Double || type == QMetaType::Float) {
        const double value = port.toDouble();
        return std::isfinite(value) && std::fabs(value - std::round(value)) < 1e-9 && value >= 1.0
               && value <= static_cast<double>(kPortMax);
    }
    if (type == QMetaType::Bool || !port.isValid()) {
        return false;
    }
    int value = 0;
    return stored_int(port, &value) && value >= 1 && value <= kPortMax;
}

/* Whether @p value is absent or text: a field that is anything else (a map, a list) names no receiver, where read as
   text it would be empty, any device (gate r2 G1). */
bool
text_or_absent(const QVariant& value) {
    return !value.isValid() || value.typeId() == QMetaType::QString;
}

/* Whether @p kind is one Settings offers. */
bool
kind_known(const QString& kind) {
    return kind.isEmpty() || kind == QLatin1String("usb") || kind == QLatin1String("airspy")
           || kind == QLatin1String("rtltcp");
}

} // namespace

const QStringList&
app_receiver_airspy_keys() {
    static const QStringList keys{
        QStringLiteral("serial"),           QStringLiteral("sample_rate"),    QStringLiteral("gain_mode"),
        QStringLiteral("sensitivity_gain"), QStringLiteral("linearity_gain"), QStringLiteral("lna_gain"),
        QStringLiteral("mixer_gain"),       QStringLiteral("vga_gain"),       QStringLiteral("lna_agc"),
        QStringLiteral("mixer_agc"),        QStringLiteral("bias_tee")};
    return keys;
}

bool
app_receiver_rtl_serial_valid(const QString& serial) {
    if (serial.contains(QChar(u'\0'))) {
        return false;
    }
    const QByteArray bytes = serial.toUtf8();
    return dsd_rtl_serial_is_valid(bytes.constData()) != 0;
}

bool
app_receiver_airspy_serial_valid(const QString& serial) {
    static const QRegularExpression hex(QStringLiteral("^[0-9A-Fa-f]{16}$"));
    return serial.isEmpty() || hex.match(serial).hasMatch();
}

QString
app_receiver_endpoint_error(const QString& host, const QVariant& port) {
    static const QRegularExpression shape(QStringLiteral("^[A-Za-z0-9_.-]+$"));
    if (!shape.match(host.trimmed()).hasMatch()) {
        return QString::fromLatin1(kAppReceiverHostText);
    }
    return port_valid(port) ? QString() : QString::fromLatin1(kAppReceiverPortText);
}

QString
app_receiver_airspy_value(const QString& key, const QVariant& value) {
    QString text = value.toString().trimmed().toLower();
    if (key == QLatin1String("gain_mode")) {
        return text;
    }
    if (key == QLatin1String("sample_rate") && text == QLatin1String("auto")) {
        return QStringLiteral("0");
    }
    const bool isSwitch =
        key == QLatin1String("lna_agc") || key == QLatin1String("mixer_agc") || key == QLatin1String("bias_tee");
    if (isSwitch && (text == QLatin1String("true") || text == QLatin1String("on") || text == QLatin1String("yes"))) {
        return QStringLiteral("1");
    }
    if (isSwitch && (text == QLatin1String("false") || text == QLatin1String("off") || text == QLatin1String("no"))) {
        return QStringLiteral("0");
    }
    bool ok = false;
    const qlonglong number = text.toLongLong(&ok);
    return ok ? QString::number(number) : value.toString();
}

bool
app_receiver_airspy_map_serial_valid(const QVariantMap& airspy) {
    const auto serial = airspy.constFind(QStringLiteral("serial"));
    if (serial == airspy.cend()) {
        return true;
    }
    return serial->typeId() == QMetaType::QString && app_receiver_airspy_serial_valid(serial->toString());
}

QString
app_receiver_airspy_error(const QVariantMap& airspy) {
    if (!app_receiver_airspy_map_serial_valid(airspy)) {
        return QString::fromLatin1(kAppReceiverAirspySerialText);
    }
    dsd_airspy_config config;
    dsd_airspy_config_defaults(&config);
    for (const QString& key : app_receiver_airspy_keys()) {
        if (!airspy.contains(key)) {
            continue;
        }
        const QByteArray name = (QStringLiteral("airspy_") + key).toUtf8();
        const QByteArray value = airspy.value(key).toString().toUtf8();
        if (value.contains('\0') || dsd_airspy_config_set(&config, name.constData(), value.constData()) != 0) {
            return QString::fromLatin1(kAppReceiverAirspySettingsText);
        }
    }
    return dsd_airspy_config_valid(&config) != 0 ? QString() : QString::fromLatin1(kAppReceiverAirspySettingsText);
}

QVariantMap
app_receiver_airspy_defaults() {
    dsd_airspy_config d;
    dsd_airspy_config_defaults(&d);
    const char* modes[] = {"sensitivity", "linearity", "manual"};
    const int mode = d.gain_mode >= 0 && d.gain_mode <= 2 ? d.gain_mode : 0;
    return {{QStringLiteral("sample_rate"), QString::number(d.sample_rate)},
            {QStringLiteral("gain_mode"), QString::fromLatin1(modes[mode])},
            {QStringLiteral("sensitivity_gain"), QString::number(d.sensitivity_gain)},
            {QStringLiteral("linearity_gain"), QString::number(d.linearity_gain)},
            {QStringLiteral("lna_gain"), QString::number(d.lna_gain)},
            {QStringLiteral("mixer_gain"), QString::number(d.mixer_gain)},
            {QStringLiteral("vga_gain"), QString::number(d.vga_gain)},
            {QStringLiteral("lna_agc"), QString::number(d.lna_agc)},
            {QStringLiteral("mixer_agc"), QString::number(d.mixer_agc)},
            {QStringLiteral("bias_tee"), QString::number(d.bias_tee)}};
}

bool
app_receiver_airspy_tunes(quint32 hz) {
    return hz >= kAppReceiverAirspyMinHz && hz <= kAppReceiverAirspyMaxHz;
}

QString
app_receiver_airspy_range_text(const QString& subject) {
    return QStringLiteral("%1 is outside the 24 to 1700 MHz an Airspy tunes. Choose another receiver, or a frequency "
                          "in that range.")
        .arg(subject);
}

QVariantMap
app_receiver_airspy_canonical(const QVariantMap& airspy) {
    QVariantMap out;
    for (const QString& key : app_receiver_airspy_keys()) {
        if (airspy.contains(key)) {
            out.insert(key, key == QLatin1String("serial") ? airspy.value(key).toString()
                                                           : app_receiver_airspy_value(key, airspy.value(key)));
        }
    }
    return out;
}

QString
app_receiver_error(const QVariantMap& choice) {
    const QVariant kindValue = choice.value(QStringLiteral("kind"));
    const QString kind = kindValue.toString();
    if (kindValue.isValid() && kindValue.typeId() != QMetaType::QString) {
        return QString::fromLatin1(kAppReceiverKindText);
    }
    if (!kind_known(kind)) {
        return QString::fromLatin1(kAppReceiverKindText);
    }
    if (kind == QLatin1String("usb")) {
        const QVariant serialValue = choice.value(QStringLiteral("rtlSerial"));
        const QString serial = serialValue.toString();
        return text_or_absent(serialValue) && (serial.isEmpty() || app_receiver_rtl_serial_valid(serial))
                   ? QString()
                   : QString::fromLatin1(kAppReceiverRtlSerialText);
    }
    if (kind == QLatin1String("rtltcp")) {
        const QVariant host = choice.value(QStringLiteral("host"));
        return text_or_absent(host) ? app_receiver_endpoint_error(host.toString(), choice.value(QStringLiteral("port")))
                                    : QString::fromLatin1(kAppReceiverHostText);
    }
    if (kind == QLatin1String("airspy")) {
        const QVariant airspy = choice.value(QStringLiteral("airspy"));
        if (airspy.isValid() && airspy.typeId() != QMetaType::QVariantMap) {
            return QString::fromLatin1(kAppReceiverAirspySettingsText);
        }
        return app_receiver_airspy_error(airspy.toMap());
    }
    return {};
}

AppReceiver
app_receiver_from_map(const QVariantMap& map) {
    AppReceiver receiver;
    receiver.kind = map.value(QStringLiteral("kind")).toString();
    receiver.rtlSerial = map.value(QStringLiteral("rtlSerial")).toString();
    receiver.host = map.value(QStringLiteral("host")).toString().trimmed();
    receiver.port = stored_int_or(map.value(QStringLiteral("port")), 1234);
    receiver.airspy = app_receiver_airspy_canonical(map.value(QStringLiteral("airspy")).toMap());
    receiver.damaged = map.value(QStringLiteral("damaged")).toBool() || !app_receiver_error(map).isEmpty();
    return receiver;
}

QVariantMap
app_receiver_to_map(const AppReceiver& receiver) {
    return {{QStringLiteral("kind"), receiver.kind},     {QStringLiteral("rtlSerial"), receiver.rtlSerial},
            {QStringLiteral("host"), receiver.host},     {QStringLiteral("port"), receiver.port},
            {QStringLiteral("airspy"), receiver.airspy}, {QStringLiteral("damaged"), receiver.damaged}};
}

} // namespace dsd_qt
