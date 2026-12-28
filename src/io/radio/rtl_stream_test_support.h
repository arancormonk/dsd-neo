// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DSD_NEO_SRC_IO_RADIO_RTL_STREAM_TEST_SUPPORT_H_
#define DSD_NEO_SRC_IO_RADIO_RTL_STREAM_TEST_SUPPORT_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/platform/threading.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct demod_state;
struct rtl_device;

/* Install only while the stream is stopped. NULL restores platform creation. */
void rtl_stream_test_set_thread_create(int (*create)(dsd_thread_t*, dsd_thread_fn, void*));
int rtl_stream_test_has_resources(void);

int dsd_rtl_stream_test_request_retune(long int frequency, int timeout_ms);
/* Republish the cross-thread demod profile/TED mirrors after a test mutates
 * demod fields directly; public getters read the mirrors, not the fields. */
void rtl_stream_test_publish_demod_snapshot(void);
/* The front-end settings (rtl_stream_toggle_iq_balance(), rtl_stream_set_iq_dc(), rtl_stream_set_ted_gain()) as a stream
 * open seeds them from the demod state, as the demod thread takes every pending request before a block
 * (demod_consume_pending_requests()), and whether one still waits. */
void rtl_stream_test_seed_front_end(void);
void rtl_stream_test_take_front_end(void);
int rtl_stream_test_front_end_waiting(void);
/* The auto-PPM step a live read runs first (auto_ppm_maybe_adjust()). */
void rtl_stream_test_auto_ppm_read(dsd_opts* opts);
/* Seed the profile mirrors as dsd_rtl_stream_open() does once the demod state is configured, before any thread
 * starts. */
void rtl_stream_test_seed_open_profile(void);
/* The signal search's block drop (demod_drop_signal_search_block()) on a demod whose TETRA uplink look-ahead is live,
   with the search's bypass set to @p bypass for the call: whether the block was dropped, and whether the look-ahead
   is still live after it and a DC blocker just switched on still waits for its first filtered block. */
void rtl_stream_test_signal_search_drop(int bypass, int* out_dropped, int* out_lookahead_live, int* out_iq_dc_start);
/* Whether a stream open forgets the gain the tuner autogain supervisor walked an earlier stream to. */
int rtl_stream_test_open_forgets_autogain_target(int target_tenth_db);

/* One stage's gain text from DSD_NEO_RTL_IF_GAINS, as the stream's open reads it: 0 with its tenths of a dB in
   @p out_tenth_db, or -1 when the text is not a gain (the open skips that stage). */
int rtl_stream_test_parse_if_gain_tenth_db(const char* gain_text, int* out_tenth_db);
/* DSD_NEO_RTL_IF_GAINS's "stage:gain[,stage:gain]..." applied to @p dev, as the stream's open applies it. */
void rtl_stream_test_apply_if_gains(struct rtl_device* dev, const char* gains);
/* The tenths of a dB the stream's open asks the tuner for at a manual gain of @p gain_db (above 0) whole dB. */
int rtl_stream_test_gain_tenth_db_from_db(int gain_db);

/* The auto-PPM settings the controller gets on its next update (auto_ppm_make_config()): its minimum SNR and power,
   from the published runtime config alone (issue #1037 D4). */
void rtl_stream_test_auto_ppm_config(double* out_min_snr_db, double* out_min_power_db);

/* Device backends, as rtl_device.cpp numbers them. */
enum {
    RTL_DEVICE_TEST_BACKEND_USB = 0,
    RTL_DEVICE_TEST_BACKEND_TCP = 1,
    RTL_DEVICE_TEST_BACKEND_SOAPY = 2,
    RTL_DEVICE_TEST_BACKEND_IQ_REPLAY = 3,
    RTL_DEVICE_TEST_BACKEND_AIRSPY = 4,
};

/* What decides how a device converts its samples to floats. */
typedef struct {
    int backend;                     /* RTL_DEVICE_TEST_BACKEND_* */
    int live_combine_rotate_enabled; /* a live device: DSD_NEO_COMBINE_ROT */
    int replay_format;               /* a replay: dsd_iq_sample_format */
    int replay_fs4_shift_enabled;
    int replay_historical_cu8_two_pass;
} rtl_device_test_conversion;

/* rtl_device_signal_clip_level() of a device converting as @p conversion says (NULL: no device). */
float rtl_device_test_signal_clip_level(const rtl_device_test_conversion* conversion, int fs4_shift_active);
/* What a device on @p backend (RTL_DEVICE_TEST_BACKEND_*) running @p device_rate_hz answers for @p requested_hz: the
 * rate the stream plans with (rtl_device_nearest_supported_rate()) in @p out_planned_hz and the rate a write programs
 * (rtl_device_rate_written_for()) in @p out_written_hz. Returns 0 when both queries answer. */
int rtl_device_test_rate_queries(int backend, uint32_t device_rate_hz, uint32_t requested_hz, uint32_t* out_planned_hz,
                                 uint32_t* out_written_hz);
/* The monotonic deadline a realtime replay at @p rate_hz waits for, through the reader's real wait (@p enqueue: the
   wait before a chunk is enqueued, else the wait for its timeline position), before it writes past @p complex_written
   samples of a pass started at @p start_ns. The wait records the deadline and returns at once. */
uint64_t rtl_device_test_replay_wait_deadline_ns(int enqueue, uint32_t rate_hz, uint64_t start_ns,
                                                 uint64_t complex_written);
/* rtl_device_signal_geometry() of a device converting as @p conversion says (NULL: no device). */
int rtl_device_test_signal_geometry(const rtl_device_test_conversion* conversion);
/* rtl_device_signal_receiver() of a device on @p backend (RTL_DEVICE_TEST_BACKEND_*) whose SoapySDR device was opened
   by @p factory and reported @p driver_key and @p hardware_key, with @p requested_profile asked for. */
int rtl_device_test_signal_receiver(int backend, const char* factory, const char* driver_key, const char* hardware_key,
                                    const char* requested_profile);
/* The floats that device's cu8 conversion makes of @p len (even, at most 64) bytes, starting at Fs/4 phase 0: 0, or -1
   on bad arguments. */
int rtl_device_test_widen_cu8(const rtl_device_test_conversion* conversion, int fs4_shift_active,
                              const unsigned char* bytes, size_t len, float* out);
/* While @p fail is set, the shared tap has no search or quiet detector and cannot allocate one (its next request of
   either kind fails as an allocation failure); clearing it lets the next request allocate again. */
void rtl_signal_measure_test_fail_allocation(int fail);
/* Set the tap's ticket counter, so the next request (search or quiet), cancel or reset takes the ticket after
   @p ticket (wrapping past the last 30-bit value to 1). */
void rtl_signal_measure_test_set_ticket(uint32_t ticket);
/* The realtime clock the tap's feed reads, in ns, in place of dsd_realtime_mono_ns() (NULL: the real one). */
void rtl_signal_measure_test_set_clock(uint64_t (*now_ns)(void));
/* How many times rtl_signal_quiet_request() was called since the process started, whatever it answered. */
uint32_t rtl_signal_measure_test_quiet_requests(void);
/* The quiet detector's occupancy count against the count over every reference bin: from a call with @p on set, every
   window's two counts are compared. Each call reports the windows checked since the call before, those whose counts
   differed and the bins the full count found over the upper level (any pointer may be NULL), then starts the counts
   again and turns the check on or off. */
void rtl_signal_measure_test_occupancy_audit(int on, uint64_t* out_windows, uint64_t* out_mismatches,
                                             uint64_t* out_above);
int rtl_stream_test_prepare_reconfigure_input(size_t queued_samples, size_t* out_used_after,
                                              uint32_t* out_generation_before, uint32_t* out_generation_after);
int rtl_stream_test_retune_output_pending(size_t queued_samples, int cached_symbols, size_t* out_ring_pending,
                                          int* out_cache_pending, int* out_drained);
int rtl_stream_test_tune_result_output_drain(int tune_result, size_t queued_samples, int cached_symbols,
                                             size_t* out_used_after, int* out_cache_pending_after,
                                             uint32_t* out_generation_before, uint32_t* out_generation_after);
int rtl_stream_test_tune_timeout_read_gate(size_t queued_samples, int* out_read_while_pending,
                                           size_t* out_used_while_pending, int* out_read_after_failed_completion,
                                           int* out_read_after_recovery, uint32_t* out_generation_before,
                                           uint32_t* out_generation_after_gate);
int dsd_rtl_stream_test_tune_completion_result(int wait_result, int completion_result);
int dsd_rtl_stream_test_manual_retune_completion_result(int retune_rc, int reconfigured, int refused,
                                                        uint32_t target_hz, uint32_t applied_freq_hz);
int dsd_rtl_stream_test_tune_failure_reconciles_applied(uint32_t requested_freq_hz, uint32_t applied_freq_hz,
                                                        long int* out_opts_freq, uint32_t* out_capture_freq_hz);
/* The manual-tune stand-in (issue #671): the process controller with no stream and no controller thread. begin
 * initializes it with @p applied_hz as the centre last applied; a tune through it (rtl_stream_tune_tagged()'s path,
 * on @p stream_opts as the stream's own copy) queues its request and times out after the synchronous wait. take
 * removes the queued request as the controller thread does (its tag and target out), queued reads the tag of the
 * request still queued without taking it (1 when one is queued, its tag out; 0 when none), and finish lands it with
 * @p result and @p applied_hz applied, publishing the completion to the registered callback. stop does what a stream
 * stop does to retunes: the session generation moves, and the queued request is failed under its tag (returns 1 when
 * one was). end releases the controller; tune only between begin and end. */
int rtl_stream_test_manual_tune_standin_begin(uint32_t applied_hz);
int rtl_stream_test_manual_tune_standin_tune(dsd_opts* stream_opts, uint32_t frequency, uint64_t token);
int rtl_stream_test_manual_tune_standin_queued(uint64_t* out_token);
int rtl_stream_test_manual_tune_standin_take(uint64_t* out_token, uint32_t* out_freq_hz);
int rtl_stream_test_manual_tune_standin_finish(int result, uint32_t applied_hz);
int rtl_stream_test_manual_tune_standin_stop(void);
void rtl_stream_test_manual_tune_standin_end(void);
int dsd_rtl_stream_test_capture_settings_failure_restore(uint32_t* out_full_freq_hz, uint32_t* out_full_rate_hz,
                                                         int* out_full_rate_out_hz, uint32_t* out_partial_freq_hz,
                                                         uint32_t* out_partial_rate_hz, int* out_partial_rate_out_hz);
int dsd_rtl_stream_test_ppm_store_if_applied(int ppm_rc, int requested_ppm, int* out_ppm_error);
int rtl_stream_test_retune_mute_plan(uint32_t sample_rate_hz, int cfg_mute_ms, int cfg_mute_ms_is_set, int post_retune,
                                     int buffered_backend, uint32_t min_bytes);
/* The retune mute, in bytes, the stream arms on @p dev at @p sample_rate_hz with the configured window (a buffered
 * backend when @p buffered_backend), as controller_arm_retune_mute() sizes it. A running stream's own device
 * (rtl_stream_test_device()) is read in place; any other stands in for the open device during the call, so only while
 * no stream runs. */
int rtl_stream_test_retune_mute_bytes_for_device(struct rtl_device* dev, uint32_t sample_rate_hz, int post_retune,
                                                 int buffered_backend);
/* While @p on, the open's input-ring sizing fails as when its memory is not there. Set while no stream runs. */
void rtl_stream_test_fail_input_ring_sizing(int on);
/* While @p on, the open's input ring fails to initialize, before the stream's internals exist. Set while no stream runs. */
void rtl_stream_test_fail_input_ring_init(int on);
/* A raw I/Q stream's input sizing for @p dsp_in_hz on the stream's default ring, as its open runs it: its result, and
 * the ring's capacity after it in @p out_capacity_floats; the ring is freed afterwards. -1 with a stream open. */
int rtl_stream_test_size_net_input(uint32_t dsp_in_hz, size_t* out_capacity_floats);
int dsd_rtl_stream_test_retune_completion_result_binding(int* out_first_result, int* out_second_result);
int rtl_stream_test_clear_output(size_t queued_samples, int cached_symbols, size_t* out_used_after,
                                 int* out_cache_pending_after, uint32_t* out_generation_before,
                                 uint32_t* out_generation_after);

/* A retune's drain wait on an output ring holding @p queued_samples that no reader takes: how long it waited before it
   cleared them, and what the ring held after. Returns 0 when the wait ran. */
int rtl_stream_test_retune_drain_wait(size_t queued_samples, uint64_t* out_waited_ms, size_t* out_used_after);
int rtl_stream_test_clear_output_fsk_reset(size_t queued_samples, int* out_have_prev_after_clear,
                                           int* out_consumed_reset, int* out_have_prev_after_consume);

typedef struct rtl_stream_test_cqpsk_toggle_result {
    size_t used_after;
    int cache_pending_after;
    uint32_t generation_before;
    uint32_t generation_after;
    int output_kind_after;
    int fsk_reset_pending_after_toggle;
    int reset_consumed;
    int have_prev_after_consume;
    /* The CQPSK differential demodulator's previous phasor after the toggle (the helper seeds 0.25 - 0.25i when the
       demod starts on CQPSK). */
    float cqpsk_prev_r_after;
    float cqpsk_prev_j_after;
} rtl_stream_test_cqpsk_toggle_result;

int rtl_stream_test_cqpsk_toggle_output_clear(int start_cqpsk, int target_cqpsk, int active_rtl_digital,
                                              size_t queued_samples, int cached_symbols,
                                              rtl_stream_test_cqpsk_toggle_result* out_result);

/* An M17 encoder stream (-fZ leaves the default digital frame flags set; issue #625) on its FM/WIDE monitor: what the
 * front end runs after a CQPSK toggle on, one off, and a published digital symbol profile (4800/4, 12K5). */
typedef struct {
    int cqpsk_after_on;
    int output_after_on;
    int profile_after_on;
    int cqpsk_after_off;
    int output_after_off;
    int profile_after_off;
    int output_after_symbol_profile;
    int profile_after_symbol_profile;
    int fm_after;
} rtl_stream_test_encoder_front_end;

int rtl_stream_test_encoder_front_end_holds(rtl_stream_test_encoder_front_end* out);

/* A return to the NFM monitor at 16 kHz, checked at 48 kHz and refused where it landed at 16 kHz (issue #578), by a
 * stream on the analog family: what rtl_stream_receive_request_refusal() says it kept, and what the stream publishes
 * then, which a leave the front end refused at once reads instead: the analog kind and width setting the family runs
 * (rtl_stream_get_analog_setting()) and whether the monitor output runs (rtl_stream_get_analog_profile()). */
typedef struct rtl_stream_test_monitor_return_refusal {
    int kept_analog;
    int kept_monitor;
    int kept_kind;
    int kept_width_hz;
    int published_family;
    int published_kind;
    int published_width_hz;
    int published_monitor;
} rtl_stream_test_monitor_return_refusal;

/* What became of receive requests on a running stream (rtl_stream_receive_request_outcome()), each consumed the way
 * the demod thread consumes them between blocks. */
typedef struct rtl_stream_test_rx_request_result {
    uint32_t first_seq;                /* the number of the CQPSK-on request */
    int queued_outcome;                /* its outcome right after it was queued */
    int outcome_across_generation;     /* after the output generation moved (a retune) with nothing taken */
    int published_cqpsk_while_pending; /* rtl_stream_get_cqpsk_status() while it is pending: the stream before it */
    int outcome_after_consume;         /* once the demod thread took it */
    int published_cqpsk_after_consume; /* rtl_stream_get_cqpsk_status() then */
    int replaced_outcome;              /* a request a later one replaced before a consume, once that one is taken */
    int analog_request_rc;             /* an NFM width the published demod rate filters, queued */
    int analog_outcome;                /* that request, taken at a demod rate that cannot filter it */
    int after_refused_outcome;         /* a request queued after the refused one, once taken */
    int refused_outcome_kept;          /* the refused request's outcome after that later one settled */
    int open_outcome;                  /* a queued request once a stream open drops the queue */
    int no_stream_outcome;             /* a queued request once a request is made with no pipeline running */
    int second_seq_follows;            /* 1 when each queued request took the next number */
    int requested_cqpsk_while_pending; /* rtl_stream_requested_cqpsk() with the CQPSK-on request pending */
    int requested_cqpsk_analog_queued; /* ... with the analog request queued over CQPSK on */
    int requested_cqpsk_after_refusal; /* ... once that request was refused: the CQPSK state the stream kept */
    /* The receive family (dsd_rx_family) the queued requests leave the stream on (issue #583), at the same three
       points: the CQPSK-on request on the digital stream, the analog request over AM, and once it was refused. */
    int requested_family_while_pending;
    int requested_family_analog_queued;
    int requested_family_after_refusal;
    int requested_family_entry_queued; /* a switch onto the monitor queued on the digital stream */
    int requested_family_entry_kept;   /* ... once refused where it landed: the digital family the stream kept */
    int requested_family_digital_held; /* a switch to the digital family the demod thread holds for its profile */
    int refusal_reported;              /* rtl_stream_receive_request_refusal() for the refused request */
    int kept_analog_family;            /* the family it says the stream kept (on the analog family, at 12.5 kHz) */
    int kept_width_hz;                 /* the analog width it says the stream kept */
    int kept_kind;                     /* the analog kind it says the stream kept (AM: the kind it ran when an NFM
                                          request was refused) */
    int kept_monitor;                  /* whether it says the stream kept the monitor output (CQPSK on there: 0) */
    int settled_refusal_reported;      /* rtl_stream_receive_request_refusal() for a settled request */
    int entry_kept_analog_family;      /* the family kept when a switch onto the monitor was refused */
    int entry_kept_monitor;            /* ... and the monitor output it did not keep */
    uint32_t refused_seq;              /* the number of that refused switch */
    int refused_outcome_after_open;    /* its outcome once a stream open has run */
    /* A return to the NFM monitor refused where it landed (rtl_stream_test_monitor_return_refusal), by a stream on the
       NFM monitor at 12.5 kHz, by one on the analog family under a typed digital row's channel profile with a 16 kHz
       NFM setting, and by one running AM at 10 kHz under that profile (a switch to NFM armed under the row). */
    rtl_stream_test_monitor_return_refusal monitor_return;
    rtl_stream_test_monitor_return_refusal typed_row_return;
    rtl_stream_test_monitor_return_refusal am_row_return;
    /* An NFM width replaced in the queue by a switch to the digital family, which the demod thread holds for its symbol
       profile, and that switch replaced in turn by the same width again, which the demod thread takes at a demod rate
       that cannot filter it (issue #578): what each reads. */
    uint32_t analog_replaced_seq;           /* the number of the first width */
    int analog_replaced_pending_outcome;    /* the first width while the switch that replaced it is held */
    int analog_replaced_outcome;            /* the first width once the last one is taken */
    int digital_replaced_outcome;           /* the switch to the digital family then */
    int analog_replacing_outcome;           /* the last width, taken and refused */
    int analog_replaced_outcome_after_open; /* the first width once a stream open has run */
} rtl_stream_test_rx_request_result;

int rtl_stream_test_rx_request_outcomes(rtl_stream_test_rx_request_result* out);
int rtl_stream_test_fsk_cfo_snapshot(double dc_rad_per_sample, int rate_out_hz, double* out_cfo_hz,
                                     int* out_after_generation_bump_available, int* out_after_reset_available);
int rtl_stream_test_fsk_snr_sps(int rate_out_hz, int symbol_rate_hz, int stale_ted_sps);
int rtl_stream_test_snr_publish(double c4fm_snr_db, double qpsk_ratio, int* out_c4fm_published,
                                int* out_qpsk_published);
/* The demod thread's SNR update for one demodulated block, the estimators started over first when @p reset is set:
   the CQPSK meter's reading (rtl_stream_get_snr_cqpsk()) after it. */
int rtl_stream_test_snr_update_block(const struct demod_state* d, int reset, double* out_cqpsk_db);
int rtl_stream_test_direct_output_rate_after_open_update(int output_kind, int rate_out_hz, int resamp_target_hz,
                                                         unsigned int* out_rate_hz, int* out_resamp_enabled);

typedef struct {
    const float* samples;
    size_t pairs;
    size_t capacity;
    size_t start;
    int mute;
    int hold;
    uint64_t hardware_drops;
    /* Optional (NULL: not reported): the input ring's gap marks after the delivery, as stream positions in floats from
       the ring's first sample (issue #806 X12), up to gap_capacity of them, and how many. */
    uint64_t* gap_at;
    size_t gap_capacity;
    size_t* gap_count;
} rtl_device_test_airspy_request;

int rtl_device_test_airspy_ingest(const rtl_device_test_airspy_request* request, float* output, size_t* output_count,
                                  uint64_t* dropped);
/* Called first thing in the Airspy callback's own work (inside its floating-point mode scope); NULL clears it. */
void rtl_device_test_set_airspy_work_probe(void (*probe)(void));

typedef struct {
    const float* samples; /* the driver's CF32 buffer: pairs complex samples, I then Q */
    size_t pairs;
    size_t capacity;
    size_t start;
    int fs4_shift;
    int start_phase;
    /* A retune's input purge after the reader judged the read against the mute and before it wrote the read. */
    int purge_before_write;
    /* Optional: the I/Q capture the read is recorded in (left open; the caller closes it). */
    struct dsd_iq_capture_writer* capture_writer;
    /* Optional outputs: the ring's producer drops and its pending gap marks after the read. */
    uint64_t* out_drops;
    size_t* out_gap_marks;
    /* Nonzero: a retune's RESET at this capture rate, recorded after the purge and before the reader wrote the read. */
    uint32_t reset_rate_hz;
} rtl_device_test_soapy_cf32_request;

/* Returns 1, and leaves the outputs alone, when the build has no SoapySDR. */
int rtl_device_test_soapy_cf32_ingest(const rtl_device_test_soapy_cf32_request* request, float* output,
                                      size_t* output_count, int* out_phase);

typedef struct {
    const int16_t* samples; /* the driver's CS16 buffer: pairs complex samples, I then Q */
    size_t pairs;
    size_t capacity;
    size_t start;
    int fs4_shift;
    int start_phase;
    const char* native_format; /* what getNativeStreamFormat() reported ("CS16", "CS8", ...) */
    double native_full_scale;  /* and its full scale */
} rtl_device_test_soapy_cs16_request;

/* One CS16 read of a driver whose native format and full scale are the request's, through the reader's submit path:
 * the input-level meter, then the ring (@p output takes up to *@p output_count floats from it). Returns 1, and leaves
 * the outputs alone, when the build has no SoapySDR. */
int rtl_device_test_soapy_cs16_ingest(const rtl_device_test_soapy_cs16_request* request, float* output,
                                      size_t* output_count, int* out_phase);
/* The input level the ingest path published last (rtl_stream_input_level_publish()), whether or not a stream runs: 1
 * with it in @p out, 0 when there is none. */
struct dsd_input_level_snapshot;
int rtl_stream_test_input_level_read(struct dsd_input_level_snapshot* out);
/* The SoapySDR reader's CS16 conversion (soapy_copy_cs16_samples(), scale 1/32768): @p elem_count pairs into @p dst,
 * each rotated at fs/4 phase *phase + i when @p apply_rot is set, *phase then moved on. Returns 1, and touches nothing,
 * when the build has no SoapySDR. */
