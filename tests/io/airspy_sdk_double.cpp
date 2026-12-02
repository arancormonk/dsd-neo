// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The libairspy SDK double; airspy_sdk_double.h describes it. */

#include "airspy_sdk_double.h"
#include <airspy.h>
#include <atomic>
#include <dsd-neo/platform/timing.h>
#include <mutex>
#include <stdint.h>

namespace airspy_double {

airspy_device device;
airspy_sample_block_cb_fn rx;
void* rx_context;
std::atomic<bool> streaming{false};
bool device_open;
int starts;
int stops;
int closes;
int opens;
int failure;
int close_busy;
uint32_t frequency;
uint32_t rate;
uint64_t selected;
int sensitivity;
int linearity;
int lna;
int mixer;
int vga;
int lna_agc;
int mixer_agc;
int bias;
uint32_t rates[2] = {10000000, 2500000};
int start_delay_ms;
int control_delay_ms;
int wedge_at;
std::atomic<bool> wedged{false};
int calls_while_wedged;
int opened_fd = -1;
int fd_opens;

/* Whether the call @p at fails as a retired device's: it is the one that retires it, or one after. */
static bool
refused_by_wedge(int at) {
    if (wedged) {
        ++calls_while_wedged;
        return true;
    }
    if (wedge_at != WEDGE_NONE && wedge_at == at) {
        wedged = true;
        return true;
    }
    return false;
}

/* Held by a delivery and by start/stop, as libairspy's consumer thread is joined by its stop. */
static std::mutex consumer;

bool
deliver_dropped(const float* samples, int pairs, uint64_t dropped) {
    std::lock_guard<std::mutex> hold(consumer);
    if (!streaming || !rx) {
        return false;
    }
    airspy_transfer transfer{&device, rx_context, const_cast<float*>(samples),
                             pairs,   dropped,    AIRSPY_SAMPLE_FLOAT32_IQ};
    (void)rx(&transfer);
    return true;
}

bool
deliver(const float* samples, int pairs) {
    return deliver_dropped(samples, pairs, 0U);
}

} // namespace airspy_double

using namespace airspy_double;

extern "C" {
int
airspy_list_devices(uint64_t* serials, int count) {
    if (count > 0) {
        serials[0] = 0x123456789ABCDEF0ULL;
    }
    return 1;
}

int
airspy_open_sn(airspy_device** out, uint64_t serial) {
    ++opens;
    selected = serial;
    if (serial != 0x123456789ABCDEF0ULL || failure == 1) {
        return AIRSPY_ERROR_NOT_FOUND;
    }
    CHECK(!device_open);
    device_open = true;
    *out = &device;
    return 0;
}

int
airspy_open_fd(airspy_device** out, int fd) {
    ++opens;
    ++fd_opens;
    if (failure == 1) {
        return AIRSPY_ERROR_NOT_FOUND;
    }
    if (wedge_at == WEDGE_OPEN) {
        return AIRSPY_ERROR_WEDGED;
    }
    CHECK(!device_open);
    device_open = true;
    opened_fd = fd;
    *out = &device;
    return 0;
}

int
airspy_is_wedged(airspy_device*) {
    return wedged ? 1 : 0;
}

int
airspy_close(airspy_device*) {
    ++closes;
    if (close_busy) {
        return AIRSPY_ERROR_BUSY;
    }
    device_open = false;
    streaming = false;
    if (wedge_at == WEDGE_CLOSE) {
        wedged = true;
    }
    return wedged ? AIRSPY_ERROR_WEDGED : 0;
}

int
airspy_board_partid_serialno_read(airspy_device*, airspy_read_partid_serialno_t* id) {
    id->serial_no[2] = 0x12345678;
    id->serial_no[3] = 0x9ABCDEF0;
    return 0;
}

int
airspy_get_samplerates(airspy_device*, uint32_t* out, uint32_t count) {
    if (!count) {
        *out = (uint32_t)2U;
        return 0;
    }
    CHECK(count == 2U);
    for (size_t i = 0; i < 2U; ++i) {
        out[i] = rates[i];
    }
    return 0;
}

int
airspy_set_sample_type(airspy_device*, airspy_sample_type type) {
    CHECK(type == AIRSPY_SAMPLE_FLOAT32_IQ);
    return 0;
}

int
airspy_set_samplerate(airspy_device*, uint32_t value) {
    CHECK(!streaming);
    if (refused_by_wedge(WEDGE_RATE)) {
        return AIRSPY_ERROR_LIBUSB;
    }
    rate = value;
    return 0;
}

int
airspy_set_freq(airspy_device*, uint32_t value) {
    CHECK(!streaming);
    if (refused_by_wedge(WEDGE_FREQ)) {
        return AIRSPY_ERROR_LIBUSB;
    }
    if (failure == 3 || (failure == 4 && value != frequency)) {
        return AIRSPY_ERROR_LIBUSB;
    }
    frequency = value;
    return 0;
}

int
airspy_start_rx(airspy_device*, airspy_sample_block_cb_fn cb, void* context) {
    if (start_delay_ms > 0) {
        dsd_sleep_ms((unsigned int)start_delay_ms);
    }
    std::lock_guard<std::mutex> hold(consumer);
    if (streaming) {
        return AIRSPY_ERROR_BUSY;
    }
    if (refused_by_wedge(WEDGE_START)) {
        return AIRSPY_ERROR_LIBUSB;
    }
    rx = cb;
    rx_context = context;
    streaming = true;
    ++starts;
    // Simulate submitted transfers surviving a later SDK thread creation failure.
    return failure == 2 ? AIRSPY_ERROR_THREAD : 0;
}

int
airspy_stop_rx(airspy_device*) {
    std::lock_guard<std::mutex> hold(consumer);
    streaming = false;
    ++stops;
    return refused_by_wedge(WEDGE_STOP) ? AIRSPY_ERROR_LIBUSB : 0;
}

int
airspy_is_streaming(airspy_device*) {
    return streaming ? AIRSPY_TRUE : 0;
}

int
airspy_set_sensitivity_gain(airspy_device*, uint8_t value) {
    sensitivity = value;
    lna_agc = mixer_agc = 0;
    return 0;
}

int
airspy_set_linearity_gain(airspy_device*, uint8_t value) {
    linearity = value;
    lna_agc = mixer_agc = 0;
    return 0;
}

int
airspy_set_lna_gain(airspy_device*, uint8_t value) {
    lna = value;
    return 0;
}

int
airspy_set_mixer_gain(airspy_device*, uint8_t value) {
    mixer = value;
    return 0;
}

int
airspy_set_vga_gain(airspy_device*, uint8_t value) {
    vga = value;
    return 0;
}

int
airspy_set_lna_agc(airspy_device*, uint8_t value) {
    lna_agc = value;
    return 0;
}

int
airspy_set_mixer_agc(airspy_device*, uint8_t value) {
    mixer_agc = value;
    return 0;
}

int
airspy_set_rf_bias(airspy_device*, uint8_t value) {
    if (control_delay_ms > 0) {
        dsd_sleep_ms((unsigned int)control_delay_ms);
    }
    if (refused_by_wedge(WEDGE_BIAS)) {
        return AIRSPY_ERROR_LIBUSB;
    }
    if (failure == 5) {
        return AIRSPY_ERROR_LIBUSB;
    }
    bias = value;
    return 0;
}

const char*
airspy_error_name(airspy_error) {
    return "injected error";
}
}
