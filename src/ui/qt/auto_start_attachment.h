// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_AUTO_START_ATTACHMENT_H
#define DSD_NEO_UI_QT_AUTO_START_ATTACHMENT_H

#include <QChar>
#include <QString>
#include <Qt>

namespace dsd_qt {

/** The receiver kind of a DecoderHost::localDeviceAttached() payload, "<kind>:<device name>" (#647 D3a). */
inline QString
attachedReceiverKind(const QString& attachment) {
    return attachment.section(QLatin1Char(':'), 0, 0);
}

/**
 * Whether a saved system's or scan list's @p source may start on the receiver kind that just attached: it runs on a
 * USB receiver (RTL-SDR "usb" or "airspy") of exactly that kind. What else is on the bus does not count (#647 D3a).
 */
inline bool
autoStartKindMatches(const QString& source, const QString& attachedKind) {
    return (source == QStringLiteral("usb") || source == QStringLiteral("airspy")) && source == attachedKind;
}

/**
 * Whether a target on @p source whose start names its receiver by @p targetSerial (session_args_start_receiver()) may
 * start on the receiver that attached, whose serial the host read as @p attachedSerial (issue #924, C3). Either one
 * unknown (empty) leaves the kind decision (D9). An RTL-SDR's serial matches exactly; an Airspy's by its last 16
 * characters without case, as the broker reads them.
 */
inline bool
autoStartSerialMatches(const QString& source, const QString& targetSerial, const QString& attachedSerial) {
    if (targetSerial.isEmpty() || attachedSerial.isEmpty()) {
        return true;
    }
    if (source == QStringLiteral("airspy")) {
        return targetSerial.right(16).compare(attachedSerial.right(16), Qt::CaseInsensitive) == 0;
    }
    return targetSerial == attachedSerial;
}

} // namespace dsd_qt
#endif
