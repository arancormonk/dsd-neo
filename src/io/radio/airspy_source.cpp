// SPDX-License-Identifier: GPL-3.0-or-later
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>
#include "airspy_source.h"

uint32_t
airspy_pick_default_rate(const uint32_t* rates, size_t n, int prefer_lowest) {
    if (!rates || n == 0U) {
        return 0U;
    }
    uint32_t pick = rates[0];
    for (size_t i = 1; i < n; ++i) {
        if (prefer_lowest ? rates[i] < pick : rates[i] > pick) {
            pick = rates[i];
        }
    }
    return pick;
}

#ifdef USE_AIRSPY
#include <airspy.h>
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/input_failure.h>
#include <errno.h>
#include <new>
struct airspy_device;

/* Whether this build opens the Airspy from a descriptor the platform host publishes (Android), as a host test build
 * that stands in for it may. */
#if (defined(__ANDROID__) && defined(USE_AIRSPY_OPEN_FD)) || defined(AIRSPY_SOURCE_TEST_OPEN_FD)
#define AIRSPY_SOURCE_OPENS_FD 1
#endif

#ifdef AIRSPY_SOURCE_OPENS_FD
#include <mutex>
static std::atomic<int> usb_fd{-1};
/* Taking the descriptor and replacing it are one step each, so an owner that cleared it can trust usb_held (#782). */
static std::mutex usb_fd_lock;
/* Moves with every publish, under usb_fd_lock: the connection a source took is the one published at its value. */
static uint32_t usb_fd_generation = 0U;
/* The publish whose connection stopped completing USB transfers, 0 when none (#963 D5): never opened again, and the
 * host replaces it (airspy_source_fd_retired()). Only the published connection can be taken, so only its retirement
 * is kept. Under usb_fd_lock. */
static uint32_t usb_fd_retired_generation = 0U;
#endif
#if defined(__ANDROID__) && defined(USE_AIRSPY_OPEN_FD)
#include "rtl_usb_identity.h"
#endif
/* The descriptor the open path holds, or -1: set before airspy_open_fd() and cleared once the device is closed. */
static std::atomic<int> usb_held{-1};
/* The last open's open/claim error (0 once one succeeds), for the host's receiver pill; cleared at session start (#782). */
static std::atomic<int> last_open_error{0};

struct airspy_source {
    airspy_device* device = nullptr;
    dsd_mutex_t lock{};
    airspy_source_callback callback = nullptr;
    void* context = nullptr;
    dsd_airspy_config config{};
    dsd_airspy_info info{};
    std::atomic<uint64_t> drops{0};
    /* Counted first thing by every receive callback; the stream monitor reads it, without the lock, to tell a receiver
     * that went silent. */
    std::atomic<uint64_t> progress{0};
    /* Set while reconfigure() stops and restarts the stream, so the monitor counts no silence then. */
    std::atomic<int> reconfiguring{0};
    /* Bumped by every airspy_start_rx() that succeeded. */
    std::atomic<uint64_t> generation{0};
    uint32_t frequency = 0;
    bool started = false;
    bool owns_fd = false;
    /* The publish the descriptor was taken at (owns_fd). */
    uint32_t fd_generation = 0U;
    /* libairspy retired the device for good (#963 D5): its transfers or a control missed their deadline, and it keeps
     * the device for the life of the process. Recorded once, by whichever call saw it (note_wedge()); from then on
     * the stream is stopped, and the close hands the connection back retired. */
    std::atomic<int> wedged{0};
};

namespace {
class AirspyLock {
    dsd_mutex_t* mutex;

  public:
    explicit AirspyLock(dsd_mutex_t* m) : mutex(m) { dsd_mutex_lock(mutex); }

    ~AirspyLock() { dsd_mutex_unlock(mutex); }

    AirspyLock(const AirspyLock&) = delete;
    AirspyLock& operator=(const AirspyLock&) = delete;
};
} // namespace

