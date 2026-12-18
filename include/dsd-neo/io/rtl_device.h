// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RTL-SDR device I/O public API.
 *
 * Declares the opaque `rtl_device` handle and functions for configuring and
 * streaming samples from an RTL-SDR, including optional offset tuning, gain
 * control, PPM correction, and asynchronous USB ingestion into an input ring.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEVICE_H_
#define DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEVICE_H_

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/io/rate_plan.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handle for RTL-SDR device */
struct rtl_device;
struct input_ring_state;
struct dsd_iq_capture_writer;

/**
 * @brief Optional SoapySDR-specific startup controls.
 *
 * String pointers may be NULL or empty. bandwidth_hz uses -1 for profile/default
 * behavior, 0 for driver automatic/no explicit bandwidth request, and positive
 * values for a requested hardware bandwidth in Hz.
 *
 * center_freq_hz is the intended startup center frequency. Configuration runs before the
 * tuner is programmed, so profiles that pick an antenna per band (for example the SDDC
 * HF/VHF ports) need it here; 0 disables antenna auto-selection.
 */
struct rtl_soapy_config {
    const char* profile;
    const char* antenna;
    const char* clock_source;
    const char* gains;
    const char* stream_format;
    int bandwidth_hz;
    const char* settings;
    uint32_t center_freq_hz;
};

/**
 * @brief Create and initialize a local RTL-SDR device over USB (librtlsdr).
 *
 * @param dev_index Device index to open.
 * @param input_ring Pointer to input ring for incoming I/Q data.
 * @return Pointer to rtl_device handle, or NULL on failure.
 */
struct rtl_device* rtl_device_create(int dev_index, struct input_ring_state* input_ring);

/** The open error of a dongle chosen by serial that could not be opened: none, or more than one readable device,
 * carries the serial, or the device opened (or handed over as a descriptor) reports another
 * (rtl_device_last_open_error()). LIBUSB_ERROR_NOT_FOUND's value. */
#define RTL_DEVICE_ESERIAL (-5)

/**
 * @brief rtl_device_create(), choosing the dongle by USB serial when @p serial is non-empty.
 *
 * The serial is looked up at this open (librtlsdr's indexes change between opens; rtl_device_find_serial()), the
 * device found is opened, and its handle is kept only when it reports exactly @p serial. A handle that reports
 * another is refused and never streamed: closed with no setting of this project's written to it (no tuning, gain,
 * bias tee or FIFO reset), and the serial looked up once more; then the open fails with RTL_DEVICE_ESERIAL, as it does
 * when no single readable device carries the serial. librtlsdr's own open (rtlsdr_open()) has by then claimed and
 * initialised that dongle, which cannot be avoided: its serial can only be read on the opened handle (a dongle
 * plugged into the looked-up index in that instant is initialised, never streamed). With a pre-opened descriptor
 * (rtl_device_set_preopened_fd()) nothing is enumerated, and the dongle behind it must report @p serial through the
 * descriptor before anything opens or initialises it, and again on the opened handle, or the open fails with
 * RTL_DEVICE_ESERIAL and the descriptor is handed back. An empty or NULL @p serial opens @p dev_index
 * as rtl_device_create() does.
 *
 * @param dev_index Device index to open when @p serial is empty.
 * @param serial The USB serial to open, or NULL / "".
 * @param input_ring Pointer to input ring for incoming I/Q data.
 * @param out_dev_index Receives the index opened (may be NULL): for a serial, the index it was found at.
 * @return Pointer to rtl_device handle, or NULL on failure.
 */
struct rtl_device* rtl_device_create_selected(int dev_index, const char* serial, struct input_ring_state* input_ring,
                                              int* out_dev_index);

/**
 * @brief The USB serial of the dongle @p dev opened, as verified on its handle: the serial it was chosen by, or for
 *        one chosen by index the serial of its verified USB identity (stall recovery's; not known without libusb).
 *
 * @return 0 with the serial in @p out, or -1 when not known, @p dev is no USB device, or it does not fit.
 */
int rtl_device_usb_serial(const struct rtl_device* dev, char* out, size_t out_size);

/** Last local USB open/claim error, preserving librtlsdr/libusb's negative code
 * (including LIBUSB_ERROR_BUSY). Atomic, safe to read after engine cleanup.
 * Clear at session start so a non-USB run cannot inherit a previous USB failure. */
int rtl_device_last_open_error(void);
void rtl_device_clear_open_error(void);

/**
 * @brief Hand the next USB open an already-open device file descriptor.
 *
 * Android applications cannot open `/dev/bus/usb` nodes themselves: the descriptor
 * comes from `UsbDeviceConnection.getFileDescriptor()` in Java. While one is set,
 * USB device discovery is bypassed — the engine skips enumeration (which would
 * report no devices) and rtl_device_create() wraps this descriptor instead of
 * opening by index. The caller keeps ownership and must keep it open for the
 * lifetime of the device.
 *
 * Recording the descriptor and bypassing enumeration are platform-uniform, which
 * keeps the engine's decision reachable from a host test. Actually opening from it
 * is not: only builds where rtl_device_preopened_fd_supported() is true can, and
 * anywhere else the open falls through to opening by index — which, with
 * enumeration bypassed, means opening whichever device sits at the configured
 * index. Callers that can be built either way must check support first.
 *
 * @param sys_fd Open USB file descriptor, or -1 to clear.
 */
void rtl_device_set_preopened_fd(int sys_fd);

/**
 * @brief Whether a pre-opened USB descriptor is currently set.
 *
 * @return 1 when set, 0 otherwise.
 */
int rtl_device_preopened_fd_is_set(void);

/**
 * @brief Whether the engine currently has the pre-opened descriptor wrapped.
 *
 * Distinct from rtl_device_preopened_fd_is_set(), which only reports that one was
 * recorded. This is what the descriptor's owner must poll before closing the
 * connection behind it: the engine takes the descriptor part way into a run and
 * gives it back before the run ends, so neither "a descriptor is set" nor "the
 * engine is running" brackets the period during which closing it would pull the
 * file out from under an in-flight USB transfer.
 *
 * Raised before the wrap is attempted and lowered only after the device is closed,
 * so it is never clear while libusb still holds the descriptor. Clearing the slot
 * with rtl_device_set_preopened_fd(-1) does not lower it -- a device already open
 * keeps working, by design.
 *
 * @return 1 while the descriptor is in use, 0 otherwise.
 */
int rtl_device_preopened_fd_in_use(void);

