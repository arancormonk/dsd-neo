/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Build configuration of the vendored libusb core (android/third_party/libusb) for the host test harness
 * (tests/io/usb_test_backend.c): the POSIX event and thread shims of the Android build, with monotonic condition
 * waits as android/third_party/libusb/config.h has them, and log messages on stderr rather than in the Android log.
 * No timerfd or eventfd, as on Android: libusb handles transfer timeouts in its event loop.
 */
#ifndef DSD_NEO_TESTS_HOST_LIBUSB_CONFIG_H
#define DSD_NEO_TESTS_HOST_LIBUSB_CONFIG_H

#define DEFAULT_VISIBILITY             __attribute__((visibility("default")))
#define ENABLE_LOGGING                 1
#define HAVE_CLOCK_GETTIME             1
#define HAVE_NFDS_T                    1
#define HAVE_PIPE2                     1
#define HAVE_PTHREAD_CONDATTR_SETCLOCK 1
#define HAVE_SYS_TIME_H                1
#define PLATFORM_POSIX                 1
#define PRINTF_FORMAT(a, b)            __attribute__((__format__(__printf__, a, b)))
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#endif /* DSD_NEO_TESTS_HOST_LIBUSB_CONFIG_H */