/* After an SDK call on @p s's device, @p when: a device libairspy retired meanwhile (airspy_is_wedged(), #963 D5) is
 * recorded once, with one error line, and the stream counts as stopped. Whether it is retired, as recorded. A
 * libairspy without the query never retires a device (its waits are unbounded): only the record answers then. */
static bool
note_wedge(airspy_source* s, const char* when) {
#ifdef AIRSPY_HAS_WEDGE_QUERY
    if (!s->wedged.load(std::memory_order_acquire) && s->device != nullptr && airspy_is_wedged(s->device) != 0
        && s->wedged.exchange(1, std::memory_order_acq_rel) == 0) {
        LOG_ERROR("Airspy: the receiver stopped completing USB transfers (%s); its USB connection is retired, and "
                  "nothing more is read from it\n",
                  when);
    }
#else
    (void)when;
#endif
    return s->wedged.load(std::memory_order_acquire) != 0;
}

/* @p result of an SDK call on @p s's device, @p operation: logged when it failed, unless the failure is the device's
 * retirement, whose one line note_wedge() logged. */
static int
checked_on(airspy_source* s, int result, const char* operation) {
    if (result != AIRSPY_SUCCESS && note_wedge(s, operation)) {
        return result;
    }
    if (result != AIRSPY_SUCCESS) {
        LOG_ERROR("Airspy %s: %s (%d)\n", operation, airspy_error_name((airspy_error)result), result);
    }
    return result;
}

/* A control's result once @p s may be retired (#963 D5): the receiver's timeout when it is, whatever the SDK
 * returned (its AIRSPY_ERROR_WEDGED or AIRSPY_ERROR_LIBUSB, or a success before the wedge was seen), else @p rc. */
static int
control_result(const airspy_source* s, int rc) {
    return s->wedged.load(std::memory_order_acquire) ? -ETIMEDOUT : rc;
}

static int
checked(int result, const char* operation) {
    if (result != AIRSPY_SUCCESS) {
        LOG_ERROR("Airspy %s: %s (%d)\n", operation, airspy_error_name((airspy_error)result), result);
    }
    return result;
}

/* The source whose sample callback this thread runs (receive()): libairspy's own stream thread. A close from there is
 * refused (airspy_source_close()), as the SDK's is. */
static thread_local const airspy_source* t_callback_source = nullptr;

static int
receive(airspy_transfer* transfer) {
    if (!transfer || !transfer->ctx) {
        return -1;
    }
    auto* s = static_cast<airspy_source*>(transfer->ctx);
    if (!transfer->samples || transfer->sample_count <= 0 || transfer->sample_type != AIRSPY_SAMPLE_FLOAT32_IQ) {
        return -1;
    }
    // Only a payload of samples is progress, counted before anything downstream may discard it (#782).
    s->progress.fetch_add(1, std::memory_order_relaxed);
    s->drops.fetch_add(transfer->dropped_samples, std::memory_order_relaxed);
    const airspy_source* const outer = t_callback_source;
    t_callback_source = s;
    s->callback(s->context, static_cast<const float*>(transfer->samples), (size_t)transfer->sample_count,
                transfer->dropped_samples);
    t_callback_source = outer;
    return 0;
}

static int
controls(airspy_source* s, const dsd_airspy_config* c) {
    int rc;
    if (c->gain_mode == DSD_AIRSPY_SENSITIVITY) {
        rc = airspy_set_sensitivity_gain(s->device, (uint8_t)c->sensitivity_gain);
    } else if (c->gain_mode == DSD_AIRSPY_LINEARITY) {
        rc = airspy_set_linearity_gain(s->device, (uint8_t)c->linearity_gain);
    } else {
        rc = airspy_set_lna_agc(s->device, (uint8_t)c->lna_agc);
        if (rc == 0) {
            rc = airspy_set_mixer_agc(s->device, (uint8_t)c->mixer_agc);
        }
        if (rc == 0 && !c->lna_agc) {
            rc = airspy_set_lna_gain(s->device, (uint8_t)c->lna_gain);
        }
        if (rc == 0 && !c->mixer_agc) {
            rc = airspy_set_mixer_gain(s->device, (uint8_t)c->mixer_gain);
        }
        if (rc == 0) {
            rc = airspy_set_vga_gain(s->device, (uint8_t)c->vga_gain);
        }
    }
    if (rc == 0) {
        rc = airspy_set_rf_bias(s->device, (uint8_t)c->bias_tee);
    }
    return checked_on(s, rc, "controls");
}

