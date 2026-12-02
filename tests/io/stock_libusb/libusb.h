/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The libusb a desktop release builds librtlsdr and libairspy against: vcpkg's or the system's, without the vendored
 * Android copy's retirement extension. The _STOCK test builds put this directory first, so the library sources and
 * the test see the vendored header with LIBUSB_HAS_RETIRE_DEVICE_HANDLE gone and its functions poisoned, and take
 * their stock-libusb paths.
 */
#ifndef DSD_NEO_TESTS_IO_STOCK_LIBUSB_H
#define DSD_NEO_TESTS_IO_STOCK_LIBUSB_H

#include_next <libusb.h>

#undef LIBUSB_HAS_RETIRE_DEVICE_HANDLE

/* Nor its two functions: a reference to either that the feature test does not guard fails to compile here, as it
 * would fail to link against a desktop release's libusb (STOCK_LIBUSB_HIDES_RETIREMENT checks it). */
#pragma GCC poison libusb_retire_device_handle libusb_device_handle_retired

#endif /* DSD_NEO_TESTS_IO_STOCK_LIBUSB_H */