/**
 * @brief The pre-opened descriptor the engine holds, or -1 when it holds none (#782).
 *
 * The descriptor rtl_device_preopened_fd_in_use() is about: taken from the slot in
 * the same step that marks it held, so once rtl_device_set_preopened_fd() has
 * returned, a descriptor it replaced is either reported here or can no longer be
 * taken. An owner that retired a connection waits only while its own descriptor is
 * held, never on a later session's.
 *
 * @return The held descriptor, or -1.
 */
int rtl_device_preopened_fd_held(void);

/**
 * @brief Hand the next USB open a descriptor, saying whether its dongle owes a USB reset first (#782).
 *
 * rtl_device_set_preopened_fd() with the reset obligation bound to @p sys_fd in the
 * same step: the Android host passes @p reset_first nonzero when the attachment
 * behind the descriptor owes a reset (a stall wedged its bulk stream, and reopening
 * the same device does not clear that). Every publish replaces the obligation, so
 * one never outlives the descriptor it was handed with: -1, or a descriptor with
 * @p reset_first 0, clears it. rtl_device_set_preopened_fd() is this with 0.
 *
 * The open that takes @p sys_fd resets the device first (USBDEVFS_RESET, Android
 * only) and consumes the obligation when the reset succeeded; a refused reset opens
 * without one and keeps it.
 *
 * @param sys_fd Open USB file descriptor, or -1 to clear.
 * @param reset_first Nonzero when the device owes a reset before it is opened.
 */
void rtl_device_publish_preopened_fd(int sys_fd, int reset_first);

/**
 * @brief The descriptor whose dongle owes a USB reset before its next open, or -1 (#782).
 *
 * The physical "reset before the next open" requirement, apart from how the session
 * ended. Besides a publish (rtl_device_publish_preopened_fd()), the engine sets it
 * for the descriptor it holds when the progress monitor's stall verdict is reached
 * or a stall recovery retires the reader, before any grace and whatever Stop follows,
 * and clears it once samples arrive after that verdict or a USB reset succeeded. The
 * Android host reads it for the attachment it handed that descriptor with and keeps
 * it across sessions and process restarts. Lock-free.
 *
 * @return The descriptor, or -1.
 */
int rtl_device_preopened_fd_reset_owed(void);

/**
 * @brief The published descriptor when its connection is retired, or -1 (#963).
 *
 * A dongle that stopped completing USB transfers (librtlsdr retired its handle: a bulk drain or a synchronous control
 * missed its deadline) retires the connection the host published at the descriptor's take, while the host still
 * publishes it. The engine never opens a retired connection again, and its dongle owes a USB reset
 * (rtl_device_preopened_fd_reset_owed()). Bound to that publish, not to the descriptor's number: a fresh connection
 * published with the same number is not retired. The Android host replaces a retired connection before the next
 * session takes it. Takes the slot's short lock.
 *
 * @return The descriptor, or -1.
 */
int rtl_device_preopened_fd_retired(void);

/**
 * @brief Whether @p dev's receiver stopped completing USB transfers (#963): an RTL-SDR whose handle librtlsdr retired,
 * or an Airspy libairspy retired, recorded with its one error line. A start that fails on such a receiver before its
 * reader or monitor runs reports the input failure from this (nothing else would).
 *
 * @return 1 when wedged, else 0 (any other backend, or NULL).
 */
int rtl_device_receiver_wedged(const struct rtl_device* dev);

/**
 * @brief Whether this build can open a device from a pre-opened descriptor.
 *
 * Requires Android and a librtlsdr providing `rtlsdr_open_fd()`. Where this is 0,
 * rtl_device_set_preopened_fd() records a descriptor that nothing will consume.
 *
 * @return 1 when supported, 0 otherwise.
 */
int rtl_device_preopened_fd_supported(void);

/**
 * @brief Set how long a USB receiver's failure waits before it ends the session.
 *
 * When a USB receiver stops delivering for a reason other than a stop (its reader returned: unplugged, or its transfers
 * gave out; or it sent no samples for 5 s, which the sample-progress monitor notices), the session ends for it as a
 * device failure. Where something else owns an unplug's outcome -- on Android, the USB detach
 * broadcast, which stops the engine itself -- that owner needs a moment to act first: during the grace the failure
 * polls the session, and a stop or an exit request inside it keeps the failure silent. Only once the grace runs out is
 * the failure reported and the receiver's ending committed (dsd_input_failure_receiver_ended()).
 *
 * Process-wide, read when a failure is raised. The Android host sets 2000 ms at startup; every other build keeps the
 * default 0, which reports at once. An allocation failure (-ENOMEM) is the host's, not the receiver's, and never waits.
 *
 * @param ms Grace in milliseconds; 0 for none.
 */
void rtl_device_set_unplug_owner_grace_ms(uint32_t ms);

/**
 * @brief The grace rtl_device_set_unplug_owner_grace_ms() set (default 0).
 *
 * @return Grace in milliseconds.
 */
uint32_t rtl_device_unplug_owner_grace_ms(void);

/**
 * @brief Create and initialize a remote RTL-SDR stream via rtl_tcp.
 *
 * Connects to an rtl_tcp server (default port 1234) and reads its 12-byte header ("RTL0", tuner type, gain count;
 * nothing follows it but I/Q). The connect and the header read are bounded and give up when the process is asked to
 * exit. Sample bytes from the TCP stream are widened and pushed into the same input ring used by the USB backend.
 *
 * A lost connection is reconnected by the device's reader, which hands the new connection to the stream's controller
 * through the recovery callback (rtl_device_set_recovery_callback(), rtl_device_tcp_handoff_take()); until the
 * controller published it (rtl_device_tcp_publish_handoff()) the device has no stream and every setter returns
 * RTL_DEVICE_ENOTCONN. Without a callback the reader publishes it itself.
 *
 * @param host Remote hostname or IP (e.g., "127.0.0.1").
 * @param port Remote TCP port (e.g., 1234).
 * @param input_ring Pointer to input ring for incoming I/Q data.
 * @param autotune_enabled Enable rtl_tcp adaptive buffering/autotune at startup (1=on, 0=off).
 * @return Pointer to rtl_device handle, or NULL on failure.
 */
struct rtl_device* rtl_device_create_tcp(const char* host, int port, struct input_ring_state* input_ring,
                                         int autotune_enabled);

/** Native Airspy factory. Copies configuration; the ring must outlive the device.
 * Returns NULL on unavailable support, invalid settings, or driver failure. */