int rtl_device_test_soapy_cs16_copy(float* dst, const int16_t* src_iq, size_t elem_count, int apply_rot, int* phase);

/* The narrow spectrum's frame buffers (rtl_metrics.cpp): forget every frame, so the next one seeds the average; and,
 * as readers do, hold (@p hold set) or let go of every buffer but the current one. Returns the buffers changed. Call
 * with no other spectrum reader or writer running. */
void rtl_metrics_test_spectrum_reset(void);
/* Publish a competing frame after the getter pins its candidate, before it validates publication. */
void rtl_metrics_test_spectrum_set_pin_hook(void (*hook)(void*), void* ctx);
int rtl_metrics_test_spectrum_hold_count(void);
int rtl_metrics_test_spectrum_hold_spares(int hold);

struct input_ring_state;

typedef struct {
    struct input_ring_state* ring; /* the ring the demod reads; its waiters see the reader's exit */
    int reader_rc;                 /* what the reader returns, in place of rtlsdr_read_async()'s result */
    int stop_while_reading;        /* the reader returns only after rtl_device_stop_async() asked it to end */
    int stop_after_ms;             /* > 0: the reader returns at once; rtl_device_stop_async() follows this long after
                                      the start (a stop that lands inside the unplug-owner grace) */
    /* A stop that lands while the reader thread is starting: the reader is held, before it publishes that it entered
     * (stop_before_reader_entry) or after its run check just before rtlsdr_read_async() (stop_before_read_async),
     * until the stop's first rtlsdr_cancel_async(), which finds nothing streaming yet. Released, it streams as
     * librtlsdr does, until a cancel reaches it (at most 5 s, so a lost stop fails the test rather than hanging it). */
    int stop_before_reader_entry;
    int stop_before_read_async;
    int destroy_instead_of_stop; /* end the device with rtl_device_destroy() in place of rtl_device_stop_async() */
    int reader_streamed;         /* out: a held reader went on to stream, however briefly */
} rtl_device_test_usb_reader_request;

/* Start a USB device's reader (rtl_device_start_async()) whose rtlsdr_read_async() returns @p request->reader_rc, and
 * end it: through rtl_device_stop_async() (or rtl_device_destroy()) when the request asks for a stop, else by joining
 * it once it returned by itself. 0 on success, -1 when the reader could not start. */
int rtl_device_test_usb_reader_exit(rtl_device_test_usb_reader_request* request);

/* The USB sample-progress monitor's silence limit and sample period (5000 ms and 100 ms in production); 0 restores
 * the production value. Set while no USB device streams. */
void rtl_device_test_set_progress_limit_ms(uint32_t limit_ms);
void rtl_device_test_set_progress_period_ms(uint32_t period_ms);
/* The next receiver verdict that passed its checks waits @p ms before it claims the report, so that a racing verdict
 * passes its own checks meanwhile. One-shot. */
void rtl_device_test_pause_next_verdict_ms(uint32_t ms);
/* Whether rtl_tcp adaptive buffering runs on @p dev. */
int rtl_device_test_tcp_autotune(const struct rtl_device* dev);
/* How many receiver verdicts began that pause, ever: a test polls it to know which verdict took it. */
unsigned int rtl_device_test_verdicts_paused(void);
/* While set, the RTL-SDR's or SoapySDR device's progress monitor thread fails to start, as a refused thread creation
 * does. */
void rtl_device_test_refuse_progress_monitor(int refuse);
/* How many receiver verdicts began waiting out the unplug-owner grace, ever: a test polls it to know a verdict is
 * pending. */
unsigned int rtl_device_test_verdicts_in_grace(void);
/* How many stall recoveries of a receiver opened from an Android descriptor began waiting out the pre-recovery grace,
 * ever (#782): a test polls it to know the verdict was reached and the recovery waits. */
unsigned int rtl_device_test_recoveries_in_grace(void);
/* While @p hold is set, a pre-recovery grace does not pass at its deadline (samples, a stop or a released connection
 * still end it), so a test acts inside it however late its thread runs; clearing it lets the grace pass once its
 * deadline has. */
void rtl_device_test_hold_recovery_grace(int hold);
/* The monitor's clock reading (dsd_realtime_mono_ms()) the latest pre-recovery grace's deadline counts from, stored
 * before rtl_device_test_recoveries_in_grace() counts it. */
uint64_t rtl_device_test_recovery_grace_started_ms(void);
/* How many pre-recovery graces ended, ever, and how the latest ended: 0 passed, 1 samples resumed, 2 a stop, exit
 * request or detach, 3 the connection was released or replaced; -1 before any. */
unsigned int rtl_device_test_recovery_graces_ended(void);
int rtl_device_test_recovery_grace_result(void);
/* The Android descriptor's seams (#782), in the pattern of the open-fd failure hook: @p hook stands in for
 * USBDEVFS_RESET on the descriptor, and for reading the descriptor's VID:PID and the opened handle's USB strings; each
 * answers 0 or a negative errno. NULL restores the platform's, which a host build has none of: it never touches a
 * descriptor, and answers -ENOTSUP. */
void rtl_device_test_set_fd_reset_hook(int (*hook)(int fd));
struct rtl_usb_identity;
void rtl_device_test_set_fd_identity_hook(int (*hook)(int fd, struct rtl_usb_identity* out));

/* A USB device started into @p ring by rtl_device_start_async(), its reader standing in for rtlsdr_read_async(): it
 * streams, delivering nothing by itself, until a cancel reaches it, as librtlsdr's does. The receiver's callbacks come
 * from rtl_device_test_usb_stream_deliver(); rtl_device_test_usb_stream_stop() ends it. One at a time; NULL when it
 * could not start. */
struct rtl_device* rtl_device_test_usb_stream_start(struct input_ring_state* ring);
/* One librtlsdr callback of @p len bytes of cu8 I/Q into the production callback, as the reader would deliver it. */
void rtl_device_test_usb_stream_deliver(struct rtl_device* dev, unsigned char* buf, uint32_t len);
/* Make the streaming reader return @p rc by itself, as rtlsdr_read_async() does for a lost device (-1). */
void rtl_device_test_usb_stream_return(int rc);
/* While @p hold is set, the streaming reader a cancel reached waits (5 s at most) before it returns, so a test sees a
 * stop between its cancel and the reader's exit; 0 lets it return. */
void rtl_device_test_usb_stream_hold_exit(int hold);
/* Whether the reader is inside its stand-in for rtlsdr_read_async(), streaming (a cancel then reaches it). */
int rtl_device_test_usb_stream_streaming(void);
/* Whether a cancel has reached the streaming reader since it last started streaming. */
int rtl_device_test_usb_stream_cancelled(void);
/* Whether the device's reader has returned: a cancel reached it, or it returned by itself. */
int rtl_device_test_usb_stream_reader_exited(struct rtl_device* dev);
/* When librtlsdr first accepted a cancel of the device's current USB reader (dsd_realtime_mono_ms()), 0 while none. */
uint64_t rtl_device_test_usb_reader_cancel_ms(struct rtl_device* dev);
/* How many USB reader returns the device has handled (reported, handed to a recovery or left alone), all devices. */
unsigned int rtl_device_test_usb_reader_returns(void);
/* Stop the device (rtl_device_stop_async()) and destroy it. */
void rtl_device_test_usb_stream_stop(struct rtl_device* dev);
/* Call @p hook(role, @p ctx) on the USB reader thread after it applied each scheduling role: "DONGLE" as it starts,
 * then "USB" (only what the environment configures for it) just before it reads. NULL removes it. */
void rtl_device_test_set_reader_role_hook(void (*hook)(const char* role, void* ctx), void* ctx);

/* SoapySDR's readStream() results the seam below returns, as SoapySDR/Errors.h numbers them. */
enum {
    RTL_DEVICE_TEST_SOAPY_TIMEOUT = -1,
    RTL_DEVICE_TEST_SOAPY_STREAM_ERROR = -2,
    RTL_DEVICE_TEST_SOAPY_OVERFLOW = -4,
    /* Not SoapySDR's: the seam throws a std::runtime_error, as a driver's call can. */
    RTL_DEVICE_TEST_SOAPY_THROW = -1000,
};

/* A SoapySDR driver's stream calls, in place of the device's (SoapySDR::Device). The device's own reader runs against
 * them: its setup, its locked read loop and its read-result handling. Both are called under the device's soapy_lock. */
typedef struct {
    /* In place of setupStream(), getStreamMTU() and activateStream(): 0 when the stream runs (@p mtu_elems, preset to
     * the reader's default, may be changed), a negative SoapySDR error code when activation failed, or
     * RTL_DEVICE_TEST_SOAPY_THROW. */
    int (*setup)(void* ctx, size_t* mtu_elems);
    /* In place of readStream() into @p buff (@p elems complex samples of the stream's format): the elements read, a
     * SoapySDR error code, or RTL_DEVICE_TEST_SOAPY_THROW. @p timeout_us is the reader's. */
    int (*read)(void* ctx, void* buff, size_t elems, long timeout_us);
    void* ctx;
    int cs16; /* the stream's format: CS16 when set, else CF32 */
    /* CS16: the full scale the driver reports for its native CS16 (getNativeStreamFormat()); 0: CS16 is not its
     * native format, so it is read at 32768. */
    double full_scale;
} rtl_device_test_soapy_driver;

/* A SoapySDR device into @p ring whose stream calls reach @p driver (kept by the caller until the device is freed), not
 * started: rtl_device_start_async() starts it and rtl_device_stop_async() stops it as any SoapySDR device.
 * rtl_device_test_soapy_device_free() ends it. One at a time; NULL when the build has no SoapySDR. */
struct rtl_device* rtl_device_test_soapy_device(struct input_ring_state* ring,
                                                const rtl_device_test_soapy_driver* driver);
/* rtl_device_destroy() it, and detach the driver. */
void rtl_device_test_soapy_device_free(struct rtl_device* dev);
/* Key @p dev (an rtl_device_test_soapy_device()) as the driver named @p driver_key, as the real device's
 * getDriverKey() does; set before the device starts. */
void rtl_device_test_soapy_device_set_driver_key(struct rtl_device* dev, const char* driver_key);
/* The stream arguments @p dev passes to setupStream() for its driver, as "key=value[,key=value...]" in @p out ("" for
 * none). Returns 0, or -1 without SoapySDR or for bad arguments. */
int rtl_device_test_soapy_stream_args(const struct rtl_device* dev, char* out, size_t out_size);
/* Run one control transaction on @p dev that holds its soapy_lock for @p ms, as a slow driver call does. 0 on
 * success. */
int rtl_device_test_soapy_control_hold(struct rtl_device* dev, unsigned int ms);
/* Control transactions on @p dev waiting to take its soapy_lock; a driver call reads it to see whether the reader
 * read ahead of one. */
int rtl_device_test_soapy_controls_waiting(const struct rtl_device* dev);

/* A SoapySDR device's reader and monitor, and its stream. */
typedef struct {
    int reader_entered;         /* the reader's stream was activated */
    int reader_exited;          /* the reader thread is done */
    int monitor_started;        /* its progress monitor thread runs (or is not joined yet) */
    int stream_open;            /* the stream is set up and not closed */
    unsigned int stream_closes; /* streams the seam closed since the device was made */
    uint64_t timeouts;
    uint64_t overflows;
} rtl_device_test_soapy_state;

/* Faults in the host reader, separate from a driver failure. Restore after the device stops. */
void rtl_device_test_soapy_internal_read_failure(int on);
void rtl_device_test_soapy_refuse_reader(int on);

/* The state of @p dev; read by the thread that starts and stops it. */
void rtl_device_test_soapy_state_get(struct rtl_device* dev, rtl_device_test_soapy_state* out);

/* A control of the fake dongle below that fails: every call from the fail_from_call-th on (0: never), and every write
 * of fail_value while fail_value_set. */
typedef struct {
    int fail_from_call;
    int fail_value_set;
    int fail_value;
} rtl_device_test_usb_gain_fault;

/* An RTL-SDR's gain controls as the dongle holds them, in place of librtlsdr's. */
typedef struct {
    /* Demod register 0x19, which librtlsdr's test-mode and digital-AGC setters each write whole: 0x03 test mode, 0x25
     * digital AGC, 0x05 neither. */
    int reg19;
    int manual;     /* tuner gain mode: 1 manual, 0 automatic */
    int gain;       /* tuner gain in tenths of a dB as librtlsdr keeps it (0 after a refused write) */
    int gains[32];  /* the tuner's gain table */
    int gain_count; /* entries in gains; negative: the table lookup fails with this result */
    rtl_device_test_usb_gain_fault reg19_fault;
    rtl_device_test_usb_gain_fault mode_fault;
    rtl_device_test_usb_gain_fault gain_fault;
    int reg19_calls;
    int mode_calls;
    int gain_calls;
} rtl_device_test_usb_gain_fake;

/* A USB device, never opened, whose gain controls reach @p fake in place of librtlsdr until
 * rtl_device_test_usb_gain_device_free(). The public gain, nearest-gain and test-mode setters and the gain getters
 * work on it. One at a time; NULL on allocation failure. */
struct rtl_device* rtl_device_test_usb_gain_device(rtl_device_test_usb_gain_fake* fake);
void rtl_device_test_usb_gain_device_free(struct rtl_device* dev);
/* Whether a gain change on @p dev failed and could not be rolled back, so the dongle holds neither gain state. */
int rtl_device_test_usb_gain_unknown(const struct rtl_device* dev);
/* The digital AGC flag (dsd_input_level_snapshot::digital_agc) @p dev stamps on the level of the blocks it measures
 * (issue #963); -1 for no device. */
int rtl_device_test_level_digital_agc(const struct rtl_device* dev);

/* An RTL-SDR's tuning controls as librtlsdr keeps them, in place of librtlsdr's. */
typedef struct {
    int tuner_type; /* an RTLSDR_TUNER_* value: R820T (5) and R828D (6) refuse offset tuning with -2, and an FC2580
                       (4) sets filter_bw for the band on every tune, as fc2580_set_freq() does */
    uint32_t rate;  /* sample rate, 0 on a fresh handle */
    uint32_t freq;  /* centre frequency the samples are delivered around, 0 until set */
    uint32_t
        offs_freq; /* LO displacement while offset tuning is on: (rate / 2) * 170 / 100 at the time it is computed */
    uint32_t bw;   /* bandwidth last set through rtlsdr_set_tuner_bandwidth() (0: automatic) */
    uint32_t filter_bw;    /* bandwidth the tuner's filter was last set to */
    int direct_sampling;   /* direct sampling mode: offset tuning is refused with -3 while it is on */
    int rate_without_freq; /* a rate was set while no frequency was (an R82xx tuner then retunes to 0 Hz) */
    int offset_result;     /* failure after librtlsdr changed its LO offset */
    uint32_t actual_rate;  /* a nonzero sample-rate readback different from the requested rate */
    int frequency_calls;
    int fail_frequency_from_call;
    uint32_t freq_log[16]; /* the centre frequencies the tuner took, in order (the first 16) */
    int freq_log_count;    /* centre frequencies the tuner took, those past the log included */
} rtl_device_test_usb_tuner_fake;

/* A USB device, never opened, whose tuning controls (centre frequency, sample rate, direct sampling, offset tuning,
 * tuner bandwidth) reach @p fake in place of librtlsdr until rtl_device_test_usb_tuner_device_free(). One at a time;
 * NULL on allocation failure. */
struct rtl_device* rtl_device_test_usb_tuner_device(rtl_device_test_usb_tuner_fake* fake);
void rtl_device_test_usb_tuner_device_free(struct rtl_device* dev);

/* What reaches a fake dongle (rtl_device_test_usb_dongle), in the order a USB recovery replays the controls. */
enum {
    RTL_TEST_DONGLE_OPEN,
    RTL_TEST_DONGLE_CLOSE,
    RTL_TEST_DONGLE_XTAL,
    RTL_TEST_DONGLE_DIRECT_SAMPLING,
    RTL_TEST_DONGLE_FREQ,
    RTL_TEST_DONGLE_RATE,
    RTL_TEST_DONGLE_OFFSET,
    RTL_TEST_DONGLE_BANDWIDTH,
    RTL_TEST_DONGLE_PPM,
    RTL_TEST_DONGLE_REG19,
    RTL_TEST_DONGLE_GAIN_MODE,
    RTL_TEST_DONGLE_GAIN,
    RTL_TEST_DONGLE_IF_GAIN,
    RTL_TEST_DONGLE_BIAS_TEE,
    RTL_TEST_DONGLE_RESET_BUFFER,
    RTL_TEST_DONGLE_OP_COUNT
};

/* A whole RTL-SDR in place of librtlsdr: opened by rtlsdr_open() (one handle at a time), every control, the FIFO
 * reset and the close. Opening it gives the power-on state (nothing tuned, register 0x19 0x05, automatic gain mode,
 * no correction, bias tee off); the tuner type, gain table and faults stay. */
typedef struct rtl_device_test_usb_dongle {
    rtl_device_test_usb_gain_fake gain;   /* register 0x19 and the tuner gain; its own faults refuse those writes */
    rtl_device_test_usb_tuner_fake tuner; /* frequency, rate, direct sampling, offset tuning, tuner bandwidth */
    int ppm;
    uint32_t rtl_xtal, tuner_xtal;
    int bias_tee;

    struct {
        int stage;
        int gain;
    } if_gains[16];

    int if_gain_count;
    /* By RTL_TEST_DONGLE_*, for every op but the gain fake's three: a fault refuses the op, counted in calls. */
    rtl_device_test_usb_gain_fault faults[RTL_TEST_DONGLE_OP_COUNT];
    int calls[RTL_TEST_DONGLE_OP_COUNT];
    int ops[128]; /* the ops since the last open, in order (the open first) */
    int op_count;
    int open_handles;        /* opened and not closed */
    int stale_handle_calls;  /* ops that reached a handle already closed */
    int calls_while_reading; /* ops that reached the dongle while its reader streamed */
    /* Called first by every op, from the thread making it, before its fault is checked. */
    void (*on_op)(void* ctx, int op);
    void* on_op_ctx;
    /* RTL_TEST_DONGLE_* + 1 (0: never): the dongle stops completing USB transfers at that op, once it was made
     * wedge_after_calls times before, as librtlsdr retires a device whose transfer missed its deadline: that op and
     * every one after it but the close is refused, and counted in calls_while_wedged
     * (rtl_device_test_usb_dongle_wedge()). */
    int wedge_on_op;
    int wedge_after_calls;
    int calls_while_wedged;
} rtl_device_test_usb_dongle;

/* Route rtlsdr_open() and every librtlsdr control to @p fake (NULL restores librtlsdr). Install while no device is
 * open; installing clears the wedge below. */
void rtl_device_test_usb_dongle_install(rtl_device_test_usb_dongle* fake);
/* The installed fake dongle stops (@p wedged 1) completing USB transfers, as librtlsdr's wedged device: every op but
 * the close is refused from now on, and rtlsdr_is_wedged() reports it, on every thread; or resumes (0). Whether it is
 * wedged now. */
void rtl_device_test_usb_dongle_wedge(int wedged);
int rtl_device_test_usb_dongle_wedged(void);
/* Arm the USB reader seam for the next rtl_device_start_async(): the reader streams, delivering nothing, until a cancel
 * reaches it, as rtl_device_test_usb_stream_start()'s does, and a reader restarted by a recovery streams again. Detach
 * after the device is destroyed. */
void rtl_device_test_usb_stream_attach(void);
void rtl_device_test_usb_stream_detach(void);

/* A USB device's recovery state. */
typedef struct {
    int has_handle;     /* a librtlsdr handle is published */
    int thread_started; /* a joinable reader thread exists */
    int reader_running; /* the reader entered and has not returned */
    int stop_requested; /* the stop latch */
    int recovering;     /* a swap runs */
    int recovery_on;    /* rtl_device_usb_recovery_eligible() */
    uint64_t progress_baseline;
    uint32_t watch_rearm_seq;
    uint8_t identity_bus;
    uint8_t identity_ports[8];
    int identity_port_depth;
    int running; /* the session runs: a stop clears it before it joins the progress monitor */
} rtl_device_test_usb_swap_state;

void rtl_device_test_usb_swap_state_get(struct rtl_device* dev, rtl_device_test_usb_swap_state* out);

/* The capture an RTL stream left programmed (rtl_stream_test_program_initial_capture() and
 * rtl_stream_test_program_retune_capture()). */
typedef struct {
    int rc;                   /* the programming's result: 0 when the device took it */
    uint32_t capture_freq_hz; /* capture centre the stream asked the device for */
    uint32_t capture_rate_hz; /* capture rate the stream runs at */
    int offset_tuning;        /* whether the stream counts on the dongle's hardware offset tuning */
    int fs4_rotation;         /* whether the stream shifts the capture by Fs/4 and rotates it back in software */
    int rate_out_hz;          /* the demod's output rate for that capture rate */
    int rate_forced;          /* the device runs another rate than the stream's plan (capture_rate_device_forced) */
    int downsample_passes;    /* half-band passes from the capture rate */
    uint32_t applied_hz;      /* centre the controller last finalized on (a session's start counts as finalized) */
    int completion;           /* RTL_STREAM_TEST_CAPTURE_MANUAL_RETUNE: the retune's completion (RTL_STREAM_TUNE_*) */
    /* The live rate chain (issue #806). */
    uint32_t nominal_hz; /* the rate plan's nominal rate (0: no plan) */
    int step_enabled;    /* the I/Q rate step runs */
    int step_l;          /* its L/M, the running design's (0 when no design ran yet) */
    int step_m;
    int step_retained;            /* a transaction still holds the step's earlier design (0 once it ended) */
    int refused_status;           /* the planner's last refusal in the session (DSD_RATE_PLAN_OK: none) */
    uint32_t refused_readback_hz; /* that refusal's read-back */
    int refused_forced;           /* and its forced flag */
    int published_rate_out_hz;    /* the demod rate the stream publishes for the other threads */
    int published_forced;         /* and the forced flag */
    /* The stream's input ring in floats (0: none allocated), and whether the driver delivers centred I/Q (a native
       Airspy), so no Fs/4 shift runs. */
    size_t input_ring_capacity_floats;
    int centered_iq;
    /* The stream open's mark for the auto squelch (demod_state::squelch_new_stream), which a session's start sets as a
       stream open does (issue #899): a retune to another centre drops it, one on the same centre keeps it. */
    int new_stream_mark;
    /* rtl_stream_test_open_radio_capture() only: the receiver a block of the programmed capture carries into the shared
       tap, stamped by the demod's own path (demod_feed_signal_search()) and read back (rtl_signal_capture_get()); -1
       when the programming failed or the tap holds no capture. */
    int tap_receiver;
} rtl_stream_test_capture_result;

/* Plan every later programming for @p backend (a dsd_rate_plan_backend) in place of the open device's, -1 for the
 * device's own (issue #806): a fake RTL-SDR dongle reading back another rate then stands in for a SoapySDR device whose
 * driver snaps the rate. Set while no stream runs. */
