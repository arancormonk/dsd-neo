// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_ANDROID_RUN_STATUS_H_
#define DSD_NEO_ANDROID_RUN_STATUS_H_
#include <dsd-neo/core/opts.h>
#include <dsd-neo/runtime/input_failure.h>
#include <stdint.h>
#include <string.h>

#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>
#endif

namespace dsd_android {
// Values cross JNI in nativeLifecycleStatus; keep DsdNative.kt in sync.
enum RunReason { kRunPending = 0, kRunCompleted = 1, kRunCancelled = 2, kRunFailed = 3 };

/** Why a run ended (#647). The first one accepted is kept for the rest of the run. */
enum RunEndCause {
    kEndNone = 0,
    kEndUser = 1,           // StopCause.USER
    kEndDetached = 2,       // StopCause.DEVICE_DETACHED: the USB detach broadcast stopped it
    kEndReceiverFailed = 3, // the radio layer committed the receiver's ending (dsd_input_failure_receiver_ended())
    kEndLifecycle = 4,      // StopCause.LIFECYCLE, and any cause a stop did not name
    kEndSwitch = 5          // StopCause.SWITCH: GPS roaming ended the session to start a nearer site (#786)
};

/** The local receiver a session was configured with; rtl_tcp and every non-radio input are kReceiverNone. */
enum ReceiverSource { kReceiverNone = 0, kReceiverRtl = 1, kReceiverAirspy = 2 };

/**
 * Why one start attempt failed before any native run could report it (#782). These continue dsd_input_failure_kind
 * (1-7) in the one failure kind the UI reads (DecoderHost::inputFailureKind, Main.qml's failureMessage()), and belong
 * to the attempt the host is following: a later record of an older session never replaces one. The host makes
 * kAttemptPreviousStopping (a start refused while the service was not idle) and kAttemptUndelivered (the service took
 * no start within kStartGraceMs). The service names the others in its lifecycle record's "failureKind", as the wire
 * values attempt_failure_from_wire() reads: failures between its IDLE->STARTING and nativeConfigure().
 */
enum AttemptFailureKind {
    kAttemptNone = 0,
    kAttemptPreviousStopping = 8, // "previous_stopping"
    kAttemptUndelivered = 9,      // host only
    kAttemptUsbPermission = 10,   // "usb_permission"
    kAttemptUsbOpenFailed = 11,   // "usb_open_failed"
    kAttemptUsbGone = 12,         // "usb_gone"
    /* A start naming an RTL-SDR serial: the service's text says which serial and what to do, and Main.qml leads with
       it (UsbSessionTake.message). */
    kAttemptUsbSerialDuplicate = 13, // "usb_serial_duplicate": two readable dongles carry the serial
    kAttemptUsbSerialMissing = 14,   // "usb_serial_missing": no attached dongle carries it
    /* The start's arguments refused for their structure (#1037), before any receiver is taken: the service's text
       names the option or argument, never a value, and Main.qml leads with it. */
    kAttemptConfiguration = 15 // "configuration"
};

/** A DecoderService "failureKind" wire value; empty, null or unknown is kAttemptNone. */
inline AttemptFailureKind
attempt_failure_from_wire(const char* wire) {
    if (wire == nullptr) {
        return kAttemptNone;
    }
    if (strcmp(wire, "previous_stopping") == 0) {
        return kAttemptPreviousStopping;
    }
    if (strcmp(wire, "usb_permission") == 0) {
        return kAttemptUsbPermission;
    }
    if (strcmp(wire, "usb_open_failed") == 0) {
        return kAttemptUsbOpenFailed;
    }
    if (strcmp(wire, "usb_gone") == 0) {
        return kAttemptUsbGone;
    }
    if (strcmp(wire, "usb_serial_duplicate") == 0) {
        return kAttemptUsbSerialDuplicate;
    }
    if (strcmp(wire, "usb_serial_missing") == 0) {
        return kAttemptUsbSerialMissing;
    }
    if (strcmp(wire, "configuration") == 0) {
        return kAttemptConfiguration;
    }
    return kAttemptNone;
}

/**
 * How long the USB detach broadcast owns an unplug before the reader's own report of it ends the session (#647).
 * Android delivers the broadcast on its main thread, often after librtlsdr's reader has already returned -1; the grace
 * lets the broadcast's stop arrive first, so the session ends as "detached" rather than as a receiver failure.
 */
constexpr uint32_t kUnplugOwnerGraceMs = 2000;

/** Process-wide radio policy for the Android host; nativeInit installs it before any session is configured. */
inline void
install_receiver_policy() {
#ifdef USE_RADIO
    rtl_device_set_unplug_owner_grace_ms(kUnplugOwnerGraceMs);
#endif
}

/** A StopCause wire value. Anything else is a teardown, as StopCause.fromWire() reads it. */
inline RunEndCause
end_cause_from_wire(const char* wire) {
    if (wire == nullptr) {
        return kEndLifecycle;
    }
    if (strcmp(wire, "user") == 0) {
        return kEndUser;
    }
    if (strcmp(wire, "detached") == 0) {
        return kEndDetached;
    }
    if (strcmp(wire, "switch") == 0) {
        return kEndSwitch;
    }
    return kEndLifecycle;
}

/** The local receiver an input spec names, as the bootstrap leaves it in dsd_opts::audio_in_dev. */
inline ReceiverSource
receiver_source_for_input(const char* dev) {
    if (dsd_opts_audio_in_dev_is_rtl_spec(dev)) {
        return kReceiverRtl;
    }
    if (dsd_opts_audio_in_dev_is_airspy_spec(dev)) {
        return kReceiverAirspy;
    }
    return kReceiverNone;
}

/** One session's latched lifecycle facts, independent of the snapshot consumer.
 * The JNI owner protects this with its own short-held mutex, never the configure
 * lock: a status poll must not block the UI behind a slow device open. */
struct RunStatus {
    uint64_t session_id = 0;
    bool initialized = false;
    RunReason reason = kRunPending;
    int run_code = 0;
    int device_error = 0;
    dsd_input_failure input_failure = {};
    RunEndCause end_cause = kEndNone;
    ReceiverSource receiver_source = kReceiverNone;