struct rtl_device* rtl_device_create_airspy(const dsd_airspy_config* config, struct input_ring_state* ring);
int rtl_device_airspy_info(struct rtl_device* dev, dsd_airspy_info* info);
int rtl_device_airspy_controls(struct rtl_device* dev, const dsd_airspy_config* config);
int rtl_device_airspy_list(uint64_t* serials, int capacity);
int rtl_device_airspy_set_preopened_fd(int fd);
int rtl_device_airspy_preopened_fd_in_use(void);
/** The descriptor the Airspy holds, or -1; as rtl_device_preopened_fd_held() is for the RTL-SDR (#782). */
int rtl_device_airspy_preopened_fd_held(void);
/** The Airspy's published descriptor when its connection is retired, or -1; as rtl_device_preopened_fd_retired() is
 * for the RTL-SDR (#963). An Airspy owes no USB reset: the host replaces the connection. */
int rtl_device_airspy_preopened_fd_retired(void);
/** The Airspy's last open/claim error, as rtl_device_last_open_error() is the RTL-SDR's: 0 once an open succeeds, and
 * cleared at session start. */
int rtl_device_airspy_last_open_error(void);
void rtl_device_airspy_clear_open_error(void);

/**
 * @brief Create and initialize an RX source through SoapySDR.
 *
 * @param soapy_args Opaque Soapy device arguments string (may be empty).
 * @param input_ring Pointer to input ring for incoming I/Q data.
 * @return Pointer to rtl_device handle, or NULL on failure.
 */
struct rtl_device* rtl_device_create_soapy(const char* soapy_args, struct input_ring_state* input_ring);

/**
 * @brief Apply SoapySDR-specific profile and capability-aware startup options.
 *
 * Must be called after rtl_device_create_soapy() and before rtl_device_start_async().
 * Returns 0 for success, negative for failure/unsupported backend.
 */
int rtl_device_configure_soapy(struct rtl_device* dev, const struct rtl_soapy_config* config);

/**
 * @brief Destroy an RTL-SDR device and free resources.
 *
 * @param dev Pointer to rtl_device handle.
 */
void rtl_device_destroy(struct rtl_device* dev);

/**
 * @brief Restart the device's reader for an external backend's retune (a rigctl peer that moved the radio feeding this
 * input), whose boundary the device never saw: an rtl_tcp reader drops its partial slice and byte carry, as for a
 * retune of the device's own, and also the I byte it holds and the whole chunk it next takes (any byte received
 * before that chunk boundary may be the channel left's). A chunk the reader is already writing lands before this
 * returns (a bounded wait; a chunk's processing never waits on the network), so an input purge requested after it
 * takes that chunk too; a wait that runs out poisons that chunk instead, so none of its writes survives. Other
 * backends stage nothing: a no-op there.
 *
 * @param dev Device handle (NULL: no-op).
 */
void rtl_device_discard_staged_input(struct rtl_device* dev);

/**
 * @brief Set device center frequency.
 *
 * An I/Q replay has no tuner: this setter and every other tuner setter below (sample rate, gain, nearest gain, PPM,
 * direct sampling, offset tuning, tuner bandwidth, bias tee, rtl_tcp autotune, xtal, test mode, IF gain) return
 * DSD_ERR_NOT_SUPPORTED on it, an unchanged value included, before they change or cache anything. The getters go on
 * reporting what the capture recorded.
 *
 * @param dev RTL-SDR device handle.
 * @param frequency Frequency in Hz.
 * @return 0 on success, DSD_ERR_NOT_SUPPORTED on an I/Q replay, negative on failure.
 */
int rtl_device_set_frequency(struct rtl_device* dev, uint32_t frequency);

/**
 * @brief Set device sample rate.
 *
 * @param dev RTL-SDR device handle.
 * @param samp_rate Sample rate in Hz.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_sample_rate(struct rtl_device* dev, uint32_t samp_rate);

/**
 * @brief Set device sample rate and report the rate written.
 *
 * As rtl_device_set_sample_rate(), with the rate the device was given in @p out_written_hz on success: for SoapySDR
 * the advertised rate nearest @p samp_rate, which a driver that lists a few rates can snap to; for the other backends
 * @p samp_rate itself.
 *
 * @param dev RTL-SDR device handle.
 * @param samp_rate Sample rate in Hz.
 * @param out_written_hz The rate written (optional).
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_sample_rate_written(struct rtl_device* dev, uint32_t samp_rate, uint32_t* out_written_hz);

/**
 * @brief Report the sample rate the backend would deliver for a requested rate.
 *
 * Pure query; the device is not reconfigured. Backends with a fixed rate grid answer
 * with the nearest supported entry, so the rate chain can choose decimation for the
 * rate that will actually arrive instead of the one that was asked for.
 *
 * @param dev RTL-SDR device handle.
 * @param requested Desired rate in Hz.
 * @param out_actual Receives the deliverable rate in Hz.
 * @return 0 on success, negative when the backend cannot answer.
 */
int rtl_device_nearest_supported_rate(struct rtl_device* dev, uint32_t requested, uint32_t* out_actual);

/**
 * @brief Report the rate rtl_device_set_sample_rate() would write for a requested rate.
 *
 * Pure query; the device is not reconfigured. A SoapySDR device answers with the advertised rate nearest
 * @p requested, without the profile's preferred rate that rtl_device_nearest_supported_rate() plans with; other
 * backends, a native Airspy included (which rtl_device_nearest_supported_rate() answers with the rate it runs), with
 * @p requested.
 *
 * @param dev RTL-SDR device handle.
 * @param requested Rate in Hz.
 * @param out_written Receives the rate the write would program, in Hz.
 * @return 0 on success, negative when the backend cannot answer.
 */
int rtl_device_rate_written_for(struct rtl_device* dev, uint32_t requested, uint32_t* out_written);

/**
 * @brief Report the rate to write for a requested rate, among those not above a limit.
 *
 * Pure query; the device is not reconfigured. A SoapySDR device answers with the advertised rate nearest
 * @p requested among the advertised rates at or below @p max_hz (each a rate a write of it keeps), without the
 * profile's preferred rate; other backends with @p requested when it is at or below @p max_hz.
 *
 * @param dev RTL-SDR device handle.
 * @param requested Rate in Hz.
 * @param max_hz The highest rate to answer with, in Hz.
 * @param out_written Receives the rate to write, in Hz.
 * @return 0 on success, negative when the backend cannot answer or advertises nothing at or below @p max_hz.
 */