void rtl_stream_test_set_rate_plan_backend(int backend);
/* Let the next @p ok I/Q rate step designs through, then fail the @p failing after them as when their memory is not
 * there (0, 0: none fail). Set while no stream runs. Returns the designs asked for since the last call. */
int rtl_stream_test_fail_step_designs(int ok, int failing);

/* The source identity a capture's sidecar records (source_args) for @p source_kind (RTL_STREAM_TEST_SOURCE_*) and @p opts,
 * into @p out_args of @p out_args_size bytes. */
void rtl_stream_test_capture_backend_args(const dsd_opts* opts, int source_kind, char* out_args, size_t out_args_size);

/* Run the stream start's device programming for @p center_hz with @p dev as the open device, @p direct_sampling the
 * configured direct sampling mode and @p opts the session options; the stream's own state comes back afterwards. */
int rtl_stream_test_program_initial_capture(struct rtl_device* dev, const dsd_opts* opts, uint32_t center_hz,
                                            int direct_sampling, rtl_stream_test_capture_result* out);
/* Run the start's programming as above, then a controller retune's to @p retune_center_hz; @p out holds the
 * retune's. */
int rtl_stream_test_program_retune_capture(struct rtl_device* dev, const dsd_opts* opts, uint32_t center_hz,
                                           uint32_t retune_center_hz, int retune_rate_in_hz,
                                           rtl_stream_test_capture_result* out);

/* The stream's radio sources, as rtl_sdr_fm.cpp numbers them (rtl_stream_test_open_radio_capture()). */
enum {
    RTL_STREAM_TEST_SOURCE_RTL_TCP = 1,
    RTL_STREAM_TEST_SOURCE_SOAPY = 2,
    RTL_STREAM_TEST_SOURCE_AIRSPY = 4,
};

/* The radio part of a stream open for @p source_kind with @p dev as the open device, with no thread started: the
 * stream's default input ring, the input sizing for the source (an Airspy's native rate), the capture-rate check on
 * the rate the device advertises, the start's device programming for @p center_hz (read-back included), then what the
 * open sizes after it. @p out holds the capture and the input ring the open left; the ring is freed and the stream's
 * own state comes back afterwards. Returns -1 with a stream open or a ring allocated, else 0 (the open's result in
 * out->rc). */
int rtl_stream_test_open_radio_capture(int source_kind, struct rtl_device* dev, dsd_opts* opts, uint32_t center_hz,
                                       rtl_stream_test_capture_result* out);

/* A capture-programming session on @p dev as the open device (issue #782 D3): the stream start's programming for
 * @p center_hz, with a 48 kHz demod input, into @p out; then steps, until rtl_stream_test_capture_session_end() puts
 * the stream's own state back. One at a time, with no stream running. */
int rtl_stream_test_capture_session_begin(struct rtl_device* dev, const dsd_opts* opts, uint32_t center_hz,
                                          rtl_stream_test_capture_result* out);

/* A step of a capture-programming session (rtl_stream_test_capture_session_step()). */
enum {
    RTL_STREAM_TEST_CAPTURE_HOP = 0,         /* a controller retune to center_hz, at demod input rate value (0: kept) */
    RTL_STREAM_TEST_CAPTURE_GAIN_AUTO = 1,   /* a retune profile's automatic gain */
    RTL_STREAM_TEST_CAPTURE_GAIN_MANUAL = 2, /* a retune profile's manual gain of value tenths of a dB */
    RTL_STREAM_TEST_CAPTURE_AUTOGAIN = 3,    /* the tuner autogain supervisor's gain of value tenths of a dB */
    RTL_STREAM_TEST_CAPTURE_PPM = 4,         /* a PPM correction of value */
    RTL_STREAM_TEST_CAPTURE_OFFSET = 5,      /* offset tuning turned on (value 1) or off */
    /* a manual retune to center_hz at demod input rate value (0: kept), applied, finalized and completed as the
       controller lands one (controller_apply_reconfigure()) */
    RTL_STREAM_TEST_CAPTURE_MANUAL_RETUNE = 6,
    /* the same retune to center_hz carrying a pending PPM correction of value (the rate kept), as the controller lands
       a retune queued with a PPM change */
    RTL_STREAM_TEST_CAPTURE_MANUAL_RETUNE_PPM = 7,
};

/* The input a session's stream reader committed (@p floats past what it had) and its demodulator then took (the next
 * @p floats from where it stood), for rtl_stream_input_listening_since_ns(); the session's end forgets both. */
void rtl_stream_test_input_produced(size_t floats);
void rtl_stream_test_demod_took_input(size_t floats);

/* Run one step; @p out (optional) holds the capture after it, with its rc. Returns -1 with no session, else 0. */
int rtl_stream_test_capture_session_step(int step, uint32_t center_hz, int value, rtl_stream_test_capture_result* out);
/* Whether a rejected PPM correction request was published (the controller's failed-apply notice, which rolls the
 * requested value back) since the last call; takes it. A session's RTL_STREAM_TEST_CAPTURE_MANUAL_RETUNE_PPM publishes
 * a refused correction as the controller's manual retune does. */
int rtl_stream_test_take_rejected_ppm_request(void);
/* Open the session's I/Q capture as a stream start does (stream_open_capture_writer(), @p opts naming it), attached to
 * the session's device; returns the writer, NULL when it did not open. A producer's samples are the caller's to submit
 * (dsd_iq_capture_submit()); the session's retunes record their events as the stream's do (issue #806 X9). */
struct dsd_iq_capture_writer* rtl_stream_test_capture_session_open_capture(const dsd_opts* opts);
/* Finalize it as the stream's shutdown does, with @p ring_drops the input ring's drops at the stream's end. */
void rtl_stream_test_capture_session_close_capture(uint64_t ring_drops);
/* The I/Q capture-stopped warnings the stream logged since the process started (issue #806 X9), the last one's text
 * (without its newline) in @p out_last (may be NULL). */
int rtl_stream_test_capture_stopped_warnings(char* out_last, size_t out_size);
void rtl_stream_test_capture_session_end(void);

/* The stream's tuner-gain callers (rtl_stream_test_apply_gain()). */
enum {
    RTL_STREAM_TEST_GAIN_RETUNE_AUTO = 0,   /* a retune profile's automatic gain */
    RTL_STREAM_TEST_GAIN_RETUNE_MANUAL = 1, /* a retune profile's manual gain, nearest supported */
    RTL_STREAM_TEST_GAIN_AUTOGAIN = 2,      /* the tuner autogain supervisor's nearest manual gain */
};

/* Run one supervisor decision (0: clipping probe, 1: bootstrap, 2: manual step on clipping, 3: manual step up on low
 * input, past the spectral gate), from the manual target @p initial and the seed gain @p seed, preserving stream
 * state. Returns the supervisor's manual target after it. */
int rtl_stream_test_autogain_target(struct rtl_device* dev, int stage, int initial, int seed);

/* A range a SoapySDR driver reports (SoapySDR::Range): a step of 0 takes any value in it. */
typedef struct {
    double minimum;
    double maximum;
    double step;
} rtl_device_test_soapy_range;

typedef struct {
    double gain_db;
    double selected_db;
    int writes;
    int refuse;
    const char* driver_key; /* the driver's key, its profile picked from it as at configure (NULL: none) */
    double rate_hz;         /* the sample rate last set, read back as is unless readback_rate_hz is set */
    int frequency_writes;
    int rate_writes;
    int bandwidth_writes;
    int no_gain_mode;  /* the driver has no automatic gain mode (hasGainMode() false) */
    int no_gain_range; /* the driver lists no gain stages and a 0..0 dB range: it reports no gain */
    int cf32_stream;   /* the device streams cf32, so an I/Q capture can open on it; it lists CF32 when nothing else
                          says what getStreamFormats() lists */
    /* The hardware's key, matched for the profile after the driver's (NULL: none), and soapy_profile as configured
       (NULL: auto). */
    const char* hardware_key;
    const char* requested_profile;
    /* soapy_bandwidth_hz as configured: 0 driver automatic, -1 none (the profile's default applies), above 0 that
       bandwidth. */
    int bandwidth_request_hz;
    /* listSampleRates() and getSampleRateRange(). */
    const double* listed_rates;
    size_t listed_rate_count;
    const rtl_device_test_soapy_range* rate_ranges;
    size_t rate_range_count;
    /* listBandwidths(); getBandwidthRange() reports each as a point, as SoapySDR's default does, unless
       bandwidth_ranges are set. */
    const double* bandwidths;
    size_t bandwidth_count;
    const rtl_device_test_soapy_range* bandwidth_ranges;
    size_t bandwidth_range_count;
    /* The bandwidth last set (0: none), and the rate getSampleRate() reports (0: the rate last set). */
    double last_bandwidth_hz;
    double readback_rate_hz;
    /* setSampleRate() takes the rate, then throws, as a driver whose write fails after it moved the rate does. */
    int rate_write_throws;
    /* Identity: the device reads its keys from the driver as the open does (getDriverKey(), getHardwareKey()), the
       next driver_key_throws / hardware_key_throws lookups throwing; else the keys are set as configured. args: the
       device arguments it was opened with (NULL: none, a bare -i soapy). */
    int identity_from_device;
    /* getStreamFormats() offers CS16 and CF32 (0: none, as a driver whose formats cannot be listed). */
    int stream_formats;
    int driver_key_throws;
    int hardware_key_throws;
    const char* args;
    /* The factory of the enumeration record the open selected (NULL: no record; the arguments' driver= as the SDK
       parses them). */
    const char* factory;
    /* The next bandwidth_write_throws setBandwidth() calls throw without taking the bandwidth. */
    int bandwidth_write_throws;
    /* The bandwidth getBandwidth() reports (0: the bandwidth last set), as a driver whose filter write did not take. */
    double readback_bandwidth_hz;
    /* getBandwidth() calls so far. */
    int bandwidth_reads;
    /* The rate the n-th setSampleRate() delivers (readback_rate_hz from then on; 0: the rate written); past the list
       readback_rate_hz is left as it is. */
    const double* delivered_by_write;
    size_t delivered_by_write_count;
    /* The setSampleRate() call (1 for the first) that throws without taking the rate, as a driver refusing a rate it
       does not list; 0: none. */
    int rate_write_refused_at;
    /* getStreamFormats() lists these, comma-separated, in place of the stream_formats list (NULL: stream_formats
       decides). Changed between calls, it stands for a driver whose formats depend on the rate it runs. */
    const char* stream_format_list;
    /* The driver's native stream format (getNativeStreamFormat()), cached as the open does (NULL: none). */
    const char* native_stream_format;
    /* The device caches CS16 as its stream format, as one whose driver listed only CS16 when it was configured. */
    int cs16_stream;
    /* soapy_stream_format as configured (NULL: auto). */
    const char* requested_stream_format;
    /* setupStream() calls, and the format the last one asked for. Each returns no stream, so the setup fails after. */
    int setup_stream_calls;
    char setup_stream_format[16];
} rtl_device_test_soapy_gain_fake;
/* A control-only Soapy driver with quantized gain readback, counting its tuning writes. NULL without SoapySDR. */
struct rtl_device* rtl_device_test_soapy_gain_device(rtl_device_test_soapy_gain_fake* fake, int named_override);
/* The factory the open keeps for @p args when enumerating them found @p records (each a SoapySDR markup string, the
   records in order; @p count 0: none), into @p out: 0, or -1 without SoapySDR. */
int rtl_device_test_soapy_selected_factory(const char* const* records, size_t count, const char* args, char* out,
                                           size_t out_size);

/* What the open's device selection did (rtl_device_test_soapy_open_selection()). */
typedef struct {
    char factory[64]; /* the factory the open keeps: "" unknown */
    char opened[256]; /* what is left open: "args:<arguments>" (make() of the arguments), "record:<markup>" (make() of
                         a discovery record filled with the arguments), "" nothing */
    int discoveries;  /* discoveries made */
    int failed;       /* the open failed (make() threw) */
} rtl_device_test_soapy_open_result;

/* The open's device selection, with SoapySDR's discovery and make() stood in for: the first discovery of @p args finds
   @p first (@p first_count records, SoapySDR markup strings), every later one @p second; make() of the arguments opens
   a device only when @p make_args_opens (as when they name a driver, or the SDK's own discovery inside make() finds
   one), and make() of a record opens it unless @p record_make_throws. 0, or -1 without SoapySDR. */
int rtl_device_test_soapy_open_selection(const char* args, const char* const* first, size_t first_count,
                                         const char* const* second, size_t second_count, int make_args_opens,
                                         int record_make_throws, rtl_device_test_soapy_open_result* out);
void rtl_device_test_soapy_gain_device_free(struct rtl_device* dev);
/* Set up the RX stream of @p dev (an rtl_device_test_soapy_gain_device()) as its reader does (soapy_setup_stream()):
 * the setup's result, -1 without SoapySDR. The fake's setupStream() records the format it was asked for. */
int rtl_device_test_soapy_gain_device_setup_stream(struct rtl_device* dev);

/* Run one of the stream's tuner-gain callers with @p dev as the open device and report the tuner gain it left
 * published (rtl_stream_get_gain()'s result, value and auto flag); the previous device handle and its published gain
 * come back afterwards. Returns the caller's result: 0 when the gain took. */
int rtl_stream_test_apply_gain(struct rtl_device* dev, int caller, int tenth_db, int* out_published_rc,
                               int* out_published_gain, int* out_published_auto);

/* Note a stream gap (rtl_stream_note_discontinuity(@p reason)) with @p dev as the open device, on channel centre
 * @p center_hz, capture centre @p capture_hz and capture rate @p rate_hz; the stream's own state comes back afterwards.
 * Returns 0, or -1 while a stream runs or for a NULL @p dev. */
int rtl_stream_test_note_discontinuity(struct rtl_device* dev, uint32_t center_hz, uint32_t capture_hz,
                                       uint32_t rate_hz, const char* reason);

/* Exercise a boundary with no applied center; report whether the device step ran. */
int rtl_stream_test_boundary_without_center(int* calls);
/* Configure, clear and restore a simulated stream; bit 0 active, bit 1 cleared, bit 2 restored. */
int rtl_stream_test_activity_swaps(void);

/* The steps of a stream boundary (controller_stream_boundary()), in order; the last three run only after its device
 * step succeeded. */
enum {
    RTL_STREAM_TEST_BOUNDARY_GATE = 1,          /* the reconfigure gate closed and the capture held */
    RTL_STREAM_TEST_BOUNDARY_DEVICE_OP = 2,     /* the device step returned */
    RTL_STREAM_TEST_BOUNDARY_TAIL = 3,          /* the retune tail ran: finalize, mutes, capture hold released */
    RTL_STREAM_TEST_BOUNDARY_DISCONTINUITY = 4, /* the output moved on and the gap was noted */
    RTL_STREAM_TEST_BOUNDARY_RESUME = 5,        /* the producer was let deliver again */
    RTL_STREAM_TEST_BOUNDARY_END = 6,           /* the gate opened */
};

/* Call @p probe(step, @p ctx) on the controller thread at each step of every stream boundary; NULL removes it. Set
 * while no boundary runs. */
void rtl_stream_test_set_stream_boundary_probe(void (*probe)(int step, void* ctx), void* ctx);
/* The device the running stream opened, NULL without one. */
struct rtl_device* rtl_stream_test_device(void);
/* The stream's copies of the tuner gain as applied (tenths of a dB, AUTO_GAIN for automatic): the dongle's, and the
 * auto squelch's context (which a search capture's gain also reads). */
void rtl_stream_test_tuner_gain_copies(int* out_dongle_gain, int* out_squelch_gain);
/* Whether the controller's reconfigure gate is closed (the demod parked between blocks). */
int rtl_stream_test_reconfigure_gate_closed(void);
/* Whether @p dev holds its capture for a reconfiguration (rtl_device_begin_capture_reconfigure()). */
int rtl_device_test_capture_reconfigure_held(const struct rtl_device* dev);
/* rtl_device_test_set_progress_limit_ms()'s kin for the stall recovery budget: the cooldown after a request (60 s)
 * and the time the controller has to take one (2 s); 0 restores the production value. */
void rtl_device_test_set_recovery_cooldown_ms(uint32_t cooldown_ms);
void rtl_device_test_set_recovery_take_ms(uint32_t take_ms);
/* Call @p hook(dev, @p ctx) on the progress monitor's thread once it decided to post a recovery request, before it
 * posts; NULL removes it. */
void rtl_device_test_set_recovery_post_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
/* Call @p hook(dev, @p ctx) when rtl_device_usb_resume_reader() has taken the reader's baseline and is about to start
 * its thread (under the device's lifecycle lock); NULL removes it. */
/* Called after recovery_take claims the request, before its final teardown check. */
void rtl_device_test_set_recovery_take_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
/* Call @p hook(dev, @p ctx) inside rtl_device_usb_recovery_finish(), between the request's move to idle and the close
 * of the restarted reader's hand-off (on the controller's thread); NULL removes it. */
void rtl_device_test_set_recovery_finish_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
/* Call @p hook(dev, @p ctx) inside a USB rtl_device_stop_async() once its stop latched, before it takes the lifecycle
 * lock and clears run (on the stopping thread); NULL removes it. */
void rtl_device_test_set_stop_latched_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
/* Call @p hook(dev, @p ctx) in a USB start that found a completed stop's latch, between reading it and clearing it
 * (#963 D3); NULL removes it. */
void rtl_device_test_set_start_clear_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
void rtl_device_test_set_reader_restart_hook(void (*hook)(struct rtl_device*, void*), void* ctx);
/* Call @p hook(dev, @p ctx) on the progress monitor's thread once samples decided it clears the reset obligation its
 * watch holds (#782), before it clears it; NULL removes it. */
void rtl_device_test_set_owed_clear_hook(void (*hook)(const struct rtl_device*, void*), void* ctx);

/* ---- rtl_tcp (issue #518 WP3) ---- */

/* rtl_tcp_read_header()'s results. */
enum {
    RTL_TEST_TCP_HEADER_SUCCESS = 0,
    RTL_TEST_TCP_HEADER_EOF = 1,
    RTL_TEST_TCP_HEADER_INVALID = 2,
    RTL_TEST_TCP_HEADER_CANCELLED = 3,
    RTL_TEST_TCP_HEADER_TIMEOUT = 4,
};

/* Read an rtl_tcp header from @p sock (a dsd_socket_t) as the device does, within @p budget_ms, cancelled once
 * @p cancelled(@p ctx) is nonzero. Returns an RTL_TEST_TCP_HEADER_* result and, on success, the tuner type and gain
 * count. */
int rtl_device_test_tcp_read_header(intptr_t sock, unsigned int budget_ms, int (*cancelled)(void* ctx), void* ctx,
                                    uint32_t* out_tuner, uint32_t* out_gain_count);
/* The next command unit (a setter's, or a reconnect's replay) holding command @p cmd sends what comes before it and
 * then fails there, as a connection that broke mid-unit does; -1 clears it. */
void rtl_device_test_tcp_fail_command(int cmd);
/* Each send call writes at most @p max_bytes (0: no limit), so every command goes out in partial writes. */
void rtl_device_test_tcp_set_send_chunk(size_t max_bytes);
/* SO_SNDBUF for each connection made from now on (0: the system's). */
void rtl_device_test_tcp_set_sndbuf(int bytes);
/* Call @p hook(generation, @p ctx) in every command send (a setter's, or a replay's), once it holds its connection and
 * that connection's send lock, before anything goes out; NULL removes it. Set while no command is sent. */
void rtl_device_test_tcp_set_send_hook(void (*hook)(uint64_t generation, void* ctx), void* ctx);
/* After a complete setter send, before its connection is checked for commitment. */
void rtl_device_test_tcp_set_commit_hook(void (*hook)(uint64_t generation, void* ctx), void* ctx);
/* Refuse the rtl_tcp start's receive-buffer allocation for the reader: the start fails. */
void rtl_device_test_tcp_refuse_read_buffer(int refuse);
/* Fail the numbered common synchronization initializer (1..5); 0 restores platform initialization. */
void rtl_device_test_refuse_common_sync(int step);
/* Call @p hook(@p ctx) in the reader's discard path, right before each of its receives; NULL removes it. Set while
 * no reader runs. */
void rtl_device_test_tcp_set_discard_hook(void (*hook)(void* ctx), void* ctx);
/* Call @p hook(@p ctx) in the reader's normal path, right before each of its receives; NULL removes it. Set while no
 * reader runs. */
void rtl_device_test_tcp_set_read_hook(void (*hook)(void* ctx), void* ctx);
/* Call @p hook(@p ctx) on the reader once a reconnected connection was released to it, before it takes an earlier open
 * failure back (issue #1027); NULL removes it. Set while no reader runs. */
void rtl_device_test_tcp_set_released_hook(void (*hook)(void* ctx), void* ctx);
/* How many releases from the discard path left an odd byte for the reader to drop, process-wide. */
uint64_t rtl_device_test_tcp_odd_drops(void);
/* How many bytes the reader's discard path received, process-wide. */
uint64_t rtl_device_test_tcp_discard_bytes(void);

/* rtl_tcp hand-off states (rtl_device_test_tcp_state::handoff). */
enum {
    RTL_TEST_TCP_HANDOFF_NONE = 0,
    RTL_TEST_TCP_HANDOFF_QUEUED = 1,
    RTL_TEST_TCP_HANDOFF_CLAIMED = 2,
    RTL_TEST_TCP_HANDOFF_RELEASED = 3,
    RTL_TEST_TCP_HANDOFF_FAILED = 4,
    RTL_TEST_TCP_HANDOFF_CANCELLED = 5,
};

typedef struct {
    uint64_t generation;             /* the published connection's identity; 0 with none */
    int handoff;                     /* RTL_TEST_TCP_HANDOFF_* */
    int stop_requested;              /* the stop latch */
    int gain_took;                   /* the effective record holds a gain state */
    int digital_agc;                 /* the digital AGC the gain state wants */
    int gain_unknown;                /* a failed gain unit may have reached a retired connection */
    uint64_t watchdog_grace_from_ns; /* when the throughput watchdog's grace last started */
} rtl_device_test_tcp_state;

void rtl_device_test_tcp_state_get(struct rtl_device* dev, rtl_device_test_tcp_state* out);

/* A wait for the demod thread to leave its processing block (controller_wait_for_demod_idle(), which every holder of
 * the reconfigure gate runs before it rewrites demod state), as rtl_stream_test_set_demod_idle_wait_probe() reports
 * it. */
enum {
    RTL_STREAM_TEST_DEMOD_IDLE_WAIT_BEGIN = 1,    /* the wait starts */
    RTL_STREAM_TEST_DEMOD_IDLE_WAIT_END_IDLE = 2, /* it returned with no demod block running */
    RTL_STREAM_TEST_DEMOD_IDLE_WAIT_END_BUSY = 3, /* it returned while a demod block still ran */
};

/* Call @p probe(event, @p ctx) on the waiting thread as each such wait starts and returns; NULL removes it. */
void rtl_stream_test_set_demod_idle_wait_probe(void (*probe)(int event, void* ctx), void* ctx);