    void
    begin(uint64_t id) {
        *this = RunStatus();
        session_id = id;
    }

    /** The bootstrap accepted the session's configuration; @p source is its configured receiver. */
    void
    note_configured(ReceiverSource source) {
        receiver_source = source;
    }

    void
    mark_initialized() {
        initialized = true;
    }

    /**
     * Whether the session is configured or running with a local RTL-SDR or Airspy. Ends with the run's result: a
     * USB detach after that concerns no session.
     */
    bool
    uses_local_receiver() const {
        return session_id != 0 && reason == kRunPending && receiver_source != kReceiverNone;
    }

    /**
     * Accept @p cause as the run's ending unless one was already accepted. A committed receiver ending
     * (@p receiver_ended) is older than any cause still arriving, so it is taken first. A finished run takes nothing.
     */
    void
    note_end(RunEndCause cause, bool receiver_ended) {
        if (session_id == 0 || reason != kRunPending || end_cause != kEndNone) {
            return;
        }
        end_cause = receiver_ended ? kEndReceiverFailed : cause;
    }

    void
    finish(int code, bool cancelled, int native_device_error) {
        run_code = code;
        device_error = native_device_error;
        reason = cancelled ? kRunCancelled : (code == 0 ? kRunCompleted : kRunFailed);
    }

    /**
     * The service cancelled a configured session that never ran (#782): its attempt was retired during configure.
     * The session no longer owns its receiver, so a detach after this concerns no session.
     */
    void
    discard_configured() {
        if (session_id == 0 || reason != kRunPending) {
            return;
        }
        receiver_source = kReceiverNone;
        finish(0, true, 0);
    }
};

/**
 * nativeStop: latch the stop's @p cause before the exit flag is raised. A user Stop latched here wins over a receiver
 * ending the radio layer commits later (a stop and an unplug report can cross in rtl_device_end_for_receiver()), and
 * an ending committed earlier wins over the stop. The caller holds the lifecycle-status lock.
 *
 * The one upgrade (#786): a user Stop during a roaming switch's drain replaces the switch, as it also abandons the
 * uploads the switch was draining, so the run reads as ended by the user. Nothing else replaces a latched cause.
 */
inline void
note_stop_cause(RunStatus& status, RunEndCause cause) {
    if (cause == kEndUser && status.end_cause == kEndSwitch && status.reason == kRunPending) {
        status.end_cause = kEndUser;
        return;
    }
    status.note_end(cause, dsd_input_failure_receiver_ended() != 0);
}

/**
 * Publish the radio layer's committed receiver ending while the run still goes, so the UI hears of it before the
 * engine's cleanup ends. Not the raw failure latch: an Airspy reconfigure can latch a device failure and roll back.
 * The caller holds the lifecycle-status lock.
 */
inline void
note_receiver_fact(RunStatus& status) {
    status.note_end(kEndNone, dsd_input_failure_receiver_ended() != 0);
}

/** The open/claim error of the session's own receiver (#782): the RTL-SDR's or the Airspy's latch, none for any other
 * input. Each is latched apart from device ownership and cleared by the next configure. */
inline int
receiver_open_error(ReceiverSource source) {
#ifdef USE_RADIO
    if (source == kReceiverRtl) {
        return rtl_device_last_open_error();
    }
    if (source == kReceiverAirspy) {
        return rtl_device_airspy_last_open_error();
    }
#else
    (void)source;
#endif
    return 0;
}

/** Collect the engine's terminal result after its input cleanup. The device
 * error is latched separately from device ownership and must be copied before
 * the next configure clears it. The caller holds the lifecycle-status lock. */
inline void
collect_run_result(RunStatus& status, int code, bool cancelled) {
    const int device_error = receiver_open_error(status.receiver_source);
    // An ending no poll saw is still this run's.
    note_receiver_fact(status);
    status.finish(code, cancelled, device_error);
    dsd_input_failure_get(&status.input_failure);
}
} // namespace dsd_android
#endif