int rtl_device_rate_written_within(struct rtl_device* dev, uint32_t requested, uint32_t max_hz, uint32_t* out_written);

/**
 * @brief The rate planner's backend for @p dev (issue #806, <dsd-neo/io/rate_plan.h>).
 *
 * An Airspy and a SoapySDR device may force their own rate and step it to the DSP bandwidth; an RTL-SDR, rtl_tcp and
 * no device at all (NULL) run the rate asked for. An I/Q replay plans its chain itself and answers
 * DSD_RATE_PLAN_BACKEND_REPLAY_EXACT, which never steps, whether or not its reader resamples. A raw I/Q stream
 * (issue #743) answers the backend its general plan names (dsd_iq_plan_general_rate()): REPLAY_RESAMPLED when its
 * reader resamples it to the DSP input rate, REPLAY_EXACT when it runs at its own rate. Neither steps, so the
 * difference only labels the stream's chain; a replay's answer stays as it was.
 *
 * @return A dsd_rate_plan_backend value.
 */
dsd_rate_plan_backend rtl_device_rate_plan_backend(const struct rtl_device* dev);

/**
 * @brief The Signal search clip level of @p dev's float samples (dsd_signal_capture.clip_level).
 *
 * A component counts as clipped at or above it: the cu8 rails (bytes 0 and 255) count and the codes next to them do
 * not. An RTL-SDR or rtl_tcp server, and a cu8 replay, widen bytes with (x - 127.5) / 127.5 (rails at 1.0, the next
 * codes at 0.992): 0.996. With the combined transform off (DSD_NEO_COMBINE_ROT=0, or a cu8 replay recorded with it) a
 * capture that carries the Fs/4 shift rotates bytes (255 - x mirrors them on three phases of four) and widens them with
 * (x - 128) / 127.5 instead (rails at 0.996 and 1.004; byte 1 after the rotation, at 0.996, counts with byte 0, as the
 * input-level meter's cu8 rule does): 0.992. Every other source (Airspy, SoapySDR, a CF32 or CS16 replay, NULL) answers
 * DSD_SIGNAL_CLIP_LEVEL_DEFAULT. On an Airspy (native or through SoapySDR) the clip level is not a reliable indication
 * of ADC overload: libairspy's real-to-complex conversion keeps an in-band signal at about half of full scale even at
 * the ADC's rails (derived from its code), so its samples rarely reach the level.
 *
 * Reads only what the device was created with, so any thread may ask while the device exists.
 *
 * @param fs4_shift_active Whether a live capture carries the Fs/4 shift now (the caller's view, as it describes the
 *        capture's rotation); a replay keeps the shift it was recorded with.
 */
float rtl_device_signal_clip_level(const struct rtl_device* dev, int fs4_shift_active);

/**
 * @brief The Fs/4 rotation in Hz that @p dev's samples carry when they reach the demodulator
 * (dsd_signal_capture.rotation_hz).
 *
 * A live capture is rotated by a quarter of the rate it is fed at (@p rate_hz) while it carries the shift. An I/Q
 * replay applies the geometry it was recorded with: no rotation for a recording made without the shift, and for one
 * made with it a quarter of the capture's rate, which the replay rotates by before it resamples, so the same shift in
 * Hz reaches a resampled replay's demodulator.
 *
 * Reads only what the device was created or opened with, so any thread may ask while the device exists.
 *
 * @param fs4_shift_active Whether a live capture carries the Fs/4 shift now; a replay keeps the shift it was recorded
 *        with.
 * @param rate_hz The rate the demodulator is fed at.
 */
int32_t rtl_device_signal_rotation_hz(const struct rtl_device* dev, int fs4_shift_active, uint32_t rate_hz);

/**
 * @brief The Signal search and quiet measurement geometry policy of @p dev's captures
 * (dsd_signal_capture.geometry, a dsd_signal_capture_geometry value).
 *
 * DSD_SIGNAL_GEOMETRY_AIRSPY_CENTRED for a native Airspy, which is tuned on the channel and whose hardware centre
 * carries no DC artifact (libairspy removes the ADC's DC and its real-to-complex conversion moves the IF's DC to the
 * capture's band edge, derived from its code), so no hardware-DC exclusion applies. DSD_SIGNAL_GEOMETRY_DEFAULT for
 * every other source (an RTL-SDR, rtl_tcp, SoapySDR including a SoapySDR Airspy, an I/Q replay) and NULL. The policy
 * says nothing about spurs or overload.
 *
 * Reads only what the device was created with, so any thread may ask while the device exists.
 */
int rtl_device_signal_geometry(const struct rtl_device* dev);

/**
 * @brief The receiver behind @p dev's captures (dsd_signal_capture.receiver, a dsd_signal_capture_receiver value).
 *
 * For a SoapySDR device, from the factory SoapySDR selected to open it (the enumeration record's driver, or with no
 * record the arguments' driver= as the SDK parses them) and the driver and hardware keys it reported, taken only as
 * evidence of an Airspy; argument text and the requested profile play no part. Latched over the open and every
 * configure: DSD_SIGNAL_RECEIVER_SOAPY_UNKNOWN for a proxy (the remote factory, auto-discovered or not) whatever its
 * device forwards, or a factory dsd-neo does not know; DSD_SIGNAL_RECEIVER_SOAPY_AIRSPY when anything named an Airspy
 * (an Airspy HF+ is not one), so a bare -i soapy that opened an Airspy is one; DSD_SIGNAL_RECEIVER_OTHER for a known
 * local factory. DSD_SIGNAL_RECEIVER_OTHER for every other backend (a
 * native Airspy included: its own policy, DSD_SIGNAL_GEOMETRY_AIRSPY_CENTRED) and NULL.
 *
 * The SoapySDR identity is published atomically (configure may add to it), so any thread may ask while the device
 * exists.
 */
int rtl_device_signal_receiver(const struct rtl_device* dev);

/**
 * @brief Query the current device sample rate.
 *
 * USB backend returns the actual rate reported by librtlsdr
 * (which may differ slightly from the requested value). The rtl_tcp
 * backend returns the last programmed value. A SoapySDR read-back of
 * INT_MAX Hz or more returns INT_MAX, a rate above every capture ceiling,
 * so it is refused rather than taken for a device that reported none.
 *
 * @param dev RTL-SDR device handle.
 * @return Sample rate in Hz (non-negative) or negative on error.
 */
int rtl_device_get_sample_rate(struct rtl_device* dev);

