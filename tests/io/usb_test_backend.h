// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A libusb OS backend for host tests (usb_test_backend.c), in place of linux_usbfs.c under the vendored libusb core.
 * It lists two devices, an RTL2832U and an Airspy, and models what usbfs does with their transfers: each open (or
 * libusb_wrap_sys_device() of a file the test opened) is an open file description with one queue of completed
 * transfers and a pipe that is readable while the queue is not empty, and every context with a handle on that file
 * polls the pipe and reaps whatever completed, whichever handle submitted it, as usbfs does for two handles that wrap
 * one descriptor. A device thread completes bulk transfers while the case lets the device stream.
 *
 * The case controls what the device does with the transfers that follow: a bulk transfer or a control transfer that
 * never completes (usbfs dropped its completion), one that completes only when the test releases it, or after a
 * delay whatever its cancellation, a reap that fails as one whose copy to user memory faulted, a submission or a
 * handle's retirement that pauses inside the backend, a refused resubmission, and an event pass that stops reaping
 * part-way. A transfer of a retired handle that another handle on its file reaps is dropped, never completed, as
 * linux_usbfs.c drops it. Every backend operation is counted, and the bulk reaps and cancellations are recorded in
 * order.
 */
#ifndef DSD_NEO_TESTS_IO_USB_TEST_BACKEND_H
#define DSD_NEO_TESTS_IO_USB_TEST_BACKEND_H

#include <libusb.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum tb_model { TB_RTL2832U = 0, TB_AIRSPY = 1, TB_MODEL_COUNT };

/* What the device does with a transfer. */
enum tb_action {
    TB_COMPLETE = 0, /* completes (a control at once; a bulk one while the device streams) */
    TB_LOSE,         /* never completes, cancelled or not: usbfs dropped its completion */
    TB_HOLD,         /* completes, ignoring any cancellation, only when the test calls tb_release_held() */
    TB_DELAY,        /* completes delay_ms after its submission, ignoring any cancellation */
    TB_STALL,        /* completes at once with LIBUSB_TRANSFER_STALL */
};

/* Backend operations, counted from the last tb_reset(). */
struct tb_counts {
    int opens;
    int wraps;
    int closes;
    int claims;
    int releases;
    int set_configs;
    int alt_settings;
    int clear_halts;
    int resets;
    int kernel_driver_calls;
    int bulk_submits;
    int control_submits;
    int cancels;
    int reaped;      /* transfers handed back to libusb by a reap */
    int lost;        /* transfers that will never complete */
    int failed_reap; /* reaps that consumed a completion and failed */
    int retires;     /* event sources taken out for a retired handle */
    int dropped;     /* reaped transfers of a retired handle, never completed */
};

/* A control transfer the device answers: the reply for an IN request goes into data (at most w_length bytes), and
 * the return is the number of bytes transferred, TB_STALLED for a STALL, or TB_UNHANDLED to leave the request to the
 * model's default answer. */
enum { TB_STALLED = -1, TB_UNHANDLED = -2 };

struct tb_control_request {
    uint8_t bm_request_type;
    uint8_t b_request;
    uint16_t w_value;
    uint16_t w_index;
    uint16_t w_length;
};

typedef int (*tb_control_handler)(const struct tb_control_request* request, unsigned char* data);

void tb_start(void); /* starts the device thread */
void tb_stop(void);
/* Back to defaults between cases: devices that stream, no rules, counters at zero. Files stay as they are. */
void tb_reset(void);
struct tb_counts tb_get_counts(void);

/* Vendor requests the model's default handler does not know: the default answers every vendor IN request with
 * zeros, every OUT request in full, and the standard string descriptor requests from the model's strings. */
void tb_set_control_handler(enum tb_model model, tb_control_handler handler);

/* Bulk transfers: streaming (each completes a millisecond or so after its submission), or held (each completes
 * only through its cancellation). */
void tb_set_bulk_streaming(int streaming);
/* The next n bulk cancellations are accepted, and those transfers never complete. */
void tb_lose_next_bulk_cancels(int n);
/* The next bulk cancellations complete only when the test calls tb_release_held(). */
void tb_hold_next_bulk_cancels(int n);
/* The next bulk completion (the streaming device's or tb_complete_one_bulk()'s) is consumed by a reap that fails
 * (LIBUSB_ERROR_IO from the event poll), as usbfs does when its copy of the completion to user memory faults; that
 * transfer never completes. */
void tb_fail_next_bulk_reap(void);
/* Once this many more bulk transfers have completed, resubmissions fail with this libusb error; after a refusal with
 * LIBUSB_ERROR_NO_DEVICE (an unplug) the device stops streaming. */