int
airspy_source_list(uint64_t* serials, int capacity) {
    return airspy_list_devices(serials, capacity);
}

#ifdef AIRSPY_SOURCE_OPENS_FD
/* Take the published descriptor for @p s: marked held, with the publish it came at; -1 when none is published. A
 * retired connection is not taken: -2, nothing held (#963 D5). */
static int
take_fd(airspy_source* s) {
    const std::lock_guard<std::mutex> guard(usb_fd_lock);
    const int fd = usb_fd.load(std::memory_order_acquire);
    if (fd < 0) {
        return -1;
    }
    if (usb_fd_generation == usb_fd_retired_generation) {
        LOG_ERROR("Airspy: the USB connection handed over (descriptor %d) stopped completing transfers before; it is "
                  "not opened again.\n",
                  fd);
        return -2;
    }
    usb_held.store(fd, std::memory_order_release);
    s->owns_fd = true;
    s->fd_generation = usb_fd_generation;
    return fd;
}

/* @p s's device was retired: so is the connection it took, while the host still publishes it (a connection it
 * released or replaced since is closed or closing). Before the held marker clears. */
static void
retire_fd(const airspy_source* s) {
    const std::lock_guard<std::mutex> guard(usb_fd_lock);
    if (usb_fd_generation == s->fd_generation) {
        usb_fd_retired_generation = s->fd_generation;
    }
}

#ifdef AIRSPY_OPEN_REPORTS_WEDGE
/* An open that wedged (airspy_open_fd() kept a device a control wedged while it opened, #963 D5, and left no device to
 * ask): recorded once, with one error line, and the connection retired before the held marker clears. */
static void
note_open_wedge(airspy_source* s) {
    if (s->wedged.exchange(1, std::memory_order_acq_rel) == 0) {
        LOG_ERROR("Airspy: the receiver stopped completing USB transfers (while it was opened); its USB connection is "
                  "retired, and nothing more is read from it\n");
    }
    retire_fd(s);
}
#endif
#endif

static int
open_device(airspy_source* s, uint64_t serial) {
#ifdef AIRSPY_SOURCE_OPENS_FD
    (void)serial;
    const int fd = take_fd(s);
    if (fd < 0) {
        return fd == -1 ? AIRSPY_ERROR_NOT_FOUND : AIRSPY_ERROR_LIBUSB;
    }
#if defined(__ANDROID__) && defined(USE_AIRSPY_OPEN_FD)
    /* libusb's own error text reaches the diagnostics from here on (#782). */
    rtl_usb_log_install();
#endif
    const int rc = airspy_open_fd(&s->device, fd);
#ifdef AIRSPY_OPEN_REPORTS_WEDGE
    if (rc == AIRSPY_ERROR_WEDGED) {
        note_open_wedge(s);
    }
#endif
    return rc;
#else
    if (s->config.serial[0]) {
        return airspy_open_sn(&s->device, serial);
    }
    uint64_t serials[256];
    int count = airspy_list_devices(serials, 256);
    return count > 0 ? airspy_open_sn(&s->device, serials[0]) : AIRSPY_ERROR_NOT_FOUND;
#endif
}

static int
read_identity(airspy_source* s, uint64_t requested_serial) {
    airspy_read_partid_serialno_t id{};
    int rc = airspy_board_partid_serialno_read(s->device, &id);
    if (rc != 0) {
        return rc;
    }
    uint64_t serial = ((uint64_t)id.serial_no[2] << 32) | id.serial_no[3];
    DSD_SNPRINTF(s->info.serial, sizeof s->info.serial, "%016" PRIX64, serial);
    return s->config.serial[0] && serial != requested_serial ? AIRSPY_ERROR_NOT_FOUND : 0;
}