/**
 * @brief Whether a retune may leave a capture setting @p dev already holds unwritten (issue #782 D3).
 *
 * Only a USB RTL-SDR answers 1: librtlsdr reports each write's result from the dongle, and the per-tuner audit says
 * which settings its tune keeps (rtl_device_capture_retune_resets()). An rtl_tcp server answers 0 (issue #782 gate r4
 * K2): its protocol has no acknowledgement, so a write the server or its dongle refused (a gain it could not set)
 * would be recorded as taken and skipped on every later hop; every hop writes every setting, as before D3. A
 * SoapySDR device answers 0 for every driver (a driver's tune can move what was recorded, and none was checked on
 * hardware), an Airspy skips a same-value write itself, and an I/Q replay has nothing to program.
 *
 * @param dev RTL-SDR device handle.
 * @param out_generation Receives a count that moves each time a USB recovery reopened the dongle and put its settings
 * back without the caller. What the caller recorded under an older count no longer describes the device.
 * @return 1 when the caller may skip a write that matches what it recorded, else 0.
 */
int rtl_device_capture_settings_generation(const struct rtl_device* dev, uint32_t* out_generation);

/** @brief Capture settings, as rtl_device_capture_retune_resets() names them. */
enum {
    RTL_CAPTURE_SETTING_RATE = 1,
    RTL_CAPTURE_SETTING_BANDWIDTH = 2,
    RTL_CAPTURE_SETTING_GAIN = 4,
};

/**
 * @brief The capture settings a frequency write on @p dev undoes (issue #782 gate r3 J1).
 *
 * A caller that skips a matching write (rtl_device_capture_settings_generation()) writes these again after every
 * frequency write. An FC2580 tuner resets its channel filter on every tune, which only a bandwidth write restores; a
 * tuner this build does not know resets everything. The other RTL-SDR tuners keep all three (the per-tuner audit is
 * at the definition). Only a USB RTL-SDR skips writes, so every other backend, rtl_tcp included, answers 0.
 *
 * @param dev RTL-SDR device handle.
 * @return A mask of RTL_CAPTURE_SETTING_* bits; 0 for a device whose writes are never skipped.
 */
unsigned rtl_device_capture_retune_resets(const struct rtl_device* dev);

/**
 * @brief Set tuner gain mode and value.
 *
 * On USB a gain change is one transaction over the RTL digital AGC, the tuner's gain mode and its gain: a change that
 * fails part way puts back the gain state the device last took, and when that fails too the gain reads as unknown
 * (rtl_device_is_auto_gain() -1, no rtl_device_get_tuner_gain() reading) until a later change takes. Test mode, which
 * shares a register with the digital AGC, stays on through gain changes.
 *
 * On rtl_tcp the same policy goes out as one unit of commands: manual gain is digital AGC off (0x08, skipped while test
 * mode is on), manual mode (0x03) and the gain (0x04); automatic gain is automatic mode and the digital AGC as
 * configured; test mode (0x07) is asserted again after either. A manual gain goes out as the nearest step of the
 * server's tuner, as rtl_device_set_gain_nearest() picks it. The change is recorded only once every command went
 * out on the still-published connection; a failed send loses the connection, and its reconnect restores the gain the
 * server last took (a manual one as the new server's nearest step to the gain asked).
 *
 * @param dev RTL-SDR device handle.
 * @param gain Gain in tenths of dB, or AUTO_GAIN for automatic.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_gain(struct rtl_device* dev, int gain);

/**
 * @brief Set tuner gain to the nearest supported value (manual mode).
 *
 * For USB (librtlsdr) backend, queries the list of supported gains and
 * applies the nearest value to the requested target; a gain table that
 * cannot be read is an error and changes nothing. For rtl_tcp, sends
 * the nearest step of the server's tuner (librtlsdr's table for the tuner its header names; the target itself for a
 * tuner or gain count that table does not know) as a manual gain change (rtl_device_set_gain()'s policy, digital AGC
 * off).
 *
 * @param dev RTL-SDR device handle.
 * @param target_tenth_db Target gain in tenths of dB (e.g., 180 for 18.0 dB).
 * @param out_selected_tenth_db Optional: the gain applied, written on success. It may be negative (an E4K's lowest is
 *        -10, an FC0012's -99), so only the return value says whether the change took.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_gain_nearest(struct rtl_device* dev, int target_tenth_db, int* out_selected_tenth_db);

/**
 * @brief Get current tuner gain in tenths of dB as reported by the driver.
 *
 * Writes the gain to @p out_tenth_db (270 for 27.0 dB; negative gains are real: an E4K's lowest is -10, an FC0012's
 * -99) and returns 0, or returns a negative value on error (DSD_ERR_NOT_SUPPORTED when the device or capture reports
 * none) and leaves @p out_tenth_db alone. When auto-gain is enabled, the gain may be undefined; prefer checking
 * rtl_device_is_auto_gain().
 */
int rtl_device_get_tuner_gain(struct rtl_device* dev, int* out_tenth_db);

/**
 * @brief Return 1 if auto-gain is enabled (requested), 0 if manual, -1 with no device or, on USB, while a failed gain
 * change left the gain unknown.
 */
int rtl_device_is_auto_gain(const struct rtl_device* dev);

/**
 * @brief Set frequency correction (PPM error).
 *
 * @param dev RTL-SDR device handle.
 * @param ppm_error PPM correction value.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_ppm(struct rtl_device* dev, int ppm_error);

/**
 * @brief Report whether the backend can apply a frequency (PPM) correction.
 *
 * RTL USB/TCP always can. SoapySDR devices are asked via `hasFrequencyCorrection`,
 * and IQ replay never can. Callers use this to skip auto-PPM on hardware where the
 * correction would be silently discarded.
 *
 * @param dev RTL-SDR device handle.
 * @return 1 when supported, 0 otherwise.
 */
int rtl_device_supports_ppm(struct rtl_device* dev);

/**
 * @brief Set direct sampling mode.
 *
 * @param dev RTL-SDR device handle.
 * @param on Direct sampling selection: 0=off, 1=I input, 2=Q input.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_direct_sampling(struct rtl_device* dev, int on);

/**
 * @brief Enable/disable offset tuning mode.
 *
 * @param dev RTL-SDR device handle.
 * @param on  1 to enable, 0 to disable.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_offset_tuning_enabled(struct rtl_device* dev, int on);

/**
 * @brief Report whether hardware offset tuning took on the device.
 *
 * @param dev RTL-SDR device handle.
 * @return 1 when it took, 0 when it is off or was refused.
 */
