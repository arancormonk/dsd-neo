// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The ioctl() of the vendored linux_usbfs.c in VENDORED_LIBUSB_USBFS_RETIRED: tests/CMakeLists.txt builds that source
 * with ioctl renamed to this, and test_vendored_libusb_usbfs_retired.c defines it as a scripted usbfs.
 */
#ifndef DSD_NEO_TESTS_IO_USBFS_TEST_IOCTL_H
#define DSD_NEO_TESTS_IO_USBFS_TEST_IOCTL_H

int dsd_test_usbfs_ioctl(int fd, unsigned long request, ...);

#endif /* DSD_NEO_TESTS_IO_USBFS_TEST_IOCTL_H */