static int
read_rates(airspy_source* s) {
    uint32_t count = 0;
    int rc = airspy_get_samplerates(s->device, &count, 0);
    if (rc != 0) {
        return rc;
    }
    if (count == 0 || count > DSD_AIRSPY_MAX_RATES) {
        return AIRSPY_ERROR_INVALID_PARAM;
    }
    uint32_t rates[DSD_AIRSPY_MAX_RATES];
    rc = airspy_get_samplerates(s->device, rates, count);
    if (rc != 0) {
        return rc;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (rates[i] >= 225000 && rates[i] <= DSD_AIRSPY_MAX_RATE) {
            s->info.rates[s->info.rate_count++] = rates[i];
        }
    }
    std::sort(s->info.rates, s->info.rates + s->info.rate_count);
    return s->info.rate_count ? 0 : AIRSPY_ERROR_INVALID_PARAM;
}

static int
configure_device(airspy_source* s, uint64_t serial) {
    int rc = read_identity(s, serial);
    if (rc == 0) {
        rc = read_rates(s);
    }
    if (rc != 0) {
        return rc;
    }
    uint32_t rate = s->config.sample_rate;
    if (!rate) {
        rate = airspy_pick_default_rate(s->info.rates, s->info.rate_count, AIRSPY_SOURCE_PREFER_LOWEST_RATE);
    }
    rc = airspy_set_sample_type(s->device, AIRSPY_SAMPLE_FLOAT32_IQ);
    if (rc == 0) {
        rc = airspy_source_rate(s, rate);
    }
    if (rc == 0) {
        rc = controls(s, &s->config);
    }
    return rc;
}

airspy_source*
// cppcheck-suppress funcArgNamesDifferentUnnamed -- Both declarations name the context; callback typedef confuses cppcheck.
airspy_source_open(const dsd_airspy_config* config, airspy_source_callback callback, void* context) {
    if (!dsd_airspy_config_valid(config) || !callback) {
        return nullptr;
    }
    uint64_t serial = 0;
    if (config->serial[0] && dsd_parse_hex_u64_n(config->serial, 16, &serial) != 0) {
        return nullptr;
    }
    auto* s = new (std::nothrow) airspy_source;
    if (!s) {
        return nullptr;
    }
    if (dsd_mutex_init(&s->lock) != 0) {
        delete s;
        return nullptr;
    }
    s->callback = callback;
    s->context = context;
    s->config = *config;
    int rc = open_device(s, serial);
    /* An open that wedged logged its one line already (note_open_wedge()). */
    if (!s->wedged.load(std::memory_order_acquire)) {
        rc = checked(rc, "open");
    }
    /* The last open's result, as the RTL-SDR's latch is (#782): an open that succeeds clears an earlier one's error, so
       a reconfigure that failed to open and then reopened the previous stream reports no open/claim error. */
    last_open_error.store(rc, std::memory_order_release);
    if (rc == 0) {
        /* A configuration that met the wedge (#963 D5; its line logged) fails as the receiver's timeout, whatever SDK
           code it returned; the open's latch above keeps the open's own result. */
        rc = control_result(s, checked_on(s, configure_device(s, serial), "configure"));
    }
    if (rc != 0) {
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, rc);
        airspy_source_close(s);
        return nullptr;
    }
    dsd_input_failure_open_succeeded();
    LOG_INFO("Airspy %s: %u samples/s, float IQ\n", s->info.serial, s->info.sample_rate);
    return s;
}

int
airspy_source_start(airspy_source* s) {
    if (!s) {
        return -1;
    }
    AirspyLock guard(&s->lock);
    if (s->wedged.load(std::memory_order_acquire)) {
        return -ETIMEDOUT;
    }
    if (s->started) {
        return -1;
    }
    int rc = checked_on(s, airspy_start_rx(s->device, receive, s), "start");
    if (rc != 0) {
        // The SDK can leave submitted transfers active after thread creation fails; it stops a retired device's too.
        (void)checked_on(s, airspy_stop_rx(s->device), "stop after failed start");
        /* A wedge the start or its cleanup found (#963 D5), logged once: no monitor runs yet to end the session as the
         * receiver's, so the start's failure reports it, as the receiver's timeout (the start's own error, an
         * ordinary one the cleanup then found the wedge behind included, stays in the log). */
        if (s->wedged.load(std::memory_order_acquire)) {
            rc = -ETIMEDOUT;
            dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, rc);
        }
    } else {
        s->generation.fetch_add(1, std::memory_order_relaxed);
    }
    s->started = rc == 0;
    return rc;
}