int rtl_device_get_offset_tuning(const struct rtl_device* dev);

/**
 * @brief Report how far librtlsdr displaces the LO while hardware offset tuning is on.
 *
 * @param dev RTL-SDR device handle.
 * @return The offset in Hz, or 0 when offset tuning did not take or the backend does not report it.
 */
uint32_t rtl_device_get_offset_tuning_hz(const struct rtl_device* dev);

/**
 * @brief Set tuner IF bandwidth if supported by the driver.
 * @param dev RTL-SDR device handle.
 * @param bw_hz Target bandwidth in Hz (e.g., 200000).
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_tuner_bandwidth(struct rtl_device* dev, uint32_t bw_hz);

/**
 * @brief The tuner bandwidth to request while hardware offset tuning may be active.
 *
 * @param wanted_hz Bandwidth the configuration asks for (0 = driver automatic).
 * @param offset_active Whether hardware offset tuning is active.
 * @param offs_freq_hz LO offset while it is active (rtl_device_get_offset_tuning_hz()).
 * @return @p wanted_hz, or at least 2 * @p offs_freq_hz while offset tuning is active.
 */
uint32_t rtl_offset_aware_bandwidth_hz(uint32_t wanted_hz, int offset_active, uint32_t offs_freq_hz);

/**
 * @brief Reset device buffer.
 *
 * @param dev RTL-SDR device handle.
 * @return 0 on success, negative on failure.
 */
int rtl_device_reset_buffer(struct rtl_device* dev);

/**
 * @brief Start asynchronous reading from the device.
 *
 * @param dev RTL-SDR device handle.
 * @param buf_len Buffer length for async read.
 * @return 0 on success, -ETIMEDOUT for a receiver that stopped completing USB transfers (#963; nothing starts and an
 * earlier stop's latch stays), other negative values on failure.
 */
int rtl_device_start_async(struct rtl_device* dev, uint32_t buf_len);

/**
 * @brief Wait, on the thread that started the device, until the start's set-up finished (issue #1023).
 *
 * Most backends finish their set-up in rtl_device_start_async() and are ready at once. Two finish it on their reader
 * thread and say once how it went: a SoapySDR reader once its stream is set up and active and its read buffers are
 * allocated, a USB RTL-SDR reader once librtlsdr's transfers run (its first callback: librtlsdr gives no other sign,
 * and a dongle whose transfers run delivers within one transfer). Ready means set up, not that a signal arrived; the
 * set-up of a later reader restart is not waited for. The wait polls until the result is settled or the exit flag is
 * raised. A raised exit flag is a stop whatever the device says: a reader that fails reports the failure and raises
 * the flag before it settles the start, so a failure reads as a stop, its report already published.
 *
 * @param dev Device a start succeeded on.
 * @return 1 when the exit flag is raised; else 0 ready, negative when the start failed or @p dev is NULL.
 */
int rtl_device_wait_started(struct rtl_device* dev);

/**
 * @brief Stop asynchronous reading and join the device thread.
 *
 * On a USB device it first latches the stop (whether or not a reader runs), so a recovery in progress gives up and
 * no reader starts afterwards (rtl_device_usb_resume_reader()); it then waits for that recovery to return.
 *
 * @param dev RTL-SDR device handle.
 * @return 0 on success, negative on failure.
 */
int rtl_device_stop_async(struct rtl_device* dev);

/** A USB setter's result while the dongle is being reset and reopened (rtl_device_usb_recover_handle()): nothing was
 * changed, and the setting is not remembered. */
#define RTL_DEVICE_EBUSY    (-16)

/** An rtl_tcp setter's result while the device has no published connection to its server (it was lost and is being
 * reconnected), or when the connection the command went out on was lost or replaced before it took: nothing was
 * recorded, so a reconnect does not replay it. */
#define RTL_DEVICE_ENOTCONN (-107)

/**
 * @brief Whether a USB device can be reset and reopened when it stops delivering samples.
 *
 * Decided at open: the device's USB port was identified uniquely (no other device carries its manufacturer, product
 * and serial strings, every candidate could be read, the build has libusb) and the opened handle carries them. A
 * device opened from an Android descriptor is identified by that descriptor: its VID:PID and the strings readable on
 * the opened handle (#782). When not, the open logged "RTL-SDR: stall recovery is off for this receiver: <reason>".
 *
 * @return 1 when eligible, 0 otherwise (including every non-USB device).
 */
int rtl_device_usb_recovery_eligible(const struct rtl_device* dev);

/**
 * @brief Reset and reopen a stalled USB dongle in place, and restore its settings.
 *
 * Stops the reader (its return is silent) and joins it, retires and closes the librtlsdr handle, resets the device's
 * USB port, finds it again (exactly one device with its strings, or the recovery fails before any open and recovery
 * stays off), reopens it, checks the reopened handle is the same device and replays the settings the
 * dongle had taken, in order: crystal, direct sampling, frequency, sample rate, offset tuning, tuner bandwidth, PPM,
 * frequency, gain (with test mode and digital AGC), IF gains, bias tee; then resets the FIFO. A control that never
 * took is left at the fresh dongle's default; one that took and cannot be restored fails the recovery. Only then is
 * the new handle published. The reader is not restarted (rtl_device_usb_resume_reader()). While it runs, setters
 * return RTL_DEVICE_EBUSY and change nothing, and getters report no reading once the old handle is retired.
 *
 * A device opened from an Android descriptor (#782) is reset through that descriptor (USBDEVFS_RESET) and reopened
 * from it, the same descriptor being its identity: a refused reset reopens without one, and one that left the
 * descriptor unusable (ENODEV, EBADF) fails the recovery, as the device is then re-enumerating.
 *
 * @param dev RTL-SDR device handle.
 * @param why Receives the reason on failure (may be NULL).
 * @param why_size Capacity of @p why.
 * @return 0 on success; -ECANCELED when a stop came first (silent); -ENOTSUP when the device is not eligible
 *         (nothing touched); another negative code on failure, with the device left without a handle.
 */
int rtl_device_usb_recover_handle(struct rtl_device* dev, char* why, size_t why_size);

/**
 * @brief Restart the USB reader after a successful recovery, unless a stop came first.
 *
 * Records the progress count as the restarted reader's baseline and bumps the progress monitor's rearm sequence
 * before the reader thread starts.
 *
 * @return 0 when the reader started; -ECANCELED when the device was stopped; another negative code on failure.
 */
