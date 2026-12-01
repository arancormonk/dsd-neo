/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The libusb a desktop release builds librtlsdr and libairspy against: vcpkg's or the system's, without the vendored
 * Android copy's retirement extension. The _STOCK test builds put this directory first, so the library sources and
 * the test see the vendored header with LIBUSB_HAS_RETIRE_DEVICE_HANDLE gone, and take their stock-libusb paths.
 */
#ifndef DSD_NEO_TESTS_IO_STOCK_LIBUSB_H
#define DSD_NEO_TESTS_IO_STOCK_LIBUSB_H

#include_next <libusb.h>

#undef LIBUSB_HAS_RETIRE_DEVICE_HANDLE

#endif /* DSD_NEO_TESTS_IO_STOCK_LIBUSB_H */
