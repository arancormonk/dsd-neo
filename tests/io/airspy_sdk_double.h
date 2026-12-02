// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * In-process double of the libairspy SDK. IO_AIRSPY_SOURCE, IO_RTL_STREAM_START_FAILURE and
 * IO_USB_PROGRESS_MONITOR link the real native adapter against it in place of the library, so no
 * device or USB access is needed.
 *
 * The entry points (airspy_sdk_double.cpp) act on and record into the state declared below. The
 * two tests read different parts of it: the adapter test checks what the SDK was asked to do (the
 * serial opened, the sample rate, the gains, the receive callback, start and stop counts), the
 * stream test only whether the device is open and streaming and how often it was closed. The state
 * is defined once, in the double, rather than in each test.
 *
 * deliver() stands in for libairspy's consumer thread: it runs the receive callback while the
 * stream is up, and airspy_stop_rx() waits for a delivery in flight, as the SDK joins its consumer.
 */

#ifndef DSD_NEO_TESTS_IO_AIRSPY_SDK_DOUBLE_H_
#define DSD_NEO_TESTS_IO_AIRSPY_SDK_DOUBLE_H_

#include <airspy.h>
#include <atomic>
#include <cstdlib>
#include <dsd-neo/core/safe_api.h>
#include <stdint.h>
#include <stdio.h>

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            DSD_FPRINTF(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                        \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

struct airspy_device {
    int unused;
};

namespace airspy_double {

/* The one device the double enumerates and opens. */
extern airspy_device device;
/* The receive callback and context the last airspy_start_rx() installed. */
extern airspy_sample_block_cb_fn rx;
extern void* rx_context;
/* Cleared by a test to stand for a stream the SDK lost on its own; any thread may read it. */
extern std::atomic<bool> streaming;
extern bool device_open;
extern int starts;
extern int stops;
extern int closes;
extern int opens;
/* Injected failure: 1 the open, 2 the receive start (after it submitted transfers), 3 every frequency
   change, 4 a frequency change to a new value, 5 every bias tee write (an ordinary control failure, no wedge). */
extern int failure;
/* Set: airspy_close() answers AIRSPY_ERROR_BUSY and keeps the device open, as the SDK does for a close from one of
   its own stream threads. */
extern int close_busy;
extern uint32_t frequency;
extern uint32_t rate;
extern uint64_t selected;
extern int sensitivity;
extern int linearity;
extern int lna;
extern int mixer;
extern int vga;
extern int lna_agc;
extern int mixer_agc;
extern int bias;
/* The sample rates airspy_get_samplerates() reports, highest first. */
extern uint32_t rates[2];
/* How long airspy_start_rx() takes before the stream is up (a slow restart). */
extern int start_delay_ms;
/* How long airspy_set_rf_bias() takes (a slow control change, which holds the adapter's lock). */
extern int control_delay_ms;

/* #963: the SDK call at which the device stops completing USB transfers, as libairspy retires a device whose
   transfer or control missed its deadline (0: never). That call and every later one fail with AIRSPY_ERROR_LIBUSB
   (a stop still ends the stream and joins the consumer, as the SDK's first stop on a retired device does; a close
   still closes), and airspy_is_wedged() reports it. A test may also set wedged itself.
   WEDGE_CLOSE is a wedge first met inside airspy_close() (it reports AIRSPY_ERROR_WEDGED and keeps the device);
   WEDGE_OPEN one inside airspy_open_fd(), which reports AIRSPY_ERROR_WEDGED and leaves no device. */
enum Wedge { WEDGE_NONE = 0, WEDGE_STOP, WEDGE_START, WEDGE_FREQ, WEDGE_RATE, WEDGE_BIAS, WEDGE_CLOSE, WEDGE_OPEN };

extern int wedge_at;
extern std::atomic<bool> wedged;
/* Calls that reached the device after it was retired, close and airspy_is_wedged() aside. */
extern int calls_while_wedged;
/* The descriptor the last airspy_open_fd() opened, and how many it opened. */
extern int opened_fd;
extern int fd_opens;

/* One transfer of @p pairs complex samples into the receive callback, if the stream is up; returns
   whether it was delivered. */
bool deliver(const float* samples, int pairs);
/* The same, for a transfer the SDK reports @p dropped samples lost before (its dropped_samples). */
bool deliver_dropped(const float* samples, int pairs, uint64_t dropped);

} // namespace airspy_double

#endif /* DSD_NEO_TESTS_IO_AIRSPY_SDK_DOUBLE_H_ */