void tb_refuse_bulk_submits_after(int completions, int libusb_error);
int tb_refused_bulk_submits(void);
/* Bulk submissions go in again (undoes tb_refuse_bulk_submits_after()). */
void tb_allow_bulk_submits(void);

/* The next control request that matches (a negative field matches anything; direction_in is 1 for IN, 0 for OUT)
 * gets this action. One rule at a time; it applies once. */
void tb_control_rule(int b_request, int w_value, int w_index, int direction_in, enum tb_action action, int delay_ms);
/* Whether the last rule has matched a request yet. */
int tb_control_rule_matched(void);
/* How many control requests matching these fields were submitted. */
int tb_control_count(int b_request, int w_value, int w_index, int direction_in);

/* Held transfers (TB_HOLD, tb_hold_next_bulk_cancels()) complete now. */
void tb_release_held(void);
int tb_held_count(void);
/* Bulk transfers waiting for their completion: submitted, not completed, not held. */
int tb_bulk_waiting(void);
/* One bulk transfer waiting for its completion (the device not streaming) completes now: 1, or 0 when none waits. */
int tb_complete_one_bulk(void);

/* The next submission (bulk or control, as asked) pauses inside the backend, holding libusb's lock on that
 * transfer, until tb_resume_submit(). */
void tb_pause_next_submit(int bulk);
int tb_wait_submit_paused(int timeout_ms); /* 1 once a submission is paused */
void tb_resume_submit(void);

/* At most this many completed transfers per file in one event pass (25 by default, as linux_usbfs.c reaps), so a
 * backlog takes several passes. */
void tb_set_reap_limit(int per_pass);

/* The URB model: from now on a bulk completion takes one reap per this many bytes of it (16384, usbfs's URB without
 * scatter-gather), each counted against the per-pass reap limit, and the transfer completes with its last one; 0 (the
 * default): one reap. */
void tb_set_bulk_urb_bytes(int bytes);
/* The URB model hands back one URB of each completed transfer in turn, as usbfs does when their URBs completed
 * interleaved: many transfers are partly reaped before the first one completes. */
void tb_set_urb_interleave(int interleave);
/* The next bulk cancellation arms a delay: the event pass that follows waits this long before it reaps, as a thread
 * descheduled there would. */
void tb_delay_events_after_next_bulk_cancel(int ms);
/* Marks the handle's device unplugged, as libusb does when it learns the device is gone. */
void tb_mark_detached(libusb_device_handle* handle);

/* The event passes running now reap nothing more from the handle they are reaping once their current reap is done (its
 * callback may be running): what completes from here on waits for the next pass. 1, or 0 when no pass runs. A pass
 * checks the stop only after each reap, and the stop is one flag for the whole backend, cleared when no pass runs any
 * more, so it is no barrier before a reap: a pass with a second ready handle reaps once from it, and a pass on another
 * context that starts meanwhile reaps once from each ready handle. A case that uses it has one handle and one pass at a
 * time. */
int tb_stop_reaping_this_pass(void);

/* The bulk reaps (one per transfer, at the successful reap that completes it, so a transfer reaped in several URBs is
 * one entry and a failed reap none; recorded before the pass checks the handle, so a reap that a pass then drops for a
 * retired handle, without a libusb completion, is in it too) and bulk cancellations that reached the backend, in their
 * order, from the last tb_reset() or tb_clear_bulk_ops(). */
enum tb_bulk_op_kind { TB_OP_REAP = 1, TB_OP_CANCEL = 2 };

struct tb_bulk_op {
    enum tb_bulk_op_kind kind;
    long long at_ms; /* when it reached the backend, on dsd_realtime_mono_ms() */
};

void tb_clear_bulk_ops(void);
/* Copies at most max of them, oldest first, and returns how many were recorded (at most TB_MAX_BULK_OPS). */
int tb_get_bulk_ops(struct tb_bulk_op* out, int max);

enum { TB_MAX_BULK_OPS = 1024 };

/* The next retirement pauses inside the backend, with libusb's event handling lock held, until tb_resume_retire(). */
void tb_pause_next_retire(void);
int tb_wait_retire_paused(int timeout_ms); /* 1 once a retirement is paused */
void tb_resume_retire(void);

/* Files: the one the last libusb_open() of a model created, for libusb_wrap_sys_device() in another context, and a
 * new one the test opens itself. */
intptr_t tb_last_file(enum tb_model model);
intptr_t tb_open_file(enum tb_model model);
/* Transfers queued as completed on a file and not yet reaped. */
int tb_file_completed(intptr_t file_id);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_IO_USB_TEST_BACKEND_H */