/* Call @p hook(has_demod, @p ctx) on the demod thread each time it takes a queued demod profile request, before it
 * applies it (rtl_stream_consume_demod_profile_request()), with whether the request holds a symbol profile; NULL
 * removes it. A hook that waits holds the request taken and not yet applied (issue #899). */
void rtl_stream_test_set_profile_taken_hook(void (*hook)(int has_demod, void* ctx), void* ctx);

/* A live block's output write into a full output ring once the stream stops, with no decoder reading
 * (rtl_stream_test_full_output_write_on_stop()). */
typedef struct {
    size_t written;      /* samples the write put in the ring */
    uint64_t elapsed_ms; /* how long the write took to return */
    int exit_forced;     /* it returned only because the test's 1 s watchdog set the global exit */
} rtl_stream_test_full_output_write;

/* Write a block's output into a full output ring while the stream is stopping (should_exit set, no reconfigure gate,
 * no global exit) on a stand-in stream. A watchdog sets the global exit after 1 s and clears it again, so a write that
 * waits for room forever still returns. Run with no stream open; returns 0, or a negative value when it cannot run. */
int rtl_stream_test_full_output_write_on_stop(rtl_stream_test_full_output_write* out);

/* The controller's work items (rtl_stream_test_set_controller_work_hook()). */
enum {
    RTL_STREAM_TEST_WORK_USB_RECOVERY = 1,
    RTL_STREAM_TEST_WORK_TCP_HANDOFF = 2,
    RTL_STREAM_TEST_WORK_RETUNE = 3,
};

/* Call @p hook(kind, @p ctx) on the controller thread once it took a work item, before it runs it; NULL removes it.
 * Set while no stream runs. */
void rtl_stream_test_set_controller_work_hook(void (*hook)(int kind, void* ctx), void* ctx);

/* A live open's rate chain (issue #806) for DSP bandwidth @p dsp_bw_hz: the stream's RTL-shaped request, planned for
 * @p backend (a dsd_rate_plan_backend) on a device that delivers @p device_rate_hz (0: the request) and reads back
 * @p readback_hz (0: what it delivers), its I/Q rate step, then the open's demodulator finalize for @p opts at the
 * rate the chain runs (the resampler chain, symbol timing, the output rate), in a stream open's order.
 * The stream's own state comes back afterwards. Returns -1 for bad arguments or with a stream or device open. */
typedef struct {
    /* 0, or the planner's refusal (a dsd_rate_plan_status); -1 for a failed step design or options the finalize
       refused */
    int rc;
    int passes;
    int rate_out_hz; /* the exact rate after the step */
    int forced;      /* capture_rate_device_forced */
    int step_enabled;
    int step_l;
    int step_m;
    int ted_sps;
    int resamp_enabled; /* the output resampler (FSK digital_resample, monitor audio) */
    int resamp_l;
    int resamp_m;
    unsigned int output_rate_hz;
    int published_rate_out_hz;
    int published_forced;
    int complex_rate_hz; /* demod_state::complex_rate (issue #806) */
    int published_complex_rate_hz;
} rtl_stream_test_live_chain_result;

int rtl_stream_test_live_rate_chain(const dsd_opts* opts, int backend, int dsp_bw_hz, uint32_t device_rate_hz,
                                    uint32_t readback_hz, rtl_stream_test_live_chain_result* out);

/* One symbol profile the decoder asks the front end for (rtl_stream_test_live_chain_profile_steps()). */
typedef struct {
    int cqpsk; /* 0/1, or -1 to leave the CQPSK state */
    int symbol_rate_hz;
    int levels;
    int channel_profile;
    int ted_sps;    /* the TED the decoder queues with it, timed for the output rate it read */
    int via_retune; /* 0: a live request; 1: a retune profile landed as an external backend's retune does; 2: one the
                       controller lands and finalizes; 3: a controller finalize with no profile (a PPM correction);
                       4: the bare CQPSK toggle; 5: a digital decode's live request taken with an analog family
                       request queued before it */
} rtl_stream_test_profile_step;

typedef struct {
    double snr_bias_evm_db; /* rtl_stream_get_snr_bias_evm() */
    int taken;
    unsigned int predicted_rate_hz; /* rtl_stream_output_rate_for_family() for the step's profile, asked before it */
    int ted_sps;
    int symbol_rate_hz;
    int output_kind;
    int channel_profile;
    unsigned int output_rate_hz;
    int resamp_enabled;
    int published_complex_rate_hz;
    int published_ted_sps;
    int published_tetra_stage;
    int generation_moved;    /* the output generation moved: the ring the decoder reads was dropped */
    int resamp_hist_kept;    /* the output resampler still holds what it held before the step */
    int change_number_moved; /* the step counted as a change of the receive chain (rtl_stream_receive_change_seq()) */
} rtl_stream_test_profile_step_result;

/* rtl_stream_test_live_rate_chain()'s open for @p opts (no read-back other than the device's rate), then each of the
 * @p count steps in order, each result in @p out (issue #806: the TED timing and the digital_resample decision a
 * symbol profile lands on). The stream's own state comes back afterwards. Returns -1 for bad arguments or with a
 * stream or device open; @p open_out->rc reports the open. */
int rtl_stream_test_live_chain_profile_steps(const dsd_opts* opts, int backend, int dsp_bw_hz, uint32_t device_rate_hz,
                                             const rtl_stream_test_profile_step* steps, size_t count,
                                             rtl_stream_test_live_chain_result* open_out,
                                             rtl_stream_test_profile_step_result* out);

/* rtl_stream_test_live_rate_chain()'s open for @p opts by a restart during a P25 Phase 2 call
 * (rtl_stream_start_gate::p25p2, issue #1072), in a stream open's order: what it published for the first block in @p out.
 * The stream's own state comes back afterwards. Returns -1 for bad arguments or with a stream or device open, -2 when the
 * open failed. */
int rtl_stream_test_live_open_on_p25p2(const dsd_opts* opts, int backend, int dsp_bw_hz, uint32_t device_rate_hz,
                                       rtl_stream_test_profile_step_result* out);

typedef struct {
    int passes;       /* demod_state::downsample_passes */
    int forced;       /* capture_rate_device_forced */
    int step_enabled; /* the live I/Q rate step runs (issue #806) */
    int step_l;
    int step_m;
    int squelch_step_model; /* the squelches' noise model is the running step's (dsd_demod_squelch_step_model_sync()) */
    /* The reader's resampler ahead of the cascade (demod_state::iq_reader, issue #899): on, its plan, and the
       squelches' noise model built for it (dsd_demod_squelch_reader_model_sync()). Never on with the step. */
    int reader_enabled;
    int reader_in_hz;
    int reader_out_hz;
    int reader_protect_hz;
    int squelch_reader_model;
    long long squelch_plan_designs; /* the auto squelch's floor plans the open designed (behind a reader: its first) */
    int squelch_plan_valid;         /* the floor plan's validity after the open, -1 while none was designed */
    int complex_rate_hz;
    int rate_out_hz;
    int ted_sps;
    int fsk_sample_rate_hz; /* the FSK modem's configured sample rate */
    int output_kind;
    int cqpsk_enable;
    unsigned int output_rate_hz;    /* the output rate the stream landed on */
    unsigned int predicted_rate_hz; /* rtl_stream_output_rate_for_family() for the family @p opts runs */
    long long input_pairs;
    long long emitted; /* samples (CQPSK: symbols) full_demod() and the output resampler emitted for them */
    int tetra_chain;   /* the TETRA chain ran after the blocks */
} rtl_stream_test_post_chain_result;

/* An I/Q replay open of @p opts on a sidecar with no half-band pass and post-demod decimation @p post (the complex rate
 * @p complex_rate_hz, its demod rate that over @p post), then @p blocks blocks of @p pairs complex noise samples
 * through the demodulator and the output resampler (issue #806, X10). The stream's own state comes back afterwards.
 * Returns -1 for bad arguments or with a stream or device open, -3 when the open failed. */
int rtl_stream_test_replay_post_chain(const dsd_opts* opts, uint32_t complex_rate_hz, uint32_t post, int blocks,
                                      int pairs, rtl_stream_test_post_chain_result* out);

/* rtl_stream_test_replay_post_chain() for the sidecar @p sidecar describes (its events left out), planned as a replay
 * of @p opts plans it (the stream's request and filter domain, dsd_iq_replay_plan_rate(); the plan in @p out_plan) and
 * applied, then @p blocks blocks of @p pairs complex noise samples at the capture rate (issue #806). Returns -1 for bad
 * arguments or with a stream or device open, -2 when the plan refused, -3 when the open failed. */
int rtl_stream_test_replay_planned_chain(const dsd_opts* opts, const dsd_iq_replay_config* sidecar, int blocks,
                                         int pairs, dsd_iq_replay_rate_plan* out_plan,
                                         rtl_stream_test_post_chain_result* out);

/* The filter domain a replay of @p sidecar plans for @p opts (issue #806 §13.8): 0 for no
 * ceiling. */
uint32_t rtl_stream_test_replay_filter_domain_hz(const dsd_opts* opts, const dsd_iq_replay_config* sidecar);

/* Call @p probe(@p out, @p ctx) inside rtl_stream_test_replay_post_chain() once the replay open landed and before the
 * stream's own state comes back, so a test can read the stream through its public getters and the metrics hooks
 * while the chain runs. NULL clears it. */
void rtl_stream_test_set_post_chain_probe(void (*probe)(const rtl_stream_test_post_chain_result* out, void* ctx),
                                          void* ctx);

/* The rate planner's passes for a device that runs @p actual_rate_hz whatever is asked, at DSP bandwidth rate
 * @p rate_in_hz (0 when it refuses). */
int rtl_stream_test_passes_for_actual_rate(uint32_t actual_rate_hz, int rate_in_hz);
/* The capture rate, half-band passes and demod rate an RTL-SDR plans for a DSP bandwidth of @p dsp_bw_hz, with no
   device open to force another rate. Returns 0, -1 on bad arguments, -2 while a device is open. */
int rtl_stream_test_capture_plan(int dsp_bw_hz, uint32_t* out_capture_rate_hz, int* out_passes, int* out_rate_out_hz);
/* The stream start's DSP rate warnings at @p dsp_rate_hz for a stream on CQPSK or not (@p cqpsk); returns 1 when it
 * warned that TETRA cannot run there. */
int rtl_stream_test_warn_low_dsp_bw(const dsd_opts* opts, int dsp_rate_hz, int fsk);
/* Logs the derived-SPS line the rate-chain log writes for an output rate, as stream open logs it, and writes it to
 * @p info (empty when there is none). It is the only line the rate-chain log writes about samples per symbol. */
void rtl_stream_test_log_sps_line(unsigned int out_hz, int frame_tetra, char* info, size_t info_size);
/* Forget the rate the last TETRA rate warning named, so the next one warns again. */
void rtl_stream_test_reset_tetra_rate_warning(void);
int rtl_stream_test_digital_resample_chain(int output_kind, int rate_out_hz, int resamp_target_hz, int symbol_rate_hz,
                                           int digital_resample_mode, int capture_rate_device_forced,
                                           unsigned int* out_rate_hz, int* out_resamp_enabled);
int rtl_stream_test_source_policy_matrix(int* out_kind, int* out_rtltcp, int* out_soapy, int* out_replay,
                                         int* out_family, size_t count, char* out_names, size_t names_size,
                                         char* out_soapy_args, size_t args_size);
int rtl_stream_test_mode_policy_matrix(int* out_values, size_t count);
int rtl_stream_test_fsk_profile_policy_matrix(int* out_profiles, size_t count);
uint64_t rtl_stream_test_replay_acknowledge_discarded_span(uint64_t submitted_gen, uint64_t consumed_gen);
int rtl_stream_test_fsk_reacquire(int output_kind, size_t queued_samples, int cached_symbols, size_t* out_used_after,
                                  int* out_cache_pending_after, uint32_t* out_generation_before,
                                  uint32_t* out_generation_after, int* out_request_rc, int* out_consumed);

typedef struct rtl_stream_test_cqpsk_reacquire_result {
    size_t used_after;
    int cache_pending_after;
    uint32_t generation_before;
    uint32_t generation_after;
    int request_rc;
    int second_request_rc;
    int consumed;
    int second_consumed;
    float fll_freq_before;
    float fll_freq_after;
    float fll_phase_after;
    float costas_freq_after;
    float costas_phase_after;
    float costas_error_after;
    float ted_mu_after;
    float ted_delay_after;
    float diff_prev_r_after;
    float diff_prev_j_after;
    float cqpsk_agc_before;
    float cqpsk_agc_after;
    int resamp_phase_after;
    int histories_cleared;
    int output_kind_after;
    int symbol_rate_after;
    int channel_profile_after;
    int ted_sps_after;
} rtl_stream_test_cqpsk_reacquire_result;

int rtl_stream_test_cqpsk_reacquire(int active_cqpsk, int symbol_rate_hz, int ted_sps, size_t queued_samples,
                                    int cached_symbols, rtl_stream_test_cqpsk_reacquire_result* out_result);

typedef struct rtl_stream_test_fll_retune_result {
    float fll_freq_before;
    float fll_freq_after;
    float fll_pre_after; /* the TETRA mixer frequency, which stays 0 off the TETRA chain */
    float retained_fll_scale;
    int reset_retained_fll;
    int restored_cached_fll;
    int distant_frequency_reason;
    /* The stream open's mark for the auto squelch (demod_state::squelch_new_stream), set before the retune: 0 after a
       retune to another centre drops it, 1 after one on the same centre keeps it (issue #899). */
    int new_stream_mark_after;
} rtl_stream_test_fll_retune_result;

int rtl_stream_test_fll_retune_policy(uint32_t previous_center_freq_hz, uint32_t next_center_freq_hz,
                                      int previous_rate_out_hz, int next_rate_out_hz,
                                      rtl_stream_test_fll_retune_result* out_result);

typedef struct rtl_stream_test_fll_retune_cache_result {
    int first_hop_reset;
    float first_hop_fll_after;
    int cc_restore_used_cache;
    float cc_restore_fll_after;
    float expected_cc_fll;
    int vc_restore_used_cache;
    float vc_restore_fll_after;
    float expected_vc_fll;
} rtl_stream_test_fll_retune_cache_result;

int rtl_stream_test_fll_retune_cache_round_trip(rtl_stream_test_fll_retune_cache_result* out_result);
int rtl_stream_test_fll_retune_cache_stores(float leaving_fll_freq, int* out_restored);

/* One retune reset (demod_reset_on_retune()) of a test demod whose band-edge FLL holds pre_freq + freq rad/sample at
 * previous_rate_out_hz, behind a mixer phasor that is not (1, 0). @p reason is a reset reason's name (as the RETUNE
 * debug log prints it, or a stream-gap reason); @p tetra_chain is demod_state::tetra_chain. The seed cache starts
 * empty. */
typedef struct rtl_stream_test_fll_mixer_retune_result {
    float total_before; /* pre_freq + freq before the reset, rad/sample at the previous rate */
    float pre_after;
    float freq_after;
    float phasor_re_after;
    float phasor_im_after;
    int reset_retained_fll;
    int restored_cached_fll;
    char reason[32]; /* the plan's reason after the reset */
    /* The stream open's mark for the auto squelch, set before the reset: 0 once a reset of any reason but the open's
       own (fresh-stream) moved the centre, 1 on the same centre (issue #899). */
    int new_stream_mark_after;
} rtl_stream_test_fll_mixer_retune_result;

int rtl_stream_test_fll_mixer_retune(const char* reason, int tetra_chain, float pre_freq, float freq,
                                     uint32_t previous_center_freq_hz, uint32_t next_center_freq_hz,
                                     int previous_rate_out_hz, int next_rate_out_hz,
                                     rtl_stream_test_fll_mixer_retune_result* out_result);

/* Leave a control channel whose FLL holds pre_freq + freq at cc_rate_hz for an uncached voice channel at the same
 * rate, then return to the control channel at return_rate_hz. */
typedef struct rtl_stream_test_fll_mixer_cache_result {
    int hop_reset;
    float hop_pre_after;
    float hop_freq_after;
    int return_restored;
    float return_pre_after;
    float return_freq_after;
} rtl_stream_test_fll_mixer_cache_result;

int rtl_stream_test_fll_mixer_cache_round_trip(int tetra_chain, float pre_freq, float freq, int cc_rate_hz,
                                               int return_rate_hz, rtl_stream_test_fll_mixer_cache_result* out_result);
int rtl_stream_test_retune_profile_request_binding(int* out_first_profile, int* out_second_profile,
                                                   uint32_t* out_first_freq_hz, uint32_t* out_second_freq_hz,
                                                   uint32_t* out_first_request_id, uint32_t* out_second_request_id);
int rtl_stream_test_retune_profile_coalesced_no_profile(int* out_profile, uint32_t* out_profile_freq_hz,
                                                        uint32_t* out_manual_freq_hz, uint32_t* out_request_id,
                                                        uint32_t* out_coalesced_request_id);
int rtl_stream_test_tagged_retune_ownership(uint64_t owner_token, uint64_t contender_token, int terminal_result,
                                            uint32_t* out_owner_freq_hz, uint32_t* out_profile_freq_hz,
                                            uint64_t* out_owner_token, int* out_completion_result);
int dsd_rtl_stream_test_retune_without_controller_rejected(void);
int rtl_stream_test_retune_profile_gain_binding(int* out_gain_is_set, int* out_gain_tenth_db, int* out_gain_is_auto,
                                                int* out_autogain_is_set, int* out_autogain_on);
int rtl_stream_test_retune_autogain_landing(int manual_gain, int profile_autogain_on, int explicit_after,
                                            int explicit_on, int* out_autogain_on);
int rtl_stream_test_autogain_first_block_keeps_flag(int flag, int* out_autogain_on);
int rtl_stream_test_open_tuner_autogain(int capable, int* out_autogain_on);
void rtl_stream_test_reset_tuner_autogain(void);

typedef struct rtl_stream_test_finalize_profile_result {
    int symbol_rate_hz;
    int symbol_levels;
    int ted_sps;
    int sps_is_integer;
    int channel_lpf_profile;
} rtl_stream_test_finalize_profile_result;

/* Seed the published symbol profile, then run the retune finalize path with the given decoder
 * options (NULL models a replay RESET) and report the profile the front end ended up on. */
int rtl_stream_test_finalize_rate_chain_profile(const dsd_opts* opts, int rate_out_hz, int seed_symbol_rate_hz,
                                                int seed_symbol_levels, int seed_channel_profile,
                                                rtl_stream_test_finalize_profile_result* out_result);

/* Demod fields that define a receive family, as a fresh stream open would leave them. */
typedef struct rtl_stream_test_demod_fields {
    int output_kind;
    int cqpsk_enable;
    int demod_is_fm;
    int demod_is_qpsk;
    int demod_is_am; /* dsd_demod_am_active(): the AM envelope detector */
    int deemph;
    int deemph_a_q15;
    int audio_lpf_enable;
    int channel_lpf_enable;
    int channel_lpf_profile;
    int channel_lpf_width_hz;
    int analog_family;
    int analog_demod;
    int symbol_rate_hz;
    int symbol_levels;
    int ted_enabled;
    int ted_sps;
    int sps_is_integer; /* the complex demod rate is a whole multiple of the symbol rate */
    int resamp_enabled;
    int resamp_l;
    int resamp_m;
    int output_rate;
    int fsk_sample_rate_hz;
    int fsk_symbol_rate_hz;
    int fsk_levels;
    int fsk_channel_profile;
    /* Carrier and timing loops, in micro-radians: a fresh open starts them from zero, and the Gardner TED waits to
       initialise from the SPS on its first block. */
    int costas_freq_urad;
    int costas_phase_urad;
    int fll_freq_urad;
    int fll_phase_urad;
    int fll_pre_freq_urad;  /* the TETRA mixer frequency */
    int fll_pre_phase_urad; /* the mixer phasor's angle; (1, 0) and a zeroed phasor both read 0 */
    int ted_awaiting_init;
    /* Monitor audio state, in millionths: a fresh open starts de-emphasis, DC and the audio LPF at zero and the
       squelch envelope open (1000000). */
    int deemph_avg_u;
    int dc_avg_u;
    int audio_lpf_state_u;
    int squelch_env_u;
    int squelch_gate_open;
    int squelch_hits;         /* consecutive squelched blocks toward a multi-frequency hop: 0 after an open */
    int am_carrier_u;         /* the AM detector's carrier estimate, in millionths: 0 (cold) after an open */
    int am_squelched_samples; /* the AM detector's closed-squelch run: 0 after an open */
    /* 1 when the filter delay lines hold nothing (no resampler counts as clear), as after a fresh open. */
    int channel_hist_clear;
    int hb_hist_clear;
    int resamp_hist_clear;
    /* 1 when the I/Q DC and I/Q balance estimates are zero, as an open starts them. */
    int iq_correction_clear;
    /* 1 when the post-demod decimator's delay line, head and phase are at their start (none counts as clear). */
    int post_decim_clear;
} rtl_stream_test_demod_fields;

/* A symbol profile a -fA session applies on its own, without a family request, which moves the front end off the
 * analog monitor while the stream stays on the analog family. */
enum {
    RTL_STREAM_TEST_UNDER_ANALOG_NONE = 0,
    RTL_STREAM_TEST_UNDER_ANALOG_CQPSK_TOGGLE = 1, /* the DSP menu's CQPSK toggle: symbols instead of monitor audio */
    RTL_STREAM_TEST_UNDER_ANALOG_TYPED_ROW = 2,    /* a typed DMR scan row: monitor output on the row's channel */
    /* The DSP menu's CQPSK toggle still queued, not yet consumed, when the digital mode is picked (both commands in
       one drain of the decoder's command queue): the family request must not land on it. */
    RTL_STREAM_TEST_UNDER_ANALOG_CQPSK_TOGGLE_QUEUED = 3,
};

/* What svc_publish_symbol_profile() queues for a digital mode after the family request. */
typedef struct rtl_stream_test_digital_request {
    int cqpsk_enable;
    int symbol_rate_hz;
    int levels;
    int channel_profile;
    int ted_sps;
    /* 1: the demod thread reaches a block boundary between the family request and the symbol profile request. */
    int boundary_between_requests;
    /* RTL_STREAM_TEST_UNDER_ANALOG_*: a profile the -fA session had applied before the digital mode was picked
       (rtl_stream_test_analog_start_family_switch() only). */
    int profile_under_analog;
} rtl_stream_test_digital_request;