int rtl_device_usb_resume_reader(struct rtl_device* dev);

/**
 * @brief Asks a stream's controller to recover the device's stalled receiver; called on the progress monitor's thread.
 *
 * It only queues the work: the controller takes the request (rtl_device_usb_recovery_take()), runs the stream boundary
 * and reports its result (rtl_device_usb_recovery_finish()).
 */
typedef void (*rtl_device_recovery_cb)(void* ctx);

/**
 * @brief Register (or, with NULL, clear) the stream's recovery callback.
 *
 * The progress monitor of an eligible USB receiver (rtl_device_usb_recovery_eligible()) posts a recovery request
 * through it once the receiver has sent no samples for 5 s, at most once per stall and not within 60 s of the previous
 * request. Without a callback the silence ends the session as before. An rtl_tcp reader posts through it each
 * reconnected connection it hands to the controller (rtl_device_tcp_handoff_take()). Set before the stream starts and
 * clear after it stopped.
 */
void rtl_device_set_recovery_callback(struct rtl_device* dev, rtl_device_recovery_cb cb, void* ctx);

/**
 * @brief Take the recovery request the progress monitor posted, on the controller's thread.
 *
 * Logs that the recovery starts. A request the monitor withdrew (not taken within 2 s; the session then ended) cannot
 * be taken.
 *
 * @return 1 when the caller now owns the recovery and must finish it; 0 when there is nothing to take.
 */
int rtl_device_usb_recovery_take(struct rtl_device* dev);

/**
 * @brief Finish a recovery taken with rtl_device_usb_recovery_take().
 *
 * @p rc 0: the receiver was reset, reopened and its reader restarted; the progress monitor watches it afresh, unless
 * the restarted reader already returned, which ends the session for the receiver as that reader's return would.
 * -ECANCELED (or any result once the device was stopped): silent. Anything else ends the session for the receiver
 * as a device failure, with @p why (the step that failed) in the logged cause.
 *
 * @return 1 when the stream resumed (the caller tells the decoder), else 0.
 */
int rtl_device_usb_recovery_finish(struct rtl_device* dev, int rc, const char* why);

/**
 * @brief Take the reconnected rtl_tcp connection the device's reader handed over, on the controller's thread.
 *
 * While the hand-off waits, the reader keeps draining the new connection into a discard path, so the server's I/Q from
 * before the settings are restored builds no backlog. A hand-off a stop cancelled (or the reader withdrew) cannot be
 * taken.
 *
 * @return 1 when the caller now owns the connection and must publish it (rtl_device_tcp_publish_handoff()); 0 when
 *         there is nothing to take (or @p dev is not an rtl_tcp device).
 */
int rtl_device_tcp_handoff_take(struct rtl_device* dev);

/**
 * @brief Restore the settings the server had taken onto the connection taken with rtl_device_tcp_handoff_take(), then
 * publish it.
 *
 * Replays the effective settings (every control that took, as last taken) with bounded, cancellable sends, applying
 * the gain policy (digital AGC, test mode) as the setters do; only when every command went out is the connection
 * published, so setters reach it and rtl_device_has_stream() reports a stream again. The reader keeps discarding until
 * rtl_device_resume_stream() releases it. On failure the connection is closed and the reader reconnects again.
 *
 * @param dev rtl_tcp device.
 * @param why Receives the reason on failure (may be NULL).
 * @param why_size Capacity of @p why.
 * @return 0 when published; -ECANCELED when a stop came first; another negative code when the replay failed.
 */
int rtl_device_tcp_publish_handoff(struct rtl_device* dev, char* why, size_t why_size);

/**
 * @brief Let the device's producer deliver again after a stream boundary (USB: restart the reader,
 * rtl_device_usb_resume_reader(); rtl_tcp: release the reader from its discard path once the reconnected connection
 * was published, and wait until it acknowledged: it dropped an odd byte left by the discard, so ingestion resumes on
 * an I sample, and cleared its carry).
 *
 * @return 0 when it delivers again (or has nothing to resume); -ECANCELED when the device was stopped; another
 *         negative code on failure.
 */
int rtl_device_resume_stream(struct rtl_device* dev);

/**
 * @brief Whether the device has a stream at all (issue #518 D4), as against one that is only delayed.
 *
 * A USB receiver has none from the moment its progress monitor asks for a stall recovery until that recovery finished
 * (rtl_device_usb_recovery_take(), rtl_device_usb_recovery_finish()). rtl_tcp has none from the loss of its connection
 * until a reconnected one is published (rtl_device_tcp_publish_handoff()). Every other backend reports one.
 * Safe from any thread.
 *
 * @return 1 when the device has a stream, 0 when it has none or @p dev is NULL.
 */
int rtl_device_has_stream(const struct rtl_device* dev);

/**
 * @brief Why the device cannot take a control right now, when it has no stream (rtl_device_has_stream()).
 *
 * @return RTL_DEVICE_EBUSY for a USB receiver being reset and reopened, RTL_DEVICE_ENOTCONN for rtl_tcp without a
 *         connection to its server, 0 when the device has a stream or @p dev is NULL.
 */
int rtl_device_control_unavailable(const struct rtl_device* dev);

/**
 * @brief Mute the incoming raw USB/TCP byte stream for a short duration.
 *
 * Note: The argument is in raw input BYTES (u8 I/Q interleaved), not int16
 * samples. The requested mute span is rounded up to whole I/Q pairs, but the
 * internal remaining byte count may still go odd between rtl_tcp callbacks
 * because TCP read boundaries are arbitrary. If a prior chunk ended on an odd
 * byte boundary, the implementation may discard one additional future byte
 * internally so unmuted processing resumes on an I/Q boundary.
 *
 * @param dev RTL-SDR device handle.
 * @param bytes Number of input bytes to discard while muted. Odd values are
 *              rounded up so the muted span always covers whole I/Q pairs.
 */
void rtl_device_mute(struct rtl_device* dev, int bytes);

/**
 * @brief Samples a device's driver can still hand over from before a retune, at most: a SoapySDR driver whose receive
 * queue the device bounds (dsdneo::soapy_driver_stream_queue()) holds that queue and its transfers in flight. 0 when the
 * bound is not known (every other device); the retune mute then follows its time window alone.
 */
uint64_t rtl_device_retune_backlog_samples(const struct rtl_device* dev);

