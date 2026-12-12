// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A saved frequency field (MHz text) read as the Hz a start tunes, shared by the session builder and the saved
 * systems model without linking either into the other.
 */

#ifndef DSD_NEO_SRC_UI_QT_FREQ_MHZ_H_
#define DSD_NEO_SRC_UI_QT_FREQ_MHZ_H_

#include <QByteArray>
#include <QString>
#include <QtGlobal>
#include <cmath>

#include <dsd-neo/runtime/freq_parse.h>

namespace dsd_qt {

/* The frequencies a RadioReference site record lists that a saved site keeps (rrSiteFreqsHz), in Hz: the range the
   import's generator accepts (rr_generate.c RR_FREQ_MIN_HZ..DSD_TRUNK_FREQ_MAX_HZ). */
constexpr qint64 kSiteFreqMinHz = 100000;
constexpr qint64 kSiteFreqMaxHz = 2147483647;

/**
 * @brief The Hz a saved system's frequency field @p freqMhz tunes, or 0 when it tunes none.
 *
 * The trimmed text must read as a finite number above 0; it is then read as "<text>M" by the runtime's own parser
 * (dsd_parse_freq_hz(): exact decimal rounding, 1..UINT32_MAX), the way the start splices it into the rtl input spec.
 * So "+851.0125", "851.01250" and "851.0125" are one frequency, and "851.0125M" or "" are none.
 */
inline quint32
freq_mhz_hz(const QString& freqMhz) {
    const QString text = freqMhz.trimmed();
    bool ok = false;
    const double mhz = text.toDouble(&ok);
    if (!ok || !std::isfinite(mhz) || mhz <= 0.0) {
        return 0U;
    }
    const QByteArray spec = text.toLatin1() + 'M';
    return dsd_parse_freq_hz(spec.constData());
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_FREQ_MHZ_H_ */