typedef struct rtl_stream_test_family_switch_result {
    rtl_stream_test_demod_fields fresh_digital;
    rtl_stream_test_demod_fields fresh_analog;
    rtl_stream_test_demod_fields switched_analog;
    rtl_stream_test_demod_fields switched_digital;
    int analog_request_rc;
    int digital_request_rc;
    int analog_deferred_until_consume; /* 1 when the live request left demod state alone until consumed */
    int digital_held_until_profile;    /* 1 when a boundary before the symbol profile left the analog family in place */
    uint32_t generation_before;
    uint32_t generation_after_analog;
    uint32_t generation_after_digital;
    size_t used_before;
    size_t used_after_analog;
    size_t used_after_digital;
    int published_analog_rc;
    int published_kind;
    int published_width_hz;
    int published_lpf_on;
    int published_after_digital_rc;
    unsigned int predicted_analog_output_rate;  /* rtl_stream_output_rate_for_family() before the analog switch */
    unsigned int predicted_digital_output_rate; /* ... and before the digital switch */
    /* Output kind once the digital session, after the switch, has had a CQPSK symbol profile applied and then a C4FM
       one: a fresh digital open comes back to the FSK discriminator. */
    int output_kind_after_cqpsk_round_trip;
    /* The two legs of that round trip, CQPSK then C4FM: the output kind each ran, and the output rate after it. */
    int round_trip_output_kind[2];
    int round_trip_output_rate[2];
    /* The DSP menu's CQPSK toggle (a CQPSK flip with no symbol profile, as apply_dsp_op_cqpsk_toggle() queues it) made
       twice, right after the switch and on a fresh open of the digital mode: the channel profile, output kind and
       symbol levels after each. Turning CQPSK off returns to the FSK channel profile an open picks from the decode
       modes it runs. */
    int switched_toggle_channel_profile[2];
    int switched_toggle_output_kind[2];
    int switched_toggle_levels[2];
    int fresh_toggle_channel_profile[2];
    int fresh_toggle_output_kind[2];
    int fresh_toggle_levels[2];
    /* With a profile_under_analog: the -fA session once that profile landed, before the digital mode was picked. */
    int under_analog_output_kind;
    int under_analog_channel_profile;
    int under_analog_family;        /* demod_state::analog_family */
    int under_analog_published;     /* rtl_stream_get_analog_profile() */
    int under_analog_family_active; /* rtl_stream_analog_family_active(), what the decoder times the switch by */
    /* After the switch: rtl_stream_analog_family_active() */
    int family_active_after_digital;
    /* rtl_stream_test_analog_start_family_switch() only: the same running stream switched back onto the analog
       family it started on (the start's kind and width, after stale monitor state was seeded again), as the operator
       picking the analog preset again does. reentered_* are its request, its demod state and what it published. */
    int reentered_analog_request_rc;
    rtl_stream_test_demod_fields reentered_analog;
    int reentered_published_rc;
    int reentered_published_kind;
    int reentered_published_width_hz;
} rtl_stream_test_family_switch_result;

/* Open @p digital_opts at @p rate_hz, switch live to @p analog_opts and back (each request consumed the way the
 * demod thread consumes it between blocks), and report each state next to a fresh open of the same options. Before
 * each switch the session being left gets running carrier/timing loops and stale monitor audio and filter state.
 * @p forced_rate_out_hz > 0 has the device settle every open on that demod rate instead (a fixed rate grid, such as
 * Airspy's 78125 Hz), which puts the digital resampler under its forced-rate policy. The stream keeps the options
 * snapshot it opened with throughout, as the orchestrator's private copy does in a real session: only the family
 * requests, and the digital decode modes the decoder notes before its digital one (rtl_stream_set_digital_decode_modes()
 * with @p digital_opts, as svc_publish_symbol_profile() notes them), tell it about the switches. The DSP menu's CQPSK
 * toggle is made twice on the fresh digital open (a stream that opened with @p digital_opts) and after the switch. */
int rtl_stream_test_analog_family_switch(const dsd_opts* digital_opts, const dsd_opts* analog_opts, int rate_hz,
                                         int forced_rate_out_hz, const rtl_stream_test_digital_request* digital_request,
                                         rtl_stream_test_family_switch_result* out);

/* The session a -fA start leaves before a digital mode is picked: open @p analog_opts at @p rate_hz, give it running
 * carrier/timing loops and stale monitor audio and filter state, and switch live to @p digital_opts through
 * @p digital_request. Fills fresh_digital (a fresh open of @p digital_opts), fresh_analog (the -fA open the session
 * started from), switched_digital and the digital-switch fields; the analog request fields stay zero, and
 * generation_after_analog is the generation the -fA session ran at (after the profile_under_analog, if any, which is
 * applied and consumed at a block boundary before the stale state is seeded, and reported in the under_analog_*
 * fields; RTL_STREAM_TEST_UNDER_ANALOG_CQPSK_TOGGLE_QUEUED is queued the same way but left unconsumed, so the
 * under_analog_* fields still show the monitor). Then the digital session, with stale state seeded again, is switched
 * back onto @p analog_opts' analog profile (the reentered_* fields). */
int rtl_stream_test_analog_start_family_switch(const dsd_opts* digital_opts, const dsd_opts* analog_opts, int rate_hz,
                                               int forced_rate_out_hz,
                                               const rtl_stream_test_digital_request* digital_request,
                                               rtl_stream_test_family_switch_result* out);

/* rtl_stream_test_analog_start_family_switch() on a -fA session at @p rate_hz (no forced rate), with a retune landing
 * between the decoder's digital requests (timed for the rate the stream published when they were made) and the demod
 * thread's consume: the device settles the retune on @p landed_rate_out_hz and the rate chain is finalized as the
 * controller finalizes one. fresh_digital is an open of @p digital_opts the device forces to @p landed_rate_out_hz. */
int rtl_stream_test_analog_start_family_switch_across_retune(const dsd_opts* digital_opts, const dsd_opts* analog_opts,
                                                             int rate_hz, int landed_rate_out_hz,
                                                             const rtl_stream_test_digital_request* digital_request,
                                                             rtl_stream_test_family_switch_result* out);

/* Channel profile after the DSP menu's CQPSK toggle turned CQPSK on and off again, for a P25 C4FM open (at 48 kHz)
 * whose decoder has noted D-STAR as its digital modes (rtl_stream_set_digital_decode_modes()). */
typedef struct rtl_stream_test_noted_modes_result {
    int unswitched_profile; /* no live family switch yet */
    int switched_profile;   /* after a live switch to analog and back to digital (D-STAR's symbol profile) */
    int reopened_profile;   /* the same switches after a new open, which drops the note, with no note since */
} rtl_stream_test_noted_modes_result;

int rtl_stream_test_noted_digital_modes_scope(rtl_stream_test_noted_modes_result* out);

/* A live switch to analog whose ring clear meets a decoder read in flight. */
typedef struct rtl_stream_test_read_race_result {
    int paused;                  /* 1 when the read stopped between its copy and its tail store */
    int switch_done_during_read; /* 1 when the switch finished while the read was still stopped there */
    int read_got;                /* what the live read returned (0: discarded, the generation moved under it) */
    int analog_family_after;     /* demod_state::analog_family once both finished */
    size_t used_before;
    size_t used_after; /* samples the ring reports once both finished */
    size_t tail_after;
    size_t head_after;
    uint32_t generation_before;
    uint32_t generation_after;
} rtl_stream_test_read_race_result;

/* Open DMR at 48 kHz with a seeded output ring and queue a switch to analog. A decoder-side live read then stops
 * between copying samples and publishing its tail, and another thread consumes the switch as the demod thread would
 * (its ring clear included). The read stays stopped until the switch finished or @p hold_ms passed, then completes. */
int rtl_stream_test_family_switch_during_live_read(int hold_ms, rtl_stream_test_read_race_result* out);

/* A live switch to analog whose ring clear meets a decoder read that reaches the ring before it. */
typedef struct rtl_stream_test_clear_race_result {
    int paused;                  /* 1 when the switch stopped in its ring clear, before taking ready_m */
    int switch_done_during_read; /* 1 when the switch finished before the read did */
    int read_got;                /* what the live read returned */
    int analog_family_after;     /* demod_state::analog_family once the switch finished */
    size_t used_before;
    size_t used_after; /* samples the ring reports once the switch finished */
    size_t tail_after;
    size_t head_after;
    uint32_t generation_before; /* before the switch */
    uint32_t read_generation;   /* the generation the read ran under */
    uint32_t generation_after;  /* once the switch finished */
} rtl_stream_test_clear_race_result;

/* Open DMR at 48 kHz with a seeded output ring and queue a switch to analog. Another thread consumes the switch as the
 * demod thread would and stops in its ring clear after the clear's first generation bump, before it takes ready_m;
 * a decoder-side live read then runs from start to end, and the switch is released to finish. */
int rtl_stream_test_live_read_during_family_switch_clear(rtl_stream_test_clear_race_result* out);

/* The wait inside a decoder-side live read (which, as the orchestrator makes it, carries no decoder state) on an empty
 * output ring whose producer delivers one sample after @p feed_after_ms, with the Signal search owner set to
 * @p search_owner (0: no search). @p analog_monitor enables the NFM idle yield. Reports what the read returned
 * (-1 for a search deadline, 0 for an idle monitor) and how long it waited. */
int rtl_stream_test_search_live_read_bound(uint64_t search_owner, const dsd_opts* live_opts, int feed_after_ms,
                                           int* out_got, uint64_t* out_waited_ms);

/* rtl_stream_test_search_live_read_bound()'s read (issue #518 D4) with @p dev as the open device, whose stream (or lack
 * of one, rtl_device_has_stream()) it reads by, for a reader that does (@p want_no_stream) or does not take
 * DSD_RTL_READ_NO_STREAM, and does (@p want_idle_bound, the decoder's hunt: issue #834) or does not take
 * DSD_RTL_READ_IDLE, and does (@p want_empty_return, the hunt's first read) or does not take DSD_RTL_READ_EMPTY. After
 * @p event_after_ms the producer calls @p event (when set), then delivers one sample when @p feed is set. The read
 * calls @p after_wait (when set) once, on its own thread, after its first wait and before it looks again: a test
 * stretches that wait there, as a busy host does. */
typedef struct {
    struct rtl_device* dev;
    uint64_t search_owner;
    const dsd_opts* live_opts;
    int want_no_stream;
    int want_idle_bound;
    int want_empty_return;
    int event_after_ms;
    void (*event)(void* ctx);
    void* event_ctx;
    int feed;
    void (*after_wait)(void);
} rtl_stream_test_live_read_request;

/* Reports what the read returned (a sample count, -1, 0 for an idle monitor, DSD_RTL_READ_YIELD,
 * DSD_RTL_READ_NO_STREAM, DSD_RTL_READ_IDLE or DSD_RTL_READ_EMPTY) and how long it waited; returns 0 when the read
 * ran. */
int rtl_stream_test_live_read(const rtl_stream_test_live_read_request* req, int* out_got, uint64_t* out_waited_ms);

/* The timed waits on the empty output ring the last live read of rtl_stream_test_live_read() (or
 * rtl_stream_test_search_live_read_bound()) made before it returned, each of which timed out: 0 for a read that
 * returned at its first empty poll. */
uint64_t rtl_stream_test_last_live_read_waits(void);
/* Set or clear a USB device's recovering state (the swap's), which rtl_device_has_stream() reads as no stream. */
void rtl_device_test_set_recovering(struct rtl_device* dev, int on);

typedef struct rtl_stream_test_digital_row_result {
    int open_rc;
    /* After the row's symbol profile landed on the -fA session. */
    int row_output_kind;
    int row_analog_family;    /* demod_state::analog_family */
    int row_published_family; /* rtl_stream_get_analog_profile(), what the decoder sees */
    int row_output_rate;
    int row_resamp_l;
    int row_resamp_m;
    /* A digital family request with no symbol profile behind it, at one block boundary. */
    int lone_request_rc;
    int lone_request_held; /* 1 when it stayed queued, waiting for a symbol profile */
    /* The row's symbol profile a scoped command republishes during the row, with no family request: on an analog
       session the decoder asks for the digital family only when its configured mode is digital. */
    int republish_rc;
    uint32_t generation_before;
    uint32_t generation_after;
    size_t used_before;
    size_t used_after;
    int output_kind_after;
    int output_rate_after;
    int resamp_l_after;
    int resamp_m_after;
    /* The -fA baseline requested back when the row is left. */
    int restore_rc;
    int restored_output_kind;
    int restored_published_family;
    int restored_output_rate;
    uint32_t generation_after_restore;
} rtl_stream_test_digital_row_result;

/* An analog session at @p rate_hz on a typed DMR scan row that queued only its symbol profile: the front end keeps
 * the monitor output, with the row's channel profile in place of the analog channel, while the analog family flag is
 * still set. Queue a lone digital family request (held for a symbol profile, then dropped), then republish the row's
 * symbol profile as a scoped command on the analog session does, then request the -fA baseline back as the row's
 * leave does; each consumed at a demod-thread block boundary. The session is a -fA open, or with @p start_digital a
 * DMR open switched live to analog first; either way the stream keeps the options snapshot it opened with, as a real
 * session's does. */
int rtl_stream_test_digital_row_on_analog_session(int rate_hz, int start_digital,
                                                  rtl_stream_test_digital_row_result* out);

typedef struct rtl_stream_test_am_symbol_profile_result {
    int open_rc;
    int am_on_open;         /* dsd_demod_am_active() on the -fM open */
    int am_after_cqpsk_off; /* ... after a CQPSK-off toggle on that monitor, whose CQPSK is off already */
    /* Under a typed digital row's CQPSK-off symbol profile, consumed at a block boundary. */
    int row_monitor; /* dsd_demod_analog_monitor_active() */
    int row_am;      /* dsd_demod_am_active(): 0, full_demod() reads the row's signal with the discriminator */
    int row_kind;    /* demod_state::analog_demod */
    int am_after_restore; /* dsd_demod_am_active() once a symbol profile restored after a failed tune applied (4800/4, WIDE) */
    int am_after_width_request; /* ... once an AM width request on that monitor was consumed */
    int width_after_request;    /* demod_state::channel_lpf_width_hz, likewise */
    /* Retunes landed as the controller lands them: a typed digital row's CQPSK-off symbol profile, then the analog
       profile a row running the analog family queues for its target (dsd_engine_scan_tune_to_freq()). */
    int retune_row_am;         /* dsd_demod_am_active() once the row's retune landed */
    int retune_analog_am;      /* ... once the analog profile's retune landed */
    int retune_analog_monitor; /* dsd_demod_analog_monitor_active(), likewise */
    int retune_analog_width;   /* demod_state::channel_lpf_width_hz, likewise */
} rtl_stream_test_am_symbol_profile_result;

/* An AM monitor (-fM) opened at @p rate_hz, running live, taken through every CQPSK-off symbol profile a session can
 * put on it without a family or kind switch: a CQPSK toggle that finds CQPSK off already, a typed digital scan row's
 * profile, the restore of the monitor's own profile a failed tune queues, an AM width request after that, and the
 * same row profile and then an analog row's analog profile landed by retunes. */
int rtl_stream_test_am_monitor_symbol_profiles(int rate_hz, rtl_stream_test_am_symbol_profile_result* out);

typedef struct rtl_stream_test_typed_row_leave_result {
    int open_rc;
    int row_monitor;   /* dsd_demod_analog_monitor_active() with the outgoing typed row's profile on air */
    int taken;         /* the incoming typed row's retune was taken (by the controller, or by the external landing) */
    int leave_rc;      /* the leave's rtl_stream_request_analog_profile() */
    int leave_monitor; /* dsd_demod_analog_monitor_active() once the demod thread took the leave's request */
    int leave_outcome; /* rtl_stream_receive_request_outcome() of the leave's request then */
    /* Once the incoming row's retune landed, and published as the demod thread publishes. */
    int landed_family;          /* demod_state::analog_family */
    int landed_output_kind;     /* demod_state::output_kind */
    int landed_cqpsk_enable;    /* demod_state::cqpsk_enable */
    int landed_channel_profile; /* demod_state::channel_lpf_profile */
    int landed_monitor;         /* dsd_demod_analog_monitor_active() */
    int landed_published;       /* rtl_stream_get_analog_profile(), what the decoder sees */
    int landed_published_kind;
    int boundary_monitor; /* dsd_demod_analog_monitor_active() at the demod thread's next block boundary */
} rtl_stream_test_typed_row_leave_result;

/* A -Y scan on a -fA (@p kind FM) or -fM (AM) session left while a typed digital row's retune is in flight (issue
 * #582). The outgoing typed row's symbol profile is on air (the analog family, off the monitor). The incoming row's
 * retune queues its symbol profile (@p row_symbol_profile, RTL_STREAM_TEST_SYMBOL_DMR_FSK or _P25_CQPSK) with no
 * receive family, as a row does whose configured mode is analog, and the controller takes it. The leave then asks for
 * the monitor (rtl_stream_request_analog_profile()), which the demod thread takes at its next block boundary before the
 * retune lands, as it does when the controller starts the retune late. The retune lands last: on the controller, or
 * with @p external_backend as an external backend's retune does. With @p leave_before_queue the leave's request is made
 * before the retune's profile is queued instead, which leaves that profile newer than the request. */
int rtl_stream_test_typed_row_retune_across_leave(int kind, int row_symbol_profile, int leave_before_queue,
                                                  int external_backend, rtl_stream_test_typed_row_leave_result* out);

/* What the front end runs at one step of the family-less retune cases below. */
typedef struct rtl_stream_test_front_end_state {
    int analog_family;   /* demod_state::analog_family */
    int output_kind;     /* demod_state::output_kind */
    int cqpsk_enable;    /* demod_state::cqpsk_enable */
    int channel_profile; /* demod_state::channel_lpf_profile */
    int symbol_rate_hz;  /* demod_state::symbol_rate_hz */
    int monitor;         /* dsd_demod_analog_monitor_active() */
    int published;       /* rtl_stream_get_analog_profile() */
} rtl_stream_test_front_end_state;

typedef struct rtl_stream_test_digital_leave_result {
    int rc;            /* 0 when every request was accepted and the retune taken */
    int leave_outcome; /* rtl_stream_receive_request_outcome() of the leave's symbol profile request, once taken */
    rtl_stream_test_front_end_state configured;  /* the DMR session's own profile, before the scan row */
    rtl_stream_test_front_end_state after_leave; /* once the demod thread took the leave's requests */
    rtl_stream_test_front_end_state landed;      /* once the row's retune landed, late */
    rtl_stream_test_front_end_state after;       /* four demod block boundaries later */
} rtl_stream_test_digital_leave_result;

/* A -Y scan on a DMR session left while a typed row's retune is in flight (issue #582): the row's retune carries no
 * family (the configured mode is digital: a digital-only session's retunes never attach one), its symbol profile
 * @p row_symbol_profile (RTL_STREAM_TEST_SYMBOL_P25_CQPSK or _P25_C4FM_EXPLICIT). The controller has taken it and
 * starts it late. The leave (channel_scan_restore_frontend()) supersedes the family-less retunes outstanding
 * (rtl_stream_supersede_familyless_retunes()), then asks for the digital family (with @p landing, as the marked
 * landing) and the session's DMR symbol profile, which the demod thread takes before the retune lands. With
 * @p leave_before_queue the leave is made before the row's profile is queued instead. */
int rtl_stream_test_digital_leave_across_familyless_retune(int row_symbol_profile, int landing, int leave_before_queue,
                                                           rtl_stream_test_digital_leave_result* out);

typedef struct rtl_stream_test_older_analog_request_result {
    int rc;              /* 0 when every request was accepted and the retune taken */
    int request_outcome; /* rtl_stream_receive_request_outcome() of the older analog request, at the next boundary */
    rtl_stream_test_front_end_state landed; /* once the row's retune landed */
    rtl_stream_test_front_end_state after;  /* at the demod thread's next block boundary */
} rtl_stream_test_older_analog_request_result;

/* A width command drained on a -fA (@p kind FM) or -fM (AM) session just before the -Y scanner advanced to a typed
 * digital row (issue #582): a live analog request the demod thread has not taken, then the row's retune, whose symbol
 * profile @p row_symbol_profile carries no family (with @p attach_digital the digital family is attached instead, as a
 * digital configured session attaches it), which the controller lands before the demod thread's next block boundary. */
int rtl_stream_test_older_analog_request_across_familyless_retune(int kind, int row_symbol_profile, int attach_digital,
                                                                  rtl_stream_test_older_analog_request_result* out);

/* What waits in the live request queue when a digital row's retune lands (rtl_stream_test_queued_profile_across_row()). */
enum {
    RTL_STREAM_TEST_QUEUED_ROW_PROFILE =
        0,                                /* the row left's DMR profile, with the plain digital request it comes with */
    RTL_STREAM_TEST_QUEUED_PROFILE_ALONE, /* a DMR profile that leaves the CQPSK state alone (-1), on its own */
    RTL_STREAM_TEST_QUEUED_CQPSK_TOGGLE,  /* the DSP menu's CQPSK on, which carries no symbol rate */
    RTL_STREAM_TEST_QUEUED_AFTER_RETUNE   /* the first, made after the row's retune was queued */
};

typedef struct rtl_stream_test_queued_profile_result {
    int rc;
    int outcome;                            /* rtl_stream_receive_request_outcome() of the last request queued */
    rtl_stream_test_front_end_state landed; /* once the row's retune landed */
    rtl_stream_test_front_end_state after;  /* at the demod thread's next block boundary */
} rtl_stream_test_queued_profile_result;

/* A DMR session's stream with @p queued waiting for the demod thread when an NXDN48 row's retune, which carries no
 * family, lands (issue #1195). With @p row_keeps_cqpsk the retune names no CQPSK state (-1), as a P25 grant's under
 * DSD_NEO_CQPSK. */
int rtl_stream_test_queued_profile_across_row(int queued, int row_keeps_cqpsk,
                                              rtl_stream_test_queued_profile_result* out);

typedef struct rtl_stream_test_monitor_return_result {
    int open_rc;
    int cqpsk_on;                 /* demod_state::cqpsk_enable once the DSP menu's CQPSK-on toggle was taken */
    int cqpsk_output_kind;        /* demod_state::output_kind, likewise */
    int request_rc;               /* rtl_stream_request_analog_profile() for the return to the monitor, accepted */
    int accepted_cqpsk;           /* demod_state::cqpsk_enable once the analog request alone was taken */
    int accepted_monitor;         /* dsd_demod_analog_monitor_active(), likewise */
    int accepted_kind_active;     /* dsd_demod_am_active() == (kind == AM): the detector of the kind asked for runs */
    int accepted_width_hz;        /* demod_state::channel_lpf_width_hz, likewise */
    int accepted_requested_cqpsk; /* rtl_stream_requested_cqpsk() once it settled */
    int refused_request_rc;       /* the same return asked for again after CQPSK went back on: queued */
    int refused_outcome;          /* rtl_stream_receive_request_outcome() once taken at the lower landed rate */
    int refused_kept_analog;      /* rtl_stream_receive_request_refusal(): the analog family kept */
    int refused_kept_kind;        /* ... and its kind */
    int refused_cqpsk;            /* demod_state::cqpsk_enable after the refusal */
    int refused_output_kind;      /* demod_state::output_kind, likewise */
    int refused_channel_profile;  /* demod_state::channel_lpf_profile, likewise */
    int refused_requested_cqpsk;  /* rtl_stream_requested_cqpsk(), likewise */
} rtl_stream_test_monitor_return_result;

/* An analog monitor of @p kind opened at 48 kHz, running live, with the DSP menu's CQPSK toggle turned on and taken;
 * then the return to the monitor as svc_toggle_rtl_cqpsk() asks for it, the analog request with @p width_hz alone,
 * taken at the same rate; then CQPSK on again and the same request, taken after a retune moved the demod rate to
 * @p landed_rate_hz, which cannot filter the width. */
int rtl_stream_test_monitor_return_from_cqpsk(int kind, int width_hz, int landed_rate_hz,
                                              rtl_stream_test_monitor_return_result* out);

