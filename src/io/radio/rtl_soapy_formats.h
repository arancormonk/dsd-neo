// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_IO_RADIO_RTL_SOAPY_FORMATS_H
#define DSD_NEO_IO_RADIO_RTL_SOAPY_FORMATS_H

/*
 * A SoapySDR device's RX stream formats as its driver lists them now, for the stream open's capture check
 * (rtl_sdr_fm.cpp), which runs after the sample rate is programmed and before the capture writer opens.
 */

#ifdef __cplusplus
extern "C" {
#endif

struct rtl_device;

/* Whether the driver of @p dev lists @p format ("CF32", "CS16") among its RX stream formats now, asked under the
 * device's driver lock: 1 when it does, 0 when it does not, -1 when it cannot say (no SoapySDR device or build, a call
 * that failed). It only reads: the device's selected stream format and every other cached state stay as they are. */
int rtl_device_soapy_lists_stream_format(struct rtl_device* dev, const char* format);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_IO_RADIO_RTL_SOAPY_FORMATS_H */