int
airspy_source_stop(airspy_source* s) {
    if (!s) {
        return -1;
    }
    AirspyLock guard(&s->lock);
    int rc = s->started ? checked_on(s, airspy_stop_rx(s->device), "stop") : 0;
    s->started = false;
    return rc;
}

void
airspy_source_close(airspy_source* s) {
    if (!s) {
        return;
    }
    /* From the source's own sample callback, libairspy's stream thread: its close would neither join nor free the
     * device there (AIRSPY_ERROR_BUSY), so nothing is stopped, closed or released, the descriptor included. No caller
     * closes from there (the callback only fills the input ring); the owner closes from its own thread. */
    if (t_callback_source == s) {
        LOG_ERROR("Airspy: a close from the stream's own sample callback is refused; the source stays open\n");
        return;
    }
    if (s->device) {
        (void)airspy_source_stop(s);
        /* A retired device takes no more USB writes: libairspy keeps it as it is, bias tee included. */
        if (!note_wedge(s, "its stream was stopped")) {
            (void)airspy_set_rf_bias(s->device, 0);
            (void)note_wedge(s, "its bias tee was turned off");
        }
        const int close_rc = airspy_close(s->device);
        /* A close libairspy refused as one from its own stream thread kept the device as it is: the source keeps it
         * and its descriptor, never released while the SDK still wraps it. */
        if (close_rc == AIRSPY_ERROR_BUSY) {
            LOG_ERROR("Airspy: the device could not be closed (busy); the source keeps it\n");
            return;
        }
#ifdef AIRSPY_HAS_WEDGE_QUERY
        /* libairspy keeps a device it finds wedged while it closes, and says so (#963 D5): the pointer stays valid. */
        if (close_rc == AIRSPY_ERROR_WEDGED) {
            (void)note_wedge(s, "it was closed");
        }
#endif
    }
#ifdef AIRSPY_SOURCE_OPENS_FD
    /* Retired before the held marker clears, so the host never finds the connection free and usable (#963 D5). */
    if (s->owns_fd && s->wedged.load(std::memory_order_acquire)) {
        retire_fd(s);
    }
#endif
    if (s->owns_fd) {
        usb_held.store(-1, std::memory_order_release);
    }
    dsd_mutex_destroy(&s->lock);
    delete s;
}

int
airspy_source_running(airspy_source* s) {
    if (!s) {
        return 0;
    }
    AirspyLock guard(&s->lock);
    return s->started && !note_wedge(s, "it was streaming") && airspy_is_streaming(s->device) == AIRSPY_TRUE;
}

int
airspy_source_wedged(const airspy_source* s) {
    return (s && s->wedged.load(std::memory_order_acquire)) ? 1 : 0;
}

uint64_t
airspy_source_progress(const airspy_source* s) {
    return s ? s->progress.load(std::memory_order_relaxed) : 0U;
}

int
airspy_source_reconfiguring(const airspy_source* s) {
    return s ? s->reconfiguring.load(std::memory_order_acquire) : 0;
}

uint64_t
airspy_source_generation(const airspy_source* s) {
    return s ? s->generation.load(std::memory_order_relaxed) : 0U;
}

namespace {
/* Marks a reconfigure() for the stream monitor while it holds the source. */
class Reconfiguring {
    std::atomic<int>* flag;

  public:
    explicit Reconfiguring(std::atomic<int>* f) : flag(f) { flag->store(1, std::memory_order_release); }

    ~Reconfiguring() { flag->store(0, std::memory_order_release); }