/**
 * @brief Enable or disable the RTL-SDR bias tee.
 *
 * USB (librtlsdr) backend uses `rtlsdr_set_bias_tee` when available at
 * build time. The rtl_tcp backend forwards the request to the server via
 * protocol command 0x0E.
 *
 * @param dev RTL-SDR device handle.
 * @param on  Non-zero to enable, zero to disable.
 * @return 0 on success, negative on failure.
 */
int rtl_device_set_bias_tee(struct rtl_device* dev, int on);

/**
 * @brief Print tuner type and whether this librtlsdr build is expected to support
 * hardware offset tuning for the detected tuner. For rtl_tcp backend, prints that
 * the capability is determined by the server.
 *
 * This is a non-invasive probe based on tuner type heuristics (e.g., upstream
 * librtlsdr disables offset tuning for R820T/R828D). Actual enablement is still
 * attempted later in the normal initialization sequence.
 *
 * @param dev RTL-SDR device handle.
 */
void rtl_device_print_offset_capability(struct rtl_device* dev);

/**
 * @brief Enable or disable rtl_tcp adaptive buffering at runtime.
 *
 * No-op for the USB backend. Updates are applied immediately for rtl_tcp.
 *
 * @param dev RTL-SDR device handle.
 * @param onoff Non-zero to enable autotune; zero to disable.
 * @return 0 on success; negative on error.
 */
int rtl_device_set_tcp_autotune(struct rtl_device* dev, int onoff);
/**
 * @brief Attach or detach an optional IQ capture writer.
 *
 * The stream/orchestrator owns the writer lifetime. The device stores only a
 * borrowed pointer used by ingestion callbacks.
 *
 * @param dev RTL-SDR device handle.
 * @param writer Borrowed writer pointer, or NULL to detach.
 */
void rtl_device_set_iq_capture_writer(struct rtl_device* dev, struct dsd_iq_capture_writer* writer);

/**
 * @brief Hold IQ capture submission while a live reconfigure timeline is being stamped.
 *
 * Samples received during the hold are omitted from capture data and recorded as mute spans.
 *
 * @param dev RTL-SDR device handle.
 */
void rtl_device_begin_capture_reconfigure(struct rtl_device* dev);

/**
 * @brief Release a capture reconfigure hold after reset/post-reset events are armed.
 *
 * @param dev RTL-SDR device handle.
 */
void rtl_device_end_capture_reconfigure(struct rtl_device* dev);

/**
 * @brief Increment capture retune diagnostics when a capture writer is attached.
 *
 * @param dev RTL-SDR device handle.
 */
void rtl_device_note_capture_retune(struct rtl_device* dev);
/**
 * @brief Record a RETUNE (rtl_device_record_capture_retune()) or RESET (rtl_device_record_capture_reset()) event in
 * the attached capture.
 *
 * @return The writer's result (dsd_iq_capture_record_event()), DSD_IQ_OK with no writer attached. DSD_IQ_ERR_RATE_CHAIN
 *         means this event's sample rate sealed the capture (issue #806 X9): the device froze the input-ring drops and
 *         retune count its sidecar reports, and counts no retune after it; DSD_IQ_ERR_SEALED, that it was sealed
 *         before.
 */
int rtl_device_record_capture_retune(struct rtl_device* dev, uint64_t center_frequency_hz,
                                     uint64_t capture_center_frequency_hz, uint32_t sample_rate_hz, const char* reason);
int rtl_device_record_capture_reset(struct rtl_device* dev, uint64_t center_frequency_hz,
                                    uint64_t capture_center_frequency_hz, uint32_t sample_rate_hz, const char* reason);

/** The reason of the capture MUTE an Airspy's driver overflow records: samples the driver lost, which a replay treats
 *  as a gap in the stream, starting the demodulator's filters over there as the live stream did (issue #806 X12). */
#define RTL_CAPTURE_MUTE_REASON_DRIVER_OVERFLOW "driver_overflow"

/**
 * @brief Snapshot replay/capture retune count accumulated by the device.
 *
 * @param dev RTL-SDR device handle.
 * @return Capture retune count.
 */
uint32_t rtl_device_get_capture_retune_count(struct rtl_device* dev);

/**
 * @brief Return backend-native sample format.
 *
 * Returns @ref dsd_iq_sample_format integral values (e.g., DSD_IQ_FORMAT_CU8).
 * Returns 0 when unknown/not yet selected.
 *
 * @param dev RTL-SDR device handle.
 * @return Sample format code or 0.
 */
int rtl_device_get_native_sample_format(const struct rtl_device* dev);

/**
 * @brief Set (or clear) RTL and tuner crystal reference frequencies.
 *
 * Pass 0 to leave either value unchanged at the driver default.
 * Applies to USB via librtlsdr and to rtl_tcp via protocol commands 0x0B/0x0C.
 *
 * @param dev RTL-SDR device handle.
 * @param rtl_xtal_hz RTL crystal frequency in Hz (0 to leave unchanged).
 * @param tuner_xtal_hz Tuner crystal frequency in Hz (0 to leave unchanged).
 * @return 0 on success; negative on failure.
 */
int rtl_device_set_xtal_freq(struct rtl_device* dev, uint32_t rtl_xtal_hz, uint32_t tuner_xtal_hz);

/**
 * @brief Enable or disable librtlsdr test mode (ramp signal instead of I/Q samples).
 *
 * Applies to USB (rtlsdr_set_testmode) and rtl_tcp (protocol cmd 0x07). Test mode and the RTL digital AGC share demod
 * register 0x19: test mode wins while on, and turning it off puts the digital AGC back as the gain mode wants it (on
 * rtl_tcp with command 0x08 after 0x07).
 *
 * @param dev RTL-SDR device handle.
 * @param on Non-zero to enable test mode; zero to disable.
 * @return 0 on success; negative on failure.
 */
int rtl_device_set_testmode(struct rtl_device* dev, int on);

/**
 * @brief Set intermediate frequency (IF) gain for a specific stage.
 *
 * Stage index and gain units follow librtlsdr: gain in tenths of a dB.
 * Applies to USB (rtlsdr_set_tuner_if_gain) and rtl_tcp (protocol cmd 0x06).
 *
 * @param dev RTL-SDR device handle.
 * @param stage IF stage index (0-based).
 * @param gain_tenth_db Gain in tenths of a dB.
 * @return 0 on success; negative on failure.
 */
int rtl_device_set_if_gain(struct rtl_device* dev, int stage, int gain_tenth_db);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_IO_RTL_DEVICE_H_ */
