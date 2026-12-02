// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The stock libusb header of the _STOCK builds (tests/io/stock_libusb): it builds as it is, and with
 * DSD_TEST_STOCK_PROBE_UNGUARDED (STOCK_LIBUSB_HIDES_RETIREMENT) a reference to either retirement function that no
 * feature test guards must fail to compile, as it would fail to link against a desktop release's libusb.
 */

#include <libusb.h>

#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
#error "the stock libusb header must not define LIBUSB_HAS_RETIRE_DEVICE_HANDLE"
#endif

#ifdef DSD_TEST_STOCK_PROBE_UNGUARDED
int dsd_test_stock_probe_unguarded(libusb_device_handle* handle);

int
dsd_test_stock_probe_unguarded(libusb_device_handle* handle) {
    return libusb_retire_device_handle(handle) + libusb_device_handle_retired(handle);
}
#endif

int
main(void) {
    return LIBUSB_SUCCESS; /* the rest of the header stays usable */
}