    Reconfiguring(const Reconfiguring&) = delete;
    Reconfiguring& operator=(const Reconfiguring&) = delete;
};
} // namespace

/* Write @p value, a sample rate when @p rate, else a frequency. */
static int
write_value(airspy_source* s, uint32_t value, bool rate) {
    return rate ? airspy_set_samplerate(s->device, value) : airspy_set_freq(s->device, value);
}

/* Restart the stream a change stopped; @p rc, the change's result, is returned unless the restart failed. */
static int
restart_stream(airspy_source* s, int rc) {
    int start_rc = checked_on(s, airspy_start_rx(s->device, receive, s), "restart");
    if (start_rc != 0) {
        /* The SDK's stop joins what the failed start left, a retired device's too. */
        (void)checked_on(s, airspy_stop_rx(s->device), "stop after failed restart");
        s->started = false;
        return start_rc;
    }
    s->generation.fetch_add(1, std::memory_order_relaxed);
    return rc;
}

/* libairspy queues raw USB transfers internally. Stop joins its consumer before
 * programming a new frequency, and start resets those queues and its IQ filter. Under the source's lock. */
static int
reconfigure_locked(airspy_source* s, uint32_t value, bool rate) {
    const char* what = rate ? "sample rate" : "frequency";
    uint32_t previous = rate ? s->info.sample_rate : s->frequency;
    if (value == previous) {
        return 0;
    }
    bool restart = s->started;
    int rc = restart ? airspy_stop_rx(s->device) : 0;
    if (rc != 0) {
        if (note_wedge(s, "stop for retune")) {
            s->started = false;
        }
        return checked_on(s, rc, "stop for retune");
    }
    rc = write_value(s, value, rate);
    if (rc == 0) {
        if (rate) {
            s->info.sample_rate = value;
        } else {
            s->frequency = value;
        }
    } else if (note_wedge(s, what)) {
        /* Retired by the change (#963 D5): no rollback write and no restart; the monitor ends the session. */
        s->started = false;
        return rc;
    } else if (previous) {
        int rollback = write_value(s, previous, rate);
        if (rollback != 0) {
            /* The stream monitor must fail the session rather than accept frames
             * whose hardware frequency/rate can no longer be established. */
            s->started = false;
            return checked_on(s, rollback, "retune rollback");
        }
    }
    if (restart) {
        rc = restart_stream(s, rc);
    }
    return checked_on(s, rc, what);
}

/* A frequency or rate change: a retired receiver takes none (#963 D5), before the same-value shortcut, and one the
 * change itself finds retired answers its timeout. */
static int
reconfigure(airspy_source* s, uint32_t value, bool rate) {
    AirspyLock guard(&s->lock);
    if (s->wedged.load(std::memory_order_acquire)) {
        return -ETIMEDOUT;
    }
    Reconfiguring marked(&s->reconfiguring);
    return control_result(s, reconfigure_locked(s, value, rate));
}

int
airspy_source_frequency(airspy_source* s, uint32_t frequency) {
    if (!s || frequency < 24000000U || frequency > 1700000000U) {
        return -1;
    }
    return reconfigure(s, frequency, false);
}

int
airspy_source_rate(airspy_source* s, uint32_t rate) {
    if (!s
        || std::find(s->info.rates, s->info.rates + s->info.rate_count, rate) == s->info.rates + s->info.rate_count) {
        return -1;
    }
    return reconfigure(s, rate, true);
}

int
airspy_source_controls(airspy_source* s, const dsd_airspy_config* config) {
    if (!s || !dsd_airspy_config_valid(config)) {
        return -1;
    }
    AirspyLock guard(&s->lock);
    /* A retired receiver takes no control (#963 D5). */
    if (s->wedged.load(std::memory_order_acquire)) {
        return -ETIMEDOUT;
    }
    int rc = controls(s, config);
    if (rc == 0) {
        s->config = *config;
    } else if (note_wedge(s, "controls") || controls(s, &s->config) != 0) {
        /* A retired device is not written again: its stop is the SDK's join alone. The stop can be what first finds
         * the device retired (#963 D5), so its result is checked while the source still holds the device. */
        (void)checked_on(s, airspy_stop_rx(s->device), "stop after failed controls");
        s->started = false;
    }
    return control_result(s, rc);
}