typedef struct rtl_stream_test_width_change_result {
    int request_rc;
    int deferred_until_consume; /* 1 when the queued request left the channel width alone until consumed */
    int width_after;
    int lpf_enable_after;
    int output_kind_after;
    int analog_family_after;
    int plan_invalidated;   /* the consume dropped the channel-filter plan (taps and width) */
    int channel_state_kept; /* 1 when the consume left the (seeded) channel history and pending count as they were */
    int hb_state_kept;      /* likewise every half-band stage's history and pending count */
    int published_width_hz;
    int published_lpf_on;
    uint32_t generation_before;
    uint32_t generation_after;
    size_t used_before;
    size_t used_after;
    /* A second request for the width already running. */
    int same_width_rc;
    int same_width_kept_histories; /* 1 when that request left the (re-seeded) filter histories alone */
    int same_width_kept_plan;
} rtl_stream_test_width_change_result;

/* Run an analog stream at @p rate_hz with NFM width @p width_before_hz (0 = default), give it a designed channel plan
 * and stale filter histories, queue a width-only request for @p width_after_hz while it runs, consume it at a
 * demod-thread block boundary, then queue the same width again. */
int rtl_stream_test_analog_width_change(int rate_hz, int width_before_hz, int width_after_hz,
                                        rtl_stream_test_width_change_result* out);

/* A live width edit on a running NFM monitor, with its blocks run through full_demod(): the half-band cascade, the
 * channel filter, then a pass-through demodulator, so each block's output is the channel filter's (the I/Q DC blocker,
 * I/Q balance and the channel squelch are off). */
typedef struct rtl_stream_test_width_continuity_case {
    int rate_hz;         /* the demod rate the monitor opens at */
    int passes;          /* half-band passes ahead of the channel filter (1..10): the input runs at rate_hz << passes */
    int width_before_hz; /* the NFM width the monitor opens with */
    int width_after_hz;  /* the width the live request asks for */
    /* NULL, or the channel plan the blocks before the edit run in place of the opening width's design. At one rate
       every analog width designs the same tap count (the Blackman transition is fixed), so a seeded plan of another
       length is what makes the edit change the tap count. */
    const float* seeded_taps;
    int seeded_taps_len;
    const float* iq;        /* interleaved input, the sum of block_sizes complex samples */
    const int* block_sizes; /* complex samples per block, each at most MAXIMUM_BUF_LENGTH / 2 */
    int n_blocks;
    int edit_block; /* the request is queued and consumed at the block boundary before this block */
    float* out;     /* the channel filter's output over all the blocks, interleaved */
    int out_cap;    /* floats */
} rtl_stream_test_width_continuity_case;

typedef struct rtl_stream_test_width_continuity_result {
    int request_rc;              /* rtl_stream_request_analog_profile() for the new width, while the stream runs */
    int monitor_after;           /* dsd_demod_analog_monitor_active() once the edit was consumed */
    int width_after;             /* demod_state::channel_lpf_width_hz, likewise */
    int plan_dropped;            /* the consume dropped the running plan, so the next block designs the new width's */
    int channel_state_kept;      /* the consume left the channel history and pending count as they were */
    int hb_state_kept;           /* likewise every half-band stage's history and pending count */
    int channel_pending_at_edit; /* demod_state::channel_lpf_pending when the request was queued */
    int hb_pending_at_edit;      /* the sum of demod_state::hb_pending over the cascade's stages, likewise */
    int taps_before;             /* the plan's tap count on the last block before the edit */
    int taps_after;              /* the plan's tap count on the last block */
    int outputs_before_edit;     /* complex samples the channel filter made before the edit */
    int outputs;                 /* complex samples it made over all the blocks (in out) */
    int channel_pending_end;     /* demod_state::channel_lpf_pending after the last block */
} rtl_stream_test_width_continuity_result;

/* Open the NFM monitor described by @p c, run its blocks with the width edit consumed before c->edit_block, and record
 * the channel filter's output in c->out. Returns 0, or a negative value when the case is invalid, the open failed or
 * the output did not fit c->out_cap. */
int rtl_stream_test_analog_width_continuity(const rtl_stream_test_width_continuity_case* c,
                                            rtl_stream_test_width_continuity_result* out);

/* The channel squelch's hop count (demod_state::squelch_hits) across a block the front end made no samples for. */
typedef struct rtl_stream_test_squelch_hop_result {
    int hits_after_squelched; /* after one block the channel squelch closed on: 1 */
    int hits_after_empty;     /* after an empty block next: still 1, since that block decided nothing */
    int empty_marked;         /* demod_state::front_end_empty after the empty block: 1 */
    int hits_after_open;      /* after a block above the squelch threshold: 0 */
} rtl_stream_test_squelch_hop_result;

/* Open the NFM monitor at 48 kHz and run three blocks through full_demod() and the squelch hop count the demod thread
 * runs after it: a tone under a squelch threshold no block reaches, an empty block, and the tone with a threshold every
 * block passes. */
int rtl_stream_test_squelch_hop_empty_block(rtl_stream_test_squelch_hop_result* out);

/* With no stream running and @p stale_rate_out_hz left in the published rate mirror by an earlier session, ask for an
 * analog profile (@p kind, @p width_hz) through the live request and through a retune profile. Returns the live
 * request's result and stores the retune profile's in @p out_retune_rc; any profile queued is discarded. */
int rtl_stream_test_analog_request_without_stream(int stale_rate_out_hz, int kind, int width_hz, int* out_retune_rc);

typedef struct rtl_stream_test_live_request_result {
    int check_rc;       /* rtl_stream_check_analog_profile() for the same profile, asked before the request */
    int request_rc;     /* rtl_stream_request_analog_profile() while the stream runs */
    int request_queued; /* 1 when that request left something queued for the demod thread */
    int family_before;  /* demod_state::analog_family before the request ... */
    int family_after;   /* ... and after one demod-thread block boundary */
    int width_before;   /* demod_state::channel_lpf_width_hz, likewise */
    int width_after;
    int plan_kept; /* 1 when the boundary left the running channel plan alone */
    int published_width_before;
    int published_width_after;
    int retune_rc;     /* rtl_stream_prepare_retune_analog_profile_for_target() while the stream runs */
    int retune_queued; /* 1 when a retune profile for the target was left pending */
    int monitor_after; /* dsd_demod_analog_monitor_active() after the boundary */
    int published_lpf_on_after;
    int request_rate_hz; /* rtl_stream_get_request_rate_hz() while the stream runs */
} rtl_stream_test_live_request_result;

/* Run a stream at @p rate_hz (the analog monitor at its default width, or a DMR session when @p analog_stream is 0)
 * with @p post_downsample published as an I/Q replay sidecar would set it (@p rate_hz is then the demod rate after
 * that decimator, and the complex rate @p rate_hz x @p post_downsample), give it a designed channel plan, and ask
 * it while it runs for the analog profile (@p kind, @p width_hz): first through the check a decode-mode change makes
 * before it commits, then as a live request consumed at one demod-thread block boundary (made whatever the check
 * said), then as a retune profile for a target. */
int rtl_stream_test_analog_request_with_stream(int rate_hz, int analog_stream, int post_downsample, int kind,
                                               int width_hz, rtl_stream_test_live_request_result* out);

/* A live NFM request for @p width_hz checked against the rate a running stream published at @p rate_hz (a -fA session
 * at the unset default width, or a DMR session when @p analog_stream is 0), then consumed after a retune settled the
 * stream on @p landed_rate_hz: the request is queued, the rate chain is finalized on the landed rate as a retune does,
 * and one demod-thread block boundary consumes it. The *_before fields are read after the retune, just before that
 * boundary; the retune fields are unused. */
int rtl_stream_test_analog_request_across_rate_change(int rate_hz, int landed_rate_hz, int width_hz, int analog_stream,
                                                      rtl_stream_test_live_request_result* out);

/* What a decode-mode change to Analog does on a DMR session running at @p rate_hz, with a retune landing in between:
 * the NFM width @p width_hz is checked against the published rate before the decoder commits (check_rc), then a
 * retune settles the stream on @p landed_rate_hz and publishes it, and only then is the analog profile requested
 * (request_rc) and consumed at one demod-thread block boundary. The *_before fields are read after the retune, just
 * before the request; the retune fields are unused. */
int rtl_stream_test_analog_switch_request_after_rate_change(int rate_hz, int landed_rate_hz, int width_hz,
                                                            rtl_stream_test_live_request_result* out);

typedef struct rtl_stream_test_audio_reset_result {
    float deemph_avg;
    float dc_avg;
    float audio_lpf_state;
    float squelch_env;
    float am_carrier; /* the AM detector's carrier estimate once the retune finalized */
    int demod_is_am;  /* dsd_demod_am_active() once the retune finalized */
    int deemph_after; /* demod_state::deemph, likewise */
    int analog_kind;  /* demod_state::analog_demod, likewise */
    int channel_hist_cleared;
    int hb_hist_cleared;
    int resamp_hist_cleared;
    int post_decim_cleared; /* a replay's post-demod decimator back at its start (none allocated counts) */
    float deemph_a_before;
    float deemph_a_after;
    float audio_lpf_alpha_before;
    float audio_lpf_alpha_after;
    int channel_lpf_width_before;
    int channel_lpf_width_after;
    int channel_lpf_enable_after;
    int published_width_after;
    int published_lpf_on_after;
    int retune_refused;        /* 1 when the retune was refused for the monitor's analog width */
    int rate_out_after;        /* demod_state::rate_out once the retune finalized */
    uint32_t center_before;    /* the centre frequency the stream ran on before the retune */
    uint32_t retune_target_hz; /* the centre frequency the retune asked for */
    uint32_t center_after;     /* the centre frequency the retune finalized on */
} rtl_stream_test_audio_reset_result;

/* Seed an analog monitor at @p rate_before_hz (NFM width @p nfm_width_hz, 0 = default) with stale filter state, then
 * land a retune to the next channel that the device settled on @p rate_after_hz, the way the controller lands one: the
 * landing check that may refuse it (and put the capture back), then the rate-chain finalize (75 us de-emphasis, 3 kHz
 * audio LPF). No device is open, so a refusal restores the capture settings the stream keeps and programs nothing. */
int rtl_stream_test_audio_monitor_retune(int rate_before_hz, int rate_after_hz, int nfm_width_hz,
                                         rtl_stream_test_audio_reset_result* out);

/* rtl_stream_test_audio_monitor_retune() for an analog monitor of @p kind (dsd_analog_demod) at width @p width_hz
 * (0 = the kind's default), its AM carrier estimate seeded stale along with the rest. */
int rtl_stream_test_audio_monitor_retune_kind(int kind, int rate_before_hz, int rate_after_hz, int width_hz,
                                              rtl_stream_test_audio_reset_result* out);

typedef struct rtl_stream_test_kind_switch_result {
    rtl_stream_test_demod_fields fresh;    /* a fresh open of the options switched to */
    rtl_stream_test_demod_fields switched; /* the running monitor once the live switch was consumed */
    int request_rc;
    int deferred_until_consume; /* 1 when the queued request left the running kind alone until consumed */
    int published_rc;           /* rtl_stream_get_analog_profile() after the switch */
    int published_kind;
    int published_width_hz;
    uint32_t generation_before;
    uint32_t generation_after;
    size_t used_before;        /* output ring samples the old kind left queued */
    size_t used_while_pending; /* ... with the request queued, not yet consumed */
    size_t used_after;         /* ... once the switch was consumed */
} rtl_stream_test_kind_switch_result;

/* Open the analog monitor on @p from_opts at @p rate_hz, give it a running session's stale monitor audio, filter,
 * resampler, carrier-estimate and I/Q DC state and a queued output ring, queue a live request for @p to_opts's kind and
 * width (an FM <-> AM switch, or the same kind again), and consume it at one demod-thread block boundary; fresh is an
 * open of @p to_opts at the same rate. */
int rtl_stream_test_analog_kind_switch(const dsd_opts* from_opts, const dsd_opts* to_opts, int rate_hz,
                                       rtl_stream_test_kind_switch_result* out);

typedef struct rtl_stream_test_output_scale_result {
    int demod_is_am;      /* dsd_demod_am_active() on the open */
    int output_kind;      /* demod_state::output_kind on the open */
    int resampled;        /* 1 when the block went through the output resampler */
    float live_scale;     /* the output scale the FM monitor runs, live and in I/Q replay (1/pi) */
    int unscaled_samples; /* samples the ring took with no output scale (0) */
    int scaled_samples;   /* ... and with the live scale */
    float gain;           /* least-squares gain from the unscaled output to the scaled one */
} rtl_stream_test_output_scale_result;

/* Open @p opts at @p rate_hz (with @p forced_rate_out_hz > 0, on a device that settles on that demod rate instead) and
 * write one block of demodulated samples through the output block the demod thread writes
 * (demod_write_output_block()), once with no output scale and once with the scale the monitor runs: gain says what
 * that scale did to the audio the ring took (1 when the output is exempt). */
int rtl_stream_test_monitor_output_scale(const dsd_opts* opts, int rate_hz, int forced_rate_out_hz,
                                         rtl_stream_test_output_scale_result* out);

/* What else a stretch does: its carrier is unmodulated and 3.6 kHz off the centre; it starts at a gap in the input, whose
 * reset leaves the output alone; or it is a typed digital scan row's (4800 sym/s, 4 levels), its profile queued with the
 * stretch's settings, the monitor coming back after it. */
#define RTL_STREAM_TEST_TONE_OFF_CENTRE 0x1
#define RTL_STREAM_TEST_TONE_INPUT_GAP  0x2
#define RTL_STREAM_TEST_TONE_DIGITAL    0x4
/* The decoder asks for the FSK voice lane from this stretch on, which the monitor cannot run. */
#define RTL_STREAM_TEST_TONE_LANE       0x8

/* A stretch of rtl_stream_test_monitor_tone(): the analog kind the monitor runs (dsd_analog_demod) and how many
 * 10 ms blocks of the reference signal it demodulates. */
typedef struct rtl_stream_test_tone_segment {
    int kind;
    int blocks;
    const char* deemph; /* DSD_NEO_DEEMPH for the session from this stretch on, as the menu sets it; NULL leaves it */
    const char* lpf;    /* ... and DSD_NEO_AUDIO_LPF */
    int unread;         /* its last blocks stay in the output ring until the next stretch's first read */
    int flags;          /* RTL_STREAM_TEST_TONE_* */
} rtl_stream_test_tone_segment;

/* What one block put in the output ring, as the decoder reads it back. */
typedef struct rtl_stream_test_tone_block {
    int segment;          /* index of its segment */
    const float* samples; /* the monitor audio (valid during the sink call only) */
    int count;
    int rate_hz;       /* the output rate */
    int deemph_tau_us; /* the de-emphasis the monitor ran, 0 for none, and its coefficient */
    float deemph_a;
} rtl_stream_test_tone_block;

typedef struct rtl_stream_test_tone_result {
    int complex_rate_hz;
    int rate_out_hz; /* the rate the de-emphasis runs at, after the post-demod decimator */
    int output_rate_hz;
    int deemph_tau_us; /* the de-emphasis at the end, 0 for none */
    int blocks;        /* blocks handed to the sink */
} rtl_stream_test_tone_result;

/* Open @p opts at @p rate_hz (with @p forced_rate_out_hz > 0 on a device that settles on that rate instead; with
 * @p replay_post > 0 as an I/Q replay of a capture at @p rate_hz x @p replay_post that decimates by @p replay_post
 * after the demodulator), then run @p segments: the reference signal (1 kHz at 3 kHz deviation under FM, at 50% under
 * AM) as I/Q at the input rate through full_demod() and demod_write_output_block() into the output ring, each block
 * read back and handed to @p sink(block, @p ctx). The demod follows the audio settings before each block, as its thread
 * does. A segment of another kind than the last lands first as a live FM <-> AM request does. The de-emphasis is the
 * runtime config's (DSD_NEO_DEEMPH). The stream's state comes back afterwards.
 * Returns 0, or negative when the open failed or a stream or device is open. */
int rtl_stream_test_monitor_tone(const dsd_opts* opts, int rate_hz, int forced_rate_out_hz, uint32_t replay_post,
                                 const rtl_stream_test_tone_segment* segments, int count,
                                 void (*sink)(const rtl_stream_test_tone_block* block, void* ctx), void* ctx,
                                 rtl_stream_test_tone_result* out);

/* The session boundary a stream open and a stream stop both move (rtl_stream_advance_session_generation()), with no
 * stream: the session generation advances and the published de-emphasis gain goes back to 1.0. */
void rtl_stream_test_session_boundary(void);

/* The auto squelch's plumbing in the IO layer (issue #518 follow-up). Returns 0, or the number of the first check that
 * failed:
 *   1-4  the setting: AUTO with its margin (clamped) reaches demod_state with the level gate off, LEVEL puts the level
 *        back in force;
 *   5-7  the context the demod thread builds: the applied frequency, the tuner gain as applied, the bias tee and the
 *        channel rate;
 *   8-11 the output ring: a block's samples and flags go in at the same positions across the ring's wrap and come out
 *        together through the live and the replay reads; a block with no flags reads open, not the flags left from
 *        before; a read without flags takes the samples alone;
 *   12   the status the demod thread publishes;
 *   16   a replay or I/Q stream reader's resampler names the context while it resamples (issue #899). */
int rtl_stream_test_squelch_plumbing(void);

/* The device part of the auto squelch's floor context for input spec @p spec (NULL: none), as a stream open stores it
 * (issue #899 B12). */
uint32_t rtl_stream_test_squelch_device_hash(const char* spec);
/* The squelch floor's device key a stream opened with @p opts uses: the spec's, and an IF recording's IF settings. */
uint32_t rtl_stream_test_squelch_device_key(const dsd_opts* opts);

/* The I/Q capture's source_args for a local dongle at @p index whose verified serial is @p serial (NULL: not known). */
void rtl_stream_test_capture_rtl_usb_args(int index, const char* serial, char* out, size_t out_size);

/* Open @p opts at 48 kHz, leave @p preset_scale as the output scale an I/Q replay finds (0 in a process that never ran
 * a live stream, or what an earlier session set), and apply a replay capture's settings (1.536 Msps, base decimation
 * 32, 48 kHz demod rate) as a replay open does: @p out_scale receives the output scale the replay then runs. */
int rtl_stream_test_replay_output_scale(const dsd_opts* opts, float preset_scale, float* out_scale);

typedef struct rtl_stream_test_retune_profile_landing_result {
    int retune_refused;          /* 1 when the landing check refused the retune */
    int profile_refused;         /* 1 when the retune landed and refused its own profile, which the retune reports */
    int rate_out_after;          /* demod_state::rate_out once the retune finalized */
    int analog_family_after;     /* demod_state::analog_family, likewise */
    int monitor_after;           /* dsd_demod_analog_monitor_active(), likewise */
    int channel_lpf_width_after; /* demod_state::channel_lpf_width_hz, likewise */
} rtl_stream_test_retune_profile_landing_result;

/* As rtl_stream_test_audio_monitor_retune(), with the retune carrying a retune profile for its target that switches to
 * @p profile_family (dsd_rx_family), with NFM width @p profile_width_hz for the analog family. */
int rtl_stream_test_audio_monitor_retune_with_profile(int rate_before_hz, int rate_after_hz, int nfm_width_hz,
                                                      int profile_family, int profile_width_hz,
                                                      rtl_stream_test_retune_profile_landing_result* out);

typedef struct rtl_stream_test_retune_completion_result {
    int retune_refused;    /* 1 when the landing check refused the retune */
    uint32_t center_after; /* the centre frequency the retune finalized on */
    int completion_result; /* rtl_stream_tune_result the manual retune completes with */
} rtl_stream_test_retune_completion_result;

/* As rtl_stream_test_audio_monitor_retune(), for a manual retune to @p target_hz from a stream running on
 * @p running_center_hz (0: no centre applied yet), which the device reconfigured for: reports the result the controller
 * completes that retune with (controller_manual_retune_completion_result()). */
int rtl_stream_test_audio_monitor_retune_completion(int rate_before_hz, int rate_after_hz, int nfm_width_hz,
                                                    uint32_t running_center_hz, uint32_t target_hz,
                                                    rtl_stream_test_retune_completion_result* out);

typedef struct rtl_stream_test_rate_not_restored_result {
    int retune_refused;     /* 1 when the landing check refused the retune */
    int exit_requested;     /* dsd_exitflag_load() once the retune finalized */
    int input_failure_kind; /* dsd_input_failure kind reported by then */
} rtl_stream_test_rate_not_restored_result;

/* As rtl_stream_test_audio_monitor_retune() for an explicit width, with a device that does not return to the rate the
 * refused retune put back: the rate the device reports once the capture is restored is still @p rate_after_hz when
 * the rate chain finalizes. The exit request and input failure that reports are cleared before this returns. */
int rtl_stream_test_audio_monitor_rate_not_restored(int rate_before_hz, int rate_after_hz, int nfm_width_hz,
                                                    rtl_stream_test_rate_not_restored_result* out);

typedef struct rtl_stream_test_restore_failure_result {
    int retune_refused;              /* 1 when the landing check refused the retune */
    int program_calls;               /* times the refusal asked the device for the capture it ran */
    uint32_t program_freq_hz;        /* the capture frequency it asked for */
    uint32_t program_rate_hz;        /* the capture rate it asked for */
    uint32_t capture_freq_before_hz; /* the capture the stream ran before the retune */
    uint32_t capture_rate_before_hz;
    int rate_out_after;     /* demod rate once the retune finalized */
    int exit_requested;     /* dsd_exitflag_load() once the retune finalized */
    int input_failure_kind; /* dsd_input_failure kind reported by then */
    int input_failure_code; /* ... and its native code */
} rtl_stream_test_restore_failure_result;

/* As rtl_stream_test_audio_monitor_retune() for an explicit width the landed rate cannot realize, with the device the
 * refusal programs back standing in for a real one: it answers the capture frequency with @p frequency_rc and the
 * capture rate with @p rate_rc (0 = taken; the rate the device then reports is the one it was put back to). The exit
 * request and input failure a failure reports are cleared before this returns. */
int rtl_stream_test_audio_monitor_restore_failure(int rate_before_hz, int rate_after_hz, int nfm_width_hz,
                                                  int frequency_rc, int rate_rc,
                                                  rtl_stream_test_restore_failure_result* out);

typedef struct rtl_stream_test_retune_analog_result {
    int queued_rc;
    int taken;
    int profile_family;
    int profile_kind;
    int profile_width_hz;
    uint32_t profile_target_hz;
    int applied_family;
    int applied_kind;
    int applied_width_hz;
    int applied_output_kind;
    int applied_lpf_enable;
    int applied_cqpsk_enable;
    int applied_demod_is_fm;
    int other_target_left_alone;
} rtl_stream_test_retune_analog_result;

/* Queue an analog profile for @p target_hz on a digital stream, take it the way the controller does, finalize the
 * retune with it, and report what the profile carried and what the demodulator ended on. A second profile bound to a
 * different frequency must not apply. With @p with_cqpsk_symbol_profile a P25 CQPSK symbol profile is queued for the
 * same target first, the combined shape the retune-profile API documents. */
