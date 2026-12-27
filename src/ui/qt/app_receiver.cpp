// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "app_receiver.h"

#include <QByteArray>
#include <QChar>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMetaType>
#include <QRegularExpression>
#include <QtGlobal>
#include <algorithm>
#include <cctype>
#include <utility>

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
        static const QRegularExpression digits(QRegularExpression::anchoredPattern(QStringLiteral("[0-9]+")));
        const QString text = port.toString().trimmed();
        bool ok = false;
        const qulonglong value = digits.match(text).hasMatch() ? text.toULongLong(&ok) : 0U;
        return ok && value >= 1U && value <= static_cast<qulonglong>(kPortMax);
    }
    if (type == QMetaType::Double || type == QMetaType::Float) {
        // Gate r4 K7: exactly whole (QJsonValue::toInteger() gives none for 1234.0000001), never rounded to one.
        const qint64 value = QJsonValue(port.toDouble()).toInteger(-1);
        return value >= 1 && value <= kPortMax;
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
    // Exactly 16 hexadecimal digits (gate r3 H9: "$" also matched before a trailing newline).
    return serial.isEmpty()
           || (serial.size() == 16 && std::all_of(serial.cbegin(), serial.cend(), [](QChar c) {
                   return c.unicode() < 0x80 && std::isxdigit(static_cast<unsigned char>(c.unicode())) != 0;
               }));
}

QString
app_receiver_endpoint_error(const QString& host, const QVariant& port) {
    static const QRegularExpression shape(QRegularExpression::anchoredPattern(QStringLiteral("[A-Za-z0-9_.-]+")));
    const QString trimmed = host.trimmed();
    // Gate r5y: no longer than the decoder's host fields hold with their terminator (ASCII only: one byte each).
    if (!shape.match(trimmed).hasMatch() || trimmed.size() > static_cast<qsizetype>(kAppReceiverHostMax)) {
        return QString::fromLatin1(kAppReceiverHostText);
    }
    return port_valid(port) ? QString() : QString::fromLatin1(kAppReceiverPortText);
}

bool
app_receiver_port_valid(const QVariant& port) {
    return port_valid(port);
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

QVariant
app_receiver_airspy_serial_text(const QVariant& serial) {
    constexpr qint64 kExactMax = (qint64{1} << 53) - 1;
    // A null QVariant, which QML reads as null.
    QVariant noText = QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>());
    switch (serial.typeId()) {
        case QMetaType::UnknownType: return QString();
        case QMetaType::QString: return serial.toString();
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong: {
            bool ok = false;
            const qint64 value = serial.toLongLong(&ok);
            return ok && value >= 0 && value <= kExactMax ? QVariant(QString::number(value)) : noText;
        }
        case QMetaType::Double:
        case QMetaType::Float: {
            // Exactly whole (QJsonValue::toInteger() gives the fallback otherwise), as a port is (gate r4 K7).
            const qint64 value = QJsonValue(serial.toDouble()).toInteger(-1);
            return value >= 0 && value <= kExactMax ? QVariant(QString::number(value)) : noText;
        }
        default: return noText;
    }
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

namespace {

/* Whether stored Airspy settings @p value are an object of texts the engine takes. */
bool
stored_airspy_valid(const QJsonValue& value) {
    if (!value.isObject()) {
        return false;
    }
    const QJsonObject airspy = value.toObject();
    const bool texts = std::all_of(airspy.constBegin(), airspy.constEnd(),
                                   [](const QJsonValue& setting) { return setting.isString(); });
    return texts && app_receiver_airspy_error(airspy.toVariantMap()).isEmpty();
}

/* Whether stored field @p key's JSON value @p value has its type and passes its rule (gate r3 R21). */
bool
stored_field_valid(const QString& key, const QJsonValue& value) {
    if (key == QLatin1String("kind")) {
        return value.isString() && kind_known(value.toString());
    }
    if (key == QLatin1String("rtlSerial")) {
        return value.isString() && (value.toString().isEmpty() || app_receiver_rtl_serial_valid(value.toString()));
    }
    if (key == QLatin1String("host")) {
        return value.isString() && app_receiver_endpoint_error(value.toString(), 1).isEmpty();
    }
    if (key == QLatin1String("port")) {
        const qint64 port = value.toInteger(-1);
        return value.isDouble() && port >= 1 && port <= kPortMax;
    }
    return key != QLatin1String("airspy") || stored_airspy_valid(value);
}

/* The fields a stored choice holds. */
const QStringList&
stored_fields() {
    static const QStringList fields{QStringLiteral("kind"), QStringLiteral("rtlSerial"), QStringLiteral("host"),
                                    QStringLiteral("port"), QStringLiteral("airspy")};
    return fields;
}

/* @p text as a JSON object in @p object; false when it is none. */
bool
stored_object(const QString& text, QJsonObject* object) {
    QJsonParseError error{};
    const QJsonDocument parsed = QJsonDocument::fromJson(text.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !parsed.isObject()) {
        return false;
    }
    *object = parsed.object();
    return true;
}

} // namespace

QVariantMap
app_receiver_from_stored(const QString& text, bool present) {
    QVariantMap choice{{QStringLiteral("kind"), QString()},       {QStringLiteral("rtlSerial"), QString()},
                       {QStringLiteral("host"), QString()},       {QStringLiteral("port"), 1234},
                       {QStringLiteral("airspy"), QVariantMap()}, {QStringLiteral("damaged"), false}};
    if (!present) {
        return choice;
    }
    QJsonObject object;
    // Gate r5 L5: a stored choice names its kind ("" for As saved); one that names none is no choice.
    bool damaged = !stored_object(text, &object) || !object.contains(QStringLiteral("kind"));
    for (const QString& key : stored_fields()) {
        if (!object.contains(key)) {
            continue;
        }
        const QJsonValue value = object.value(key);
        if (!stored_field_valid(key, value)) {
            damaged = true;
            continue;
        }
        choice.insert(key,
                      key == QLatin1String("port") ? QVariant(static_cast<int>(value.toInteger())) : value.toVariant());
    }
    damaged = damaged || !app_receiver_error(choice).isEmpty();
    choice.insert(QStringLiteral("airspy"),
                  app_receiver_airspy_canonical(choice.value(QStringLiteral("airspy")).toMap()));
    choice.insert(QStringLiteral("damaged"), damaged);
    return choice;
}

QString
app_receiver_to_stored(const QVariantMap& choice, const QString& storedText) {
    QJsonObject previous;
    QJsonObject next;
    if (stored_object(storedText, &previous)) {
        for (const QString& key : stored_fields()) {
            if (previous.contains(key) && stored_field_valid(key, previous.value(key))) {
                next.insert(key, previous.value(key));
            }
        }
    }
    const QString kind = choice.value(QStringLiteral("kind")).toString();
    next.insert(QStringLiteral("kind"), kind);
    if (kind == QLatin1String("usb")) {
        next.insert(QStringLiteral("rtlSerial"), choice.value(QStringLiteral("rtlSerial")).toString());
    } else if (kind == QLatin1String("rtltcp")) {
        next.insert(QStringLiteral("host"), choice.value(QStringLiteral("host")).toString().trimmed());
        next.insert(QStringLiteral("port"), choice.value(QStringLiteral("port")).toString().trimmed().toInt());
    } else if (kind == QLatin1String("airspy")) {
        next.insert(QStringLiteral("airspy"), QJsonObject::fromVariantMap(app_receiver_airspy_canonical(
                                                  choice.value(QStringLiteral("airspy")).toMap())));
    }
    return QString::fromUtf8(QJsonDocument(next).toJson(QJsonDocument::Compact));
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