int
airspy_source_info(airspy_source* s, dsd_airspy_info* info) {
    if (!s || !info) {
        return -1;
    }
    AirspyLock guard(&s->lock);
    *info = s->info;
    info->dropped_samples = s->drops.load(std::memory_order_relaxed);
    return 0;
}

int
airspy_source_set_fd(int fd) {
#ifdef AIRSPY_SOURCE_OPENS_FD
    const std::lock_guard<std::mutex> guard(usb_fd_lock);
    usb_fd.store(fd < 0 ? -1 : fd, std::memory_order_release);
    usb_fd_generation++;
    return 0;
#else
    return fd < 0 ? 0 : -1;
#endif
}

int
airspy_source_fd_retired(void) {
#ifdef AIRSPY_SOURCE_OPENS_FD
    const std::lock_guard<std::mutex> guard(usb_fd_lock);
    const int fd = usb_fd.load(std::memory_order_acquire);
    return (fd >= 0 && usb_fd_generation == usb_fd_retired_generation) ? fd : -1;
#else
    return -1;
#endif
}

int
airspy_source_fd_in_use(void) {
    return usb_held.load(std::memory_order_acquire) >= 0 ? 1 : 0;
}

int
airspy_source_fd_held(void) {
    return usb_held.load(std::memory_order_acquire);
}

int
airspy_source_last_open_error(void) {
    return last_open_error.load(std::memory_order_acquire);
}

void
airspy_source_clear_open_error(void) {
    last_open_error.store(0, std::memory_order_release);
}

#else
airspy_source*
// cppcheck-suppress funcArgNamesDifferentUnnamed -- Both declarations name the context; callback typedef confuses cppcheck.
airspy_source_open(const dsd_airspy_config* config, airspy_source_callback callback, void* context) {
    (void)config;
    (void)callback;
    (void)context;
    LOG_ERROR("Native Airspy support is unavailable in this build. Enable DSD_ENABLE_AIRSPY and install libairspy.\n");
    return nullptr;
}

void
airspy_source_close(airspy_source* s) {
    (void)s;
}

int
airspy_source_start(airspy_source* s) {
    (void)s;
    return -1;
}

int
airspy_source_stop(airspy_source* s) {
    (void)s;
    return -1;
}

int
airspy_source_running(airspy_source* s) {
    (void)s;
    return 0;
}

uint64_t
airspy_source_progress(const airspy_source* s) {
    (void)s;
    return 0U;
}

int
airspy_source_reconfiguring(const airspy_source* s) {
    (void)s;
    return 0;
}

uint64_t
airspy_source_generation(const airspy_source* s) {
    (void)s;
    return 0U;
}

int
airspy_source_frequency(airspy_source* s, uint32_t frequency) {
    (void)s;
    (void)frequency;
    return -1;
}

int
airspy_source_rate(airspy_source* s, uint32_t rate) {
    (void)s;
    (void)rate;
    return -1;
}

int
airspy_source_controls(airspy_source* s, const dsd_airspy_config* config) {
    (void)s;
    (void)config;
    return -1;
}

int
airspy_source_info(airspy_source* s, dsd_airspy_info* info) {
    (void)s;
    (void)info;
    return -1;
}

int
airspy_source_set_fd(int fd) {
    return fd < 0 ? 0 : -1;
}

int
airspy_source_fd_in_use(void) {
    return 0;
}

int
airspy_source_fd_held(void) {
    return -1;
}

int
airspy_source_fd_retired(void) {
    return -1;
}

int
airspy_source_wedged(const airspy_source* s) {
    (void)s;
    return 0;
}

int
airspy_source_last_open_error(void) {
    return 0;
}

void
airspy_source_clear_open_error(void) {}

int
airspy_source_list(uint64_t* serials, int capacity) {
    (void)serials;
    (void)capacity;
    return -1;
}
#endif