int rtl_stream_test_retune_analog_profile(uint32_t target_hz, int family, int kind, int width_hz,
                                          int with_cqpsk_symbol_profile, rtl_stream_test_retune_analog_result* out);

/* rtl_stream_test_retune_analog_profile() on a DMR stream opened at @p rate_hz. The profile is queued with no stream
 * running (checked only against the kind and range rules then) and the retune keeps that demod rate. */
int rtl_stream_test_retune_analog_profile_at_rate(uint32_t target_hz, int rate_hz, int family, int kind, int width_hz,
                                                  int with_cqpsk_symbol_profile,
                                                  rtl_stream_test_retune_analog_result* out);

/* A live request queued for the demod thread around a scan row's retune, and still unconsumed when the retune lands
 * (rtl_stream_test_retune_step::queued_live_request): queued before the row's retune profile is, or made on the
 * decoder's thread while the retune lands, once the controller has found the profile's family not superseded
 * (rtl_stream_retune_family_superseded()) and before it retires the requests older than that family. */
enum {
    RTL_STREAM_TEST_QUEUED_NONE = 0,
    RTL_STREAM_TEST_QUEUED_NFM_WIDTH = 1,    /* an NFM width command: the analog family at queued_live_width_hz */
    RTL_STREAM_TEST_QUEUED_SYMBOL_AFTER = 2, /* the same, then a C4FM symbol profile queued once the profile is */
    RTL_STREAM_TEST_QUEUED_NFM_WIDTH_AT_LANDING = 3, /* an NFM width command at queued_live_width_hz, while it lands */
    RTL_STREAM_TEST_QUEUED_DIGITAL_AT_LANDING = 4,   /* a scan leave to a digital session while it lands: the digital
                                                        family, then its C4FM symbol profile */
};

/* The symbol profile a retune step queues for its target before it attaches the family
 * (rtl_stream_test_retune_step::with_symbol_profile), as a digital row or target does. The explicit ones attach the
 * digital family with cqpsk_explicit set, as the engine does for a trunk-scan target whose CQPSK choice is its own
 * (issue #583): a P25 target with a modulation value, and every DMR or NXDN target. */
enum {
    RTL_STREAM_TEST_SYMBOL_NONE = 0,
    RTL_STREAM_TEST_SYMBOL_P25_CQPSK = 1, /* P25 on CQPSK: 4800 sym/s, the P25 CQPSK channel filter */
    RTL_STREAM_TEST_SYMBOL_DMR_FSK = 2,   /* DMR on the FSK discriminator: CQPSK off, 4800 sym/s, the 12.5 kHz filter */
    RTL_STREAM_TEST_SYMBOL_P25_CQPSK_EXPLICIT = 3, /* P25 on CQPSK, the target's own choice (modulation=cqpsk) */
    RTL_STREAM_TEST_SYMBOL_P25_C4FM_EXPLICIT = 4,  /* P25 on C4FM: CQPSK off, 4800 sym/s, the P25 C4FM channel filter,
                                                      the target's own choice (modulation=c4fm) */
    RTL_STREAM_TEST_SYMBOL_DMR_FSK_EXPLICIT = 5, /* DMR on the FSK discriminator, as a DMR trunk-scan target runs it */
    /* P25 whose profile leaves the CQPSK state to the stream (cqpsk_enable -1), with the P25 CQPSK channel filter. The
       engine names the state in every P25 request since issue #967; this covers the stream's handling of one that does
       not. The caller times it for CQPSK. */
    RTL_STREAM_TEST_SYMBOL_P25_CQPSK_UNSET = 6,
};

/* One scan row's retune (issue #526): the receive family its profile attaches, and the live family request a scanner
 * or a command makes around it. */
typedef struct rtl_stream_test_retune_step {
    int family; /* dsd_rx_family the retune profile attaches; -1 attaches none, as a digital-only session's retune */
    int kind;   /* analog demodulator (with the analog family) */
    int width_hz;
    int with_symbol_profile;    /* RTL_STREAM_TEST_SYMBOL_*: queued for the target before the family is attached */
    int live_family_before;     /* -1, or a live family request made before the profile is queued */
    int live_family_after_take; /* -1, or a live family request made once the controller has taken the profile */
    int queued_live_request;    /* RTL_STREAM_TEST_QUEUED_*: made with a pipeline running, so it waits in the queue */
    int queued_live_width_hz;
} rtl_stream_test_retune_step;

typedef struct rtl_stream_test_retune_landing {
    int queued_rc;           /* rtl_stream_prepare_retune_analog_profile_for_target() */
    int taken;               /* the controller took a profile for the step's target */
    int applied_family;      /* demod_state::analog_family once the retune finalized */
    int applied_width_hz;    /* demod_state::channel_lpf_width_hz then */
    int applied_output_kind; /* demod_state::output_kind then */
    int applied_cqpsk_enable;
    int applied_channel_profile; /* demod_state::channel_lpf_profile then */
    int applied_output_rate;     /* the output rate then */
    int applied_ted_sps;         /* demod_state::ted_sps then */
    /* With a symbol profile: rtl_stream_output_rate_for_family() for the digital family, asked before the retune landed
       with the CQPSK state the decoder times the target for and whether it is the target's own, as the decoder asks. */
    int predicted_output_rate;
    /* With a queued_live_request: the same once the demod thread reached its next block boundary after the retune,
       and what became of the queued request (rtl_stream_receive_request_outcome()). */
    int boundary_family;
    int boundary_width_hz;
    int boundary_output_kind;
    int boundary_symbol_rate_hz;
    int queued_request_outcome;
} rtl_stream_test_retune_landing;

/* Land @p count scan-row retunes one after another on a DMR stream opened at 48 kHz, each on its own channel, the way
 * the controller does (queue the profile, take it, finalize the retune with it), and report what the demodulator ended
 * on after each. With no stream running a live family request switches nothing itself; it only stands, as it does on
 * the demod thread, for a newer request than the profile queued before it. A queued_live_request is made with a
 * pipeline running instead, so it waits for the demod thread, which reaches a block boundary once the retune landed. */
int rtl_stream_test_retune_profile_sequence(const rtl_stream_test_retune_step* steps, size_t count,
                                            rtl_stream_test_retune_landing* out);

/* rtl_stream_test_retune_profile_sequence() with the device settled on @p forced_rate_out_hz (0: none) from the open,
 * where the FSK discriminator is resampled to 48 kHz and CQPSK is not (issue #583). */
int rtl_stream_test_retune_profile_sequence_at_rate(const rtl_stream_test_retune_step* steps, size_t count,
                                                    int forced_rate_out_hz, rtl_stream_test_retune_landing* out);

/* rtl_stream_test_retune_profile_sequence_at_rate(), with each step whose bit is set in @p external_steps (bit i for
 * step i, at most 32 steps) landed as an external backend's retune is (issue #583: a rigctl peer that tuned an RTL
 * input): its queued profile applied from the decoder's thread with the pipeline running, through
 * rtl_stream_apply_pending_retune_profile_for_target(), with no controller retune and no finalize. Such a step makes no
 * live_family_after_take request, and its taken says the landing took the profile queued for its target. */
int rtl_stream_test_retune_profile_sequence_external(const rtl_stream_test_retune_step* steps, size_t count,
                                                     int forced_rate_out_hz, uint32_t external_steps,
                                                     rtl_stream_test_retune_landing* out);

/* rtl_stream_test_retune_profile_sequence_external() on a DMR stream opened under digital_resample
 * @p digital_resample_mode (a DSD_DIGITAL_RESAMPLE_* value; the others run AUTO), issue #806. */
int rtl_stream_test_retune_profile_sequence_mode(const rtl_stream_test_retune_step* steps, size_t count,
                                                 int forced_rate_out_hz, int digital_resample_mode,
                                                 uint32_t external_steps, rtl_stream_test_retune_landing* out);

/* External backends' retunes landing NFM profiles on a running monitor (issue #572), each over stale filter state. */
typedef struct rtl_stream_test_external_landing_filter_result {
    int first_taken;                 /* 1 when the first landing (16 kHz on frequency A) took its profile */
    int new_freq_width_taken;        /* frequency B, 12.5 kHz */
    int new_freq_width_cleared;      /* 1 when that landing started the half-band and channel filters over */
    int new_freq_same_width_taken;   /* frequency C, 12.5 kHz again */
    int new_freq_same_width_cleared; /* likewise */
    int same_freq_width_taken;       /* frequency C again, 16 kHz */
    int same_freq_width_kept;    /* 1 when that landing left every filter history and pending count as it found them */
    int same_freq_width_after;   /* demod_state::channel_lpf_width_hz after it */
    int same_freq_plan_dropped;  /* 1 when it dropped the channel plan, so the next block designs 16 kHz */
    int retuned_between_taken;   /* frequency C once more, after a controller retune to X since C's last landing */
    int retuned_between_cleared; /* 1 when that landing started the filters over: they hold X's samples */
    int profileless_taken;       /* frequency D with no profile queued: 0, since there is nothing to take */
    int after_profileless_taken; /* frequency D again, with a profile queued */
    int after_profileless_cleared;      /* 1 when that landing started the filters over */
    int reopened_taken;                 /* frequency D once more, after the stream opened again */
    int reopened_cleared;               /* 1 when that landing started the filters over */
    int profileless_away_taken;         /* frequency C with no profile queued, after D's landing: 0 */
    int back_after_profileless_taken;   /* frequency D again, with a profile queued */
    int back_after_profileless_cleared; /* 1 when that landing started the filters over: they hold C's samples */
    int new_freq_flushed;               /* 1 when the landing on B flushed the output (its generation moved) */
    int same_freq_flushed;              /* 1 when the width-only landing on C flushed it: 0, it is seamless */
    int profileless_away_flushed;       /* 1 when the profile-less landing away to C flushed it */
    int profileless_repeat_taken;       /* frequency C again with no profile queued, right after that landing: 0 */
    int profileless_repeat_flushed;     /* 1 when that repeat flushed the output: 0, the peer is still on C */
    int moved_back_flushed; /* 1 when C once more, after another leg moved the peer away with no landing, flushed it */
} rtl_stream_test_external_landing_filter_result;

/* Open the NFM monitor at 48 kHz, 16 kHz wide, and land NFM retune profiles as an external backend's retunes do
 * (rtl_stream_apply_pending_retune_profile_for_target(), with no controller retune and no finalize): on frequency A,
 * then each over seeded stale filter state, on B with a new width, on C with the width B left, and on C again with
 * only a new width. Then, each over seeded stale filter state again: C once more after a controller retune to X, D
 * after a landing on D that had no profile to take, D once more after the stream opened again, and D after a landing
 * on C that had no profile to take (D, then C with no profile, C again with no profile, C once more after another leg
 * moved the stand-in peer away with no landing, then D). */
int rtl_stream_test_external_landing_filter_state(rtl_stream_test_external_landing_filter_result* out);

/* The receiver's closed starts (issue #899): what the receiver runs after each landing, family request and write. */
typedef struct rtl_stream_test_channel_gate_result {
    /* An NFM retune marked a new channel, from an open the decoder wrote Off for: */
    int outstanding_open; /* 1 when the channel left kept its gate (Off) while the retune was outstanding */
    int landing_closed;   /* 1 when the controller's landing started the new channel closed */
    int landing_reported; /* 1 when rtl_stream_gate_closed_start() said so */
    int write_opened;     /* 1 when the decoder's write (noise +10) opened it */
    int write_mode;
    int write_margin;
    int superseded_closed;      /* a marked landing whose profile a live family request superseded: closed */
    int cleared_kept;           /* a profile cleared before the controller took it: gate unchanged */
    int refused;                /* 1 when a 200 kHz NFM landing's finalize reported the refusal */
    int refused_closed;         /* ... which started closed all the same: the tuner moved */
    int mark_only_closed;       /* the controller's landing of a profile for the mark alone: closed */
    int mark_only_symbols_kept; /* ... with the symbol rate and TED as it found them */
    int unmarked_kept;          /* a retune nobody marked: the gate (noise +10) unchanged */
    int external_closed;        /* an external backend's marked landing: closed */
    int mark_only_external_closed;
    int mark_only_family_kept;  /* ... and the family as it found it */
    int mark_only_request_kept; /* ... and a live analog request queued before it */
    /* Live family requests, from a digital open the decoder wrote -40 dB on: */
    int family_switched;            /* 1 when the block boundary switched to the analog family */
    int family_closed;              /* ... and started closed */
    int width_kept;                 /* a width change on the same kind: not closed, the gate written (noise +10) kept */
    int kind_closed;                /* a switch to AM: closed */
    int digital_switched;           /* a request back to the digital family: switched */
    int digital_runs_digital;       /* ... running the digital gate (-40 dB), not the analog one (noise +10) */
    int digital_write_runs_digital; /* a write on the digital family runs its digital gate */
    int hunt_runs_digital;          /* an unmarked retune landing the digital family from an analog channel: -40 dB */
    int refused_kept;               /* an analog request refused as it is asked for: not closed, gate kept */
    int retired_closed;             /* a marked retune that retired a queued analog request: closed */
    int retired_kept;               /* ... and the symbol-only request after the write keeps the gate written */
    int open_counts_reset;          /* an open starts the closed-start count and duration over */
    int open_closed;                /* an analog stream open: closed */
    int open_opened;                /* ... the decoder's write opens it */
    int open_counted;               /* ... counted as one closed start */
    int resolved_open_runs; /* a start the decoder resolved noise +10 for: runs it, no closed start, status says so */
    int resolved_open_once; /* ... and a start with none resolved starts closed, status says so */
    /* A typed digital -Y row on an -fA session (its symbol profile, no digital family), landed marked from an analog
       channel written noise +10 with Off for the digital family: */
    int typed_landing_off_monitor;  /* 1 when it kept the analog family flag but left the monitor, as by design */
    int typed_landing_open;         /* ... and did not start closed: the row's samples before its commit pass */
    int typed_landing_runs_digital; /* ... under the digital gate (Off), not the analog one (noise +10) */
    int typed_pause_monitor;        /* the scan paused in place there: its FM request put the monitor back */
    int typed_pause_closed;         /* ... a new analog channel, closed */
    int typed_pause_reported;       /* ... and reported */
    /* Where the closed start's samples are counted: */
    int in_flight_counted;        /* a block that took the closed gate, finished after the opening write: counted */
    int monitor_unjudged_counted; /* an open monitor block with no dynamic squelch: counted unjudged */
    int encoder_uncounted;        /* the M17 encoder's monitor block: no landing telemetry */
    int am_closed_counted;        /* an AM channel's closed start: its blocks before a delayed write counted closed */
    int am_unjudged_counted;      /* ... and its open blocks under Off counted unjudged */
    /* The same AM channel with its output resampler on (48 -> 24 kHz), counted in output samples: */
    int am_resampled_closed_produced;  /* output samples two closed blocks of 48 produced (24 each, not 48) */
    int am_resampled_closed_counted;   /* 1 when the closed count grew by exactly those */
    int am_resampled_unjudged_counted; /* 1 when an open block's produced samples, under Off, were counted unjudged */
    /* The status a produced block publishes: an NFM channel under noise +10, then a marked landing's closed start: */
    int running_status_active; /* 1 when a block on the open channel published a dynamic squelch running */
    int closed_block_flagged; /* 1 when the block produced on the closed start was muted, every sample flagged closed */
    int closed_status_inactive; /* ... and published no dynamic squelch (inactive, not noise, gate open) */
    /* The public squelch setters, on an NFM channel the decoder wrote noise +10 for: */
    int public_level_then_write;   /* the level setter's Off runs, and the decoder's noise +10 write after it runs */
    int public_setting_then_write; /* the same through the whole-setting setter */
    int public_ends_closed;        /* on a marked landing's closed start, the setter ends it, counted, as a write */
    /* Digital rows, on the digital family: one with its own -40 dB (the session's Off), then the next: */
    int digital_row_runs_own;         /* 1 when the decoder's write for the row runs its -40 dB */
    int digital_landing_runs_session; /* the next row's marked landing runs the session's Off, not the row's -40 dB */
    int digital_grant_kept;           /* an unmarked retune (a grant) keeps the running -40 dB */
    int digital_repush_locks;         /* gate locks over 50 symbol requests on the digital family: 0 */
    int digital_repush_kept;          /* ... which keep the running -40 dB */
    int digital_poll_running_reads;   /* loads of the squelch gate word over 50 status polls (the telemetry's): 0 */
    int digital_getter_running_reads; /* ... and over one rtl_stream_get_squelch_running() after them: 1 */
    /* A direct CQPSK toggle on the NFM monitor written noise +10 (-40 dB for the digital family, Off the session's): */
    int cqpsk_toggle_off_monitor;        /* 1 when the toggle took the front end off the monitor */
    int cqpsk_toggle_runs_session;       /* ... and the receiver runs the session's Off from it, not noise +10 */
    int cqpsk_toggle_write_runs_digital; /* a digital symbol request, then the decoder's write: the digital -40 dB */
} rtl_stream_test_channel_gate_result;

/* Open the NFM monitor (or the digital family) at 48 kHz and land retunes and family requests, as the controller, an
 * external backend and the demod thread do, reporting what the receiver runs after each (issue #899). */
int rtl_stream_test_channel_gate(rtl_stream_test_channel_gate_result* out);

/* A typed digital row's receive profile as it reaches the receiver: by a marked retune landing, or by a live symbol
   request (@p by_request). */
typedef struct rtl_stream_test_typed_row_profile {
    int cqpsk; /* 1 for rf_mod 1 (CQPSK), else 0 */
    int symbol_rate_hz;
    int levels;
    int channel_profile; /* DSD_CH_LPF_PROFILE_* as dsd_rtl_channel_profile_for() gives it */
    int by_request;
} rtl_stream_test_typed_row_profile;

/* What the receiver ran for it on an -fA session under noise +10 (Off for the digital family), issue #899. */
typedef struct rtl_stream_test_typed_row_gate_result {
    int family_kept;           /* 1 when the analog family flag stayed (no family switch, by design) */
    int off_monitor;           /* 1 when the front end is off the analog monitor and runs no dynamic squelch */
    int landing_open;          /* 1 when it did not start closed */
    int runs_digital;          /* 1 when it runs the digital gate (Off), not the analog one (noise +10) */
    int published_off_monitor; /* 1 when the published analog profile says no monitor */
    int refresh_kept;          /* 1 when a demod rate change's analog channel refresh left the row's profile */
    int pause_monitor;         /* the row paused in place: 1 when its FM request put the monitor back */
    int pause_closed;          /* ... as a new analog channel, closed and reported */
} rtl_stream_test_typed_row_gate_result;

/* Open the NFM monitor at 48 kHz, put @p profile in place as a typed digital row's, then pause in place. */
int rtl_stream_test_typed_row_gate(const rtl_stream_test_typed_row_profile* profile,
                                   rtl_stream_test_typed_row_gate_result* out);

/* A typed digital row's in-place pause against a stale frame-sync hunt request (issue #899, round 8). */
typedef struct rtl_stream_test_pause_hunt_result {
    int row_off_monitor; /* 1 when the typed DMR row's landing left the monitor, as by design */
    int monitor;         /* 1 when the pause's FM request put the monitor back, the hunt's request landing nothing */
    int closed;          /* ... as a new analog channel, closed and reported */
    int analog_gate;     /* ... and the decoder's write then runs the analog gate (noise +10) */
} rtl_stream_test_pause_hunt_result;

/* Pause the row in place with its FM request and a hunt's symbol request in @p order (0..3, see the hook). */
int rtl_stream_test_pause_against_hunt(int order, rtl_stream_test_pause_hunt_result* out);

/* The decoder's gate writes against landings on another thread (issue #899, round 8). */
typedef struct rtl_stream_test_gate_write_race_result {
    int landings; /* retunes the landing thread landed, alternating analog (marked) and digital */
    int writes; /* gate writes the decoder's thread made meanwhile: one in each round, met with that round's landing */
    int final_open; /* 1 when the write after the last (analog) landing opened it under noise +10 */
} rtl_stream_test_gate_write_race_result;

/* Land @p rounds retunes on one thread, alternating a marked NFM landing and an unmarked landing of the digital family
 * (each changes the demodulator's family), as the controller does, while this thread writes the gate (noise +10, Off
 * for the digital family) once per round, the two threads meeting at each round before its write and its landing (the
 * landing's profile taken before the meeting, the writer's turn first); then one more write. Run under TSan, the writes
 * must read nothing the landings change outside the gate's lock. */
int rtl_stream_test_gate_write_during_landings(int rounds, rtl_stream_test_gate_write_race_result* out);

/* An rtl_tcp reader holding half a slice from the channel left (two bytes of four) receives a whole slice from the one
 * landed on, with (@p discard) or without rtl_device_discard_staged_input() between, as an external retune's flush calls
 * it. @p out_old_bytes_reached_ring is 1 when the ring took anything but the new slice alone. Returns 0 when it ran. */
int rtl_device_test_tcp_staged_slice_across_discard(int discard, int* out_old_bytes_reached_ring);
/* A bare rtl_tcp stand-in device (no connection, no reader) to stand as the stream's open device, whose reader's
 * pending restart (tcp_restart_pending) rtl_device_test_tcp_take_restart_pending() reads and clears. */
/* The rtl_tcp reader's real chunk path (one 4-byte slice of the channel left) is held right after its restart check
 * while an external flush (rtl_device_discard_staged_input(), on a thread of its own) posts its request, then the
 * stream's purge runs where the flush lets it: @p out_flush_returned_mid_chunk is 1 when the flush returned while the
 * chunk was held (it must wait, unless @p expire shortens its wait so it runs out), @p out_ring_floats what the ring
 * holds after the purge (0: none of the chunk survived), @p out_poison_cleared 1 when the chunk's end cleared a
 * poison the expired wait set. Returns 0 when it ran. */
int rtl_device_test_tcp_reader_chunk_race(int expire, int* out_flush_returned_mid_chunk, int* out_ring_floats,
                                          int* out_poison_cleared);
/* The reader's chunk (four bytes behind the I byte it held) with (@p restart) or without a retune of the device's own
 * pending (RTL_TCP_RESTART_STAGED): what the ring took, the first byte the reader staged (-1: none) and the held count
 * after. With the restart the held I and its Q go, so the next pair starts on an I. */
int rtl_device_test_tcp_staged_restart_held_pair(int restart, int* out_ring_floats, int* out_pending_first,
                                                 int* out_held);
struct rtl_device* rtl_device_test_tcp_staging_device(void);
int rtl_device_test_tcp_take_restart_pending(struct rtl_device* dev);
void rtl_device_test_tcp_staging_device_free(struct rtl_device* dev);

/* One external backend's landing with no profile queued (a rigctl peer's DMR or NXDN voice-channel tune) while the
 * demod thread runs a block that writes its output. */
typedef struct rtl_stream_test_external_profileless_phase {
    int landing_waited;       /* 1 when the landing raised the gate's flag and waited while the block ran */
    int done_during_block;    /* 1 when the landing finished while the block still ran */
    int flushed_during_block; /* 1 when the output's generation moved before the block ended */
    int block_output_left;    /* samples of the block's output the ring held once the landing finished */
    int flushed;              /* 1 when the landing flushed the output */
    int input_purged;         /* 1 when the landing asked for the input ring's purge */
    int staged_discarded;     /* 1 when it asked the open rtl_tcp device's reader to drop its staged slice */
    int filters_cleared;      /* 1 when it started the channel filter over (its pending samples were seeded stale) */
    int discriminator_reset;  /* 1 when the discriminator's previous I/Q sample went (seeded valid) */
    int resampler_reset;      /* 1 when the output resampler started over (its phase was seeded) */
    int cqpsk_history_reset;  /* 1 when the CQPSK differential decoder's previous symbol went (seeded off 1+0j) */
    int voice_lane_reset;     /* 1 when the FSK voice lane's de-emphasis started from silence (seeded) */
    int gardner_reset;        /* 1 when the CQPSK Gardner delay line started over (seeded; cleared on CQPSK only) */
    int band_edge_reset;      /* 1 when the band-edge FLL's delay line started over (seeded) */
} rtl_stream_test_external_profileless_phase;

typedef struct rtl_stream_test_external_profileless_block_result {
    rtl_stream_test_external_profileless_phase moved;  /* on a frequency the output does not hold, the peer moved */
    rtl_stream_test_external_profileless_phase repeat; /* then the same frequency again, the peer still there */
    rtl_stream_test_external_profileless_phase cqpsk_moved;  /* as moved, on the CQPSK chain, another frequency */
    rtl_stream_test_external_profileless_phase cqpsk_repeat; /* then that frequency again */
    int gate_open_after; /* 1 when the gate was open again once both landings finished */
} rtl_stream_test_external_profileless_block_result;

/* Stand in for the demod thread inside a block (demod_enter_processing_block()) on a DMR stream, start the landing
 * (rtl_stream_apply_pending_retune_profile_for_target(), on a thread of its own standing for the decoder's), wait
 * (bounded) until it finished or raised the gate, then write the block's output into the ring and end the block: once
 * on a frequency the output does not hold with the peer moved, then once more on that frequency with the peer still
 * there. */
int rtl_stream_test_external_profileless_landing_against_block(rtl_stream_test_external_profileless_block_result* out);

/* An external backend's retune landing against a controller reconfiguration on another thread (issue #583). */
typedef struct rtl_stream_test_external_landing_race_result {
    /* The controller holds its reconfigure gate (controller_enter_reconfigure_gate()) when the landing starts. */
    int landing_taken;             /* 1 when the landing took the profile queued for its target */
    int landing_waited;            /* 1 when the landing was seen waiting for the gate while the controller held it */
    int landed_during_reconfigure; /* 1 when the landing's receive part ran before the reconfiguration ended */
    int held_output_kind;          /* demod_state::output_kind once both finished */
    int held_output_rate;          /* the output rate then */
    /* The landing holds the gate, stopped inside it, when a controller reconfiguration starts on another thread. */
    int arriving_taken;
    int reconfigure_waited;         /* 1 when the reconfiguration was seen waiting for the gate the landing held */
    int reconfigure_during_landing; /* 1 when the reconfiguration entered the gate before the landing left it */
    int gate_held_through_landing;  /* 1 when the gate was still closed once the reconfiguration had tried to enter */
    int arriving_output_kind;
    int arriving_output_rate;
    int gate_open_after; /* 1 when the gate was open again once every thread finished */
} rtl_stream_test_external_landing_race_result;

/* Open DMR at 48 kHz on a device forced to 78,125 Hz and land two digital-family retunes as an external backend does
 * (rtl_stream_apply_pending_retune_profile_for_target(), on a thread of its own standing for the decoder's): an
 * explicit P25 CQPSK target's while the test thread holds the controller's reconfigure gate, then an explicit DMR
 * target's, stopped inside the gate while a controller reconfiguration starts on a third thread. Each wait is bounded,
 * so a landing or reconfiguration that never waits reports so instead of hanging the suite. */
int rtl_stream_test_external_landing_against_reconfigure(rtl_stream_test_external_landing_race_result* out);

/* What rtl_stream_family_landing_after_pending() answers at each point (issue #583). */
typedef struct rtl_stream_test_family_landing_after_pending_result {
    int digital_only;        /* a digital stream with nothing queued or in flight */
    int width_queued;        /* an NFM width request queued on that stream, not yet taken by the demod thread */
    int width_queued_public; /* the public query then, which reads no controller with none running */
    int width_retiring;      /* a digital-family retune queued after it, taken by the controller */
    int width_retired;       /* ... once that retune has landed and retired the request */
    int width_outcome;       /* the request's outcome then (rtl_stream_receive_request_outcome()) */
    /* A digital-family retune on the digital stream, with no analog work anywhere. */
    int digital_queued;            /* queued on the controller */
    int digital_taken;             /* ... taken by it, in flight */
    int digital_landed_on_digital; /* ... landed */
    int digital_superseded_queued; /* one queued, then a live digital family request made after the attach */
    int digital_superseded_taken;  /* one taken, then a live digital family request made after the take */
    int digital_stale_queued;      /* a digital-family profile left queued for a target a coalesced retune moved from */
    int analog_queued;             /* an analog retune queued on the controller */
    int analog_taken;              /* ... taken by it, in flight */
    int analog_landed;             /* ... landed: the stream publishes the analog family */
    int digital_landed;            /* a digital-family retune landed after it */
    int analog_live;               /* the stream on the analog family again, nothing outstanding */
    int analog_live_public;        /* the public query then, with no stream running: the published family it keeps */
    int digital_in_flight;         /* a digital-family retune taken while the stream runs the analog family */
    int digital_left_analog;       /* ... once it has landed */
    int superseded_taken;          /* an analog retune taken, then a live digital family request made after the take */
    int superseded_landed;         /* ... once it has landed, neither its family nor its profile applied */
    /* Two retunes outstanding at once on a digital stream: one taken (in flight), one queued behind it. A plain retune
     * carries no family. */
    int analog_in_flight_digital_queued;  /* an analog retune in flight, a digital-family one queued */
    int digital_in_flight_analog_queued;  /* a digital-family retune in flight, an analog one queued */
    int digital_in_flight_digital_queued; /* a digital-family retune in flight, another queued */
    int digital_in_flight_plain_queued;   /* a digital-family retune in flight, a plain one queued */
    int plain_in_flight_digital_queued;   /* a plain retune in flight, a digital-family one queued */
    int analog_in_flight_plain_queued;    /* an analog retune in flight, a plain one queued */
    int stale_queued;  /* an analog profile left queued for a target a coalesced retune moved away from */
    int landed_family; /* demod_state::analog_family once the last retune landed */
} rtl_stream_test_family_landing_after_pending_result;

/* Drive rtl_stream_family_landing_after_pending() on a DMR stream opened at 48 kHz, with a stand-in controller whose
 * retunes are queued, taken and landed the way the controller thread does (without a device), and the real request
 * queue, whose requests wait for the demod thread as with a pipeline running. */
int rtl_stream_test_family_landing_after_pending(rtl_stream_test_family_landing_after_pending_result* out);

/* When a live republish's digital family request lands against a retune that carries the digital family, already
 * attached and taken by the controller when the republish is made (rtl_stream_test_live_digital_landing(), issue
 * #583). */
enum {
    RTL_STREAM_TEST_LANDING_ALONE = 0,            /* no retune outstanding */
    RTL_STREAM_TEST_LANDING_BEFORE_RETUNE = 1,    /* taken by the demod thread before the retune lands */
    RTL_STREAM_TEST_LANDING_AFTER_SUPERSEDED = 2, /* taken once the retune, superseded by it, has landed */
    RTL_STREAM_TEST_LANDING_AFTER_RETUNE = 3,     /* requested once the retune has landed, not superseded */
    RTL_STREAM_TEST_LANDING_REPLACED = 4, /* a plain digital family request and its profile queued after it, before the
                                             demod thread took either */
};

/* One live republish of a P25 target on a stream already on the digital family. */
typedef struct rtl_stream_test_live_landing_case {
    int forced_rate_out_hz; /* the demod rate the device settled on (0: none forced) */
    int from_cqpsk;     /* the stream runs CQPSK (a P25 target's own), else the FSK discriminator (a DMR target's) */
    int request_cqpsk;  /* the CQPSK state the republish's symbol profile asks for (the decoder's rf_mod == 1) */
    int marked;         /* rtl_stream_request_digital_family_landing(), else rtl_stream_request_analog_profile() */
    int cqpsk_explicit; /* what the marked request says of the profile's CQPSK state */
    int order;          /* RTL_STREAM_TEST_LANDING_* */
} rtl_stream_test_live_landing_case;

typedef struct rtl_stream_test_live_landing_result {
    /* rtl_stream_output_rate_for_family() for the digital family, asked before the republish with the CQPSK state its
       profile asks for and cqpsk_explicit, as the decoder asks it; the profile's TED is timed for it. */
    int predicted_output_rate;
    int outstanding_queued;  /* rtl_stream_family_landing_after_pending() with the republish queued */
    int outstanding_after;   /* ... once the republish and the retune have both landed */
    int retune_output_kind;  /* demod_state::output_kind right after the retune landed (the AFTER orders) */
    int retune_output_rate;  /* the output rate then */
    int output_kind;         /* demod_state::output_kind once everything landed */
    int cqpsk_enable;        /* demod_state::cqpsk_enable then */
    int channel_profile;     /* demod_state::channel_lpf_profile then */
    int output_rate;         /* the output rate then */
    int ted_sps;             /* demod_state::ted_sps then */
    int analog_family;       /* demod_state::analog_family then */
    int family_switch_noted; /* the stream recorded a switch to the digital family (RtlSdrInternals::rx_family_switch) */
    int request_outcome;     /* rtl_stream_receive_request_outcome() of the republish's family request */
} rtl_stream_test_live_landing_result;

/* On a DMR stream opened at 48 kHz with the device settled on the case's forced rate, put the front end on CQPSK or the
 * FSK discriminator with a retune that carries no family, then queue a live republish as the decoder makes it (the
 * digital family request, then a P25 symbol profile at 4800 sym/s with the filter of the CQPSK state it asks for and a
 * TED timed for the predicted rate) and let the demod thread take it at a block boundary, in the case's order against a
 * P25 retune that carries the digital family and leaves the CQPSK state to the stream. Retunes are queued, taken and
 * landed on a stand-in controller the way the controller thread does it, without a device. */
int rtl_stream_test_live_digital_landing(const rtl_stream_test_live_landing_case* c,
                                         rtl_stream_test_live_landing_result* out);

typedef struct rtl_stream_test_replay_state {
    int replay_input_eof;
    int replay_input_drained;
    int replay_demod_drained;
    int replay_output_drained;
    int replay_forced_stop;
    int replay_reader_exited;
    int should_exit;
    uint64_t replay_last_submit_gen;
    uint64_t replay_last_submit_gen_at_eof;
    uint64_t replay_last_consume_gen;
    size_t input_ring_used;
    size_t output_ring_used;
    uint32_t replay_event_retune_count;
    uint32_t replay_event_mute_count;
    uint32_t replay_event_reset_count;
    uint32_t replay_event_last_frequency_hz;
    uint64_t replay_event_last_mute_bytes;
    int replay_event_last_reset_reason;
    uint64_t replay_event_last_reset_purge_requests;  /* input purge requests the last RESET's finalize made (1) */
    uint32_t replay_event_reset_purge_mismatch_count; /* RESETs whose finalize made any other number (none) */
    uint32_t replay_loop_restart_count;
    uint32_t replay_loop_restart_last_frequency_hz;
    int replay_loop_restart_step_l; /* the I/Q rate step the last rewind put back (issue #806), 0/0 for none */
    int replay_loop_restart_step_m;
    uint64_t replay_out_written;      /* output batches the demod published, the virtual block 0 included */
    uint64_t replay_out_acked;        /* ... that the decoder acknowledged */
    uint64_t replay_output_truncated; /* output samples a replay block could not publish (none should be) */
    uint32_t dongle_rate_hz;          /* the rate the chain runs from: a resampled replay's DSP input rate (#701) */
    uint64_t input_gap_reset_count;   /* demod resets at producer gaps in the input (issue #806 X12), process-wide */
    /* The reader's resampler the demodulator's squelches model (demod_state::iq_reader, issue #899): its source and DSP
       input rates (0 and 0 with none), and whether its squelch model is built. */
    int reader_in_hz;
    int reader_out_hz;
    int reader_model;
} rtl_stream_test_replay_state;

int dsd_rtl_stream_test_get_replay_state(rtl_stream_test_replay_state* out_state);
int rtl_stream_test_steady_state_watermark_enabled(const char* audio_in_dev);

/* The three boundaries a live stream's samples cross, counted for a test that paces a live source as the replay's
 * decoder pacing paces a replay (issue #806): it feeds a transfer once the demod and the decoder are done with the one
 * before it, so each transfer is one demod block and the decoder reads its output before the next block starts, as in
 * a replay of the capture. Counts run from process start. */
typedef struct {
    uint64_t input_produced;         /* floats the producer committed to the input ring */
    uint64_t demod_idle_consumed;    /* floats the demod had released when it last came back for input (boundary 1) */
    uint64_t published;              /* output samples live blocks wrote to the output ring (boundary 2) */
    uint64_t decoder_idle_published; /* published as of a read that then found the output ring empty (boundary 3) */
    uint64_t blocks;                 /* live input blocks the demod took */
    uint64_t producer_drops;         /* the input ring's producer_drops */
} rtl_stream_test_live_sequence;

void rtl_stream_test_get_live_sequence(rtl_stream_test_live_sequence* out);

/* The chain the running stream's demod runs (issue #806): its half-band passes, its I/Q rate step's plan key (on, L, M,
 * the exact half-band output it takes in, its target and edges: dsd_live_iq_step_plan), the complex rate after them and
 * the capture rate the capture-domain consumers (the wideband spectrum, the signal search, the capture writer) see.
 * The step fields are 0 when it does not run. Returns -1 with no stream. Read it while the demod waits for input. */
typedef struct {
    int64_t step_hb_out_num; /* hb_out = step_hb_out_num / 2^step_hb_out_shift Hz */
    unsigned step_hb_out_shift;
    int passes;
    int step_enabled;
    int step_l;
    int step_m;
    int step_target_hz;
    int step_protect_hz;
    int step_stop_hz;
    int complex_rate_hz;
    uint32_t capture_rate_hz;
    int forced;
    int fs4_rotation; /* the stream shifts the capture by Fs/4 and rotates it back (capture_fs4_shift_active()) */
} rtl_stream_test_running_chain;

int rtl_stream_test_get_running_chain(rtl_stream_test_running_chain* out);

/* Points of the I/Q replay pipeline a test can stop at (issue #572). Each is reported to the hook that
 * rtl_stream_test_set_replay_stage_hook() installs, on the thread named, with the count the stage names (0 where it
 * names none). The reporting thread holds no stream lock, so a hook may wait there for another thread to reach its own
 * stage. */
enum {
    RTL_STREAM_TEST_REPLAY_DEMOD_AFTER_RESERVE = 1,       /* demod: took an input block (count: floats) */
    RTL_STREAM_TEST_REPLAY_DEMOD_BEFORE_OUTPUT_WRITE = 2, /* demod: about to publish the block's output */
    RTL_STREAM_TEST_REPLAY_DEMOD_AFTER_OUTPUT_WRITE = 3,  /* demod: published it (count: samples written) */
    RTL_STREAM_TEST_REPLAY_DEMOD_DRAIN_DECISION = 4,      /* demod: about to decide whether the input is drained */
    RTL_STREAM_TEST_REPLAY_READER_DRAIN_DECISION = 5,     /* replay reader: input ring empty at EOF, about to decide */
    RTL_STREAM_TEST_REPLAY_DECODER_OUTPUT_FOUND = 6,      /* decoder: saw output queued, before it copies any */
    RTL_STREAM_TEST_REPLAY_DECODER_OUTPUT_EMPTY = 7,      /* decoder: found nothing to copy, before its end check */
    /* replay reader: read the next chunk, about to wait for the demod to take the one before it (count: the next
       chunk's sequence) */
    RTL_STREAM_TEST_REPLAY_READER_WAIT_FOR_EMPTY_INPUT = 8,
    /* replay reader: bumped the submit generation for a chunk it has not committed yet (count: that generation) */
    RTL_STREAM_TEST_REPLAY_READER_BEFORE_COMMIT = 9,
    /* replay reader: made its drain decision (count: 1 if it reported the demod drained) */
    RTL_STREAM_TEST_REPLAY_READER_DRAIN_DECIDED = 10,
    /* demod: copied a block that wraps the ring end out of the ring and released its input, before processing it
       (count: floats) */
    RTL_STREAM_TEST_REPLAY_DEMOD_WRAPPED_RELEASED = 11,
    /* demod: released the input of a replay block it discards, before acknowledging the block (count: floats) */
    RTL_STREAM_TEST_REPLAY_DEMOD_DISCARD_RELEASED = 12,
    /* demod: a block's output is ready, and neither in the output ring nor counted as published yet (count:
       samples) */
    RTL_STREAM_TEST_REPLAY_DEMOD_BEFORE_PUBLISH = 13,
    /* demod: about to wait for the decoder's demand before it starts a block (count: blocks published so far, the
       virtual block 0 included) */
    RTL_STREAM_TEST_REPLAY_DEMOD_WAIT_FOR_DEMAND = 14,
    /* the thread opening a replay: the demod thread runs, and the replay reader is about to start */
    RTL_STREAM_TEST_REPLAY_READER_START = 15,
    /* demod: took the input purge flag, before it discards the input ring */
    RTL_STREAM_TEST_REPLAY_DEMOD_PURGE_TAKEN = 16,
    /* replay reader: about to wait for the pipeline to go idle before an event (count: the event's DSD_IQ_EVENT_*
       kind; 0 before a loop rewind) */
    RTL_STREAM_TEST_REPLAY_READER_EVENT_BOUNDARY = 17,
    /* replay reader: requested the input purge of a RESET or loop boundary, about to wait for it to be applied */
    RTL_STREAM_TEST_REPLAY_READER_PURGE_WAIT = 18,
    /* demod: past its purge check, about to wait for its next input block, where it cannot see a purge flag (count:
       blocks published so far, the virtual block 0 included) */
    RTL_STREAM_TEST_REPLAY_DEMOD_INPUT_WAIT = 19,
};

typedef void (*rtl_stream_test_replay_stage_fn)(int stage, size_t count, void* ctx);

/* Install only while the stream is stopped. NULL removes the hook. */
void rtl_stream_test_set_replay_stage_hook(rtl_stream_test_replay_stage_fn hook, void* ctx);
/* Report @p stage to the installed hook. The replay reader in rtl_device.cpp reports its stage through this too. */
void rtl_stream_test_replay_stage(int stage, size_t count);

/* Blocks the tuner autogain supervisor has counted in this process (demod_autogain_update() past its on/off check). */
uint64_t rtl_stream_test_autogain_supervised_blocks(void);

/* One block the demod took from an I/Q replay's input ring (issue #572), reported on the demod thread as it takes it.
 * The chunk fields are what the replay reader attached to the capture chunk the block holds. */
typedef struct rtl_stream_test_replay_block {
    uint64_t sequence;       /* the chunk's place in the replay, from 1 */
    uint64_t submit_gen;     /* the submit generation the chunk was committed under */
    uint64_t media_start_ns; /* capture time of the chunk's first sample, time a MUTE omitted included */
    uint64_t media_end_ns;   /* capture time just past its last sample */
    int have_input_level;    /* the chunk carries an input-level snapshot */
    size_t float_count;      /* interleaved I/Q floats in the block */
    const float* p1;         /* the block's floats, in one or two ring segments, valid during the call */
    size_t n1;
    const float* p2;
    size_t n2;
} rtl_stream_test_replay_block;

typedef void (*rtl_stream_test_replay_block_fn)(const rtl_stream_test_replay_block* block, void* ctx);

/* Install only while the stream is stopped. NULL removes the hook. */
void rtl_stream_test_set_replay_block_hook(rtl_stream_test_replay_block_fn hook, void* ctx);
/* The same for every block a live source's demod takes (issue #743), with only float_count and the segments set. */
void rtl_stream_test_set_live_block_hook(rtl_stream_test_replay_block_fn hook, void* ctx);
/* The demod discards the I/Q replay block that holds chunk @p sequence instead of processing it, as a controller gate
 * closing on it would; 0 disarms. Set while no replay runs. */
void rtl_stream_test_replay_discard_chunk(uint64_t sequence);
/* The demod drops the I/Q replay block that holds chunk @p sequence before it enters its processing block, as a
 * controller gate closed on it then would (issue #806 X12: a gap reset owed at that block is run by the next one); 0
 * disarms. Set while no replay runs. */
void rtl_stream_test_replay_refuse_chunk(uint64_t sequence);
/* Raise the running I/Q replay's forced-stop flag and wake every replay wait, as the replay device's stop does, without
 * tearing the stream down. */
void rtl_stream_test_replay_force_stop(void);

/* The next I/Q replay reader fails the read that follows @p after_chunks reads that returned data, with @p code (a
 * DSD_IQ_ERR_* value) as dsd_iq_replay_read() would. One failure per arming; a negative @p after_chunks disarms it. */
void rtl_device_test_replay_inject_read_error(int after_chunks, int code);
/* Each capture read the next I/Q replay reader makes returns at most @p max_bytes, as a source that returns short reads
 * would; 0 lifts the limit. Set while no replay runs. */
void rtl_device_test_replay_limit_read(size_t max_bytes);
/* Once the next I/Q replay reader has converted @p after_chunks chunks, every later chunk's conversion returns
 * @p produced in place of its samples: -1 as a chunk the converter refuses, 0 as one that holds no whole sample yet. A
 * negative @p after_chunks disarms it. Set while no replay runs. */
void rtl_device_test_replay_override_conversion(int after_chunks, int produced);
/* Nonzero: rtl_device_start_async() refuses to start an I/Q replay reader, as a failed thread create would. */
void rtl_device_test_replay_fail_start(int fail);
/* Nonzero: an I/Q replay start finds no memory for its reader's read buffers (issue #1023): the start fails. */
void rtl_device_test_replay_fail_buffers(int fail);
/* How many times the last replay reader's EOF sequence looked at the input ring while it waited for the ring to
 * empty. */
uint64_t rtl_device_test_replay_eof_wait_iterations(void);

/* The last retune reset plan applied to the stream's demodulator (a retune's finalize, a replay RESET, a stream open,
 * a CQPSK reacquire), with the FLL decision the seed cache left it on. */
typedef struct rtl_stream_test_reset_plan {
    char reason[24]; /* the plan's reason: "frequency", "distant-frequency", "fresh-stream", ... */
    uint32_t previous_center_hz;
    uint32_t next_center_hz;
    int reset_retained_fll;  /* the band-edge FLL starts fresh */
    int restored_cached_fll; /* ... or from the seed cached for the new centre */
} rtl_stream_test_reset_plan;

/* 0 with the last plan in @p out, -1 when none was applied since the process started. */
int rtl_stream_test_get_last_reset_plan(rtl_stream_test_reset_plan* out);

#ifdef __cplusplus
}
#endif

#endif
