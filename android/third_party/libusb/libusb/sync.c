/* -*- Mode: C; indent-tabs-mode:t ; c-basic-offset:8 -*- */
/*
 * Synchronous I/O functions for libusb
 * Copyright © 2007-2008 Daniel Drake <dsd@gentoo.org>
 * Copyright © 2019 Nathan Hjelm <hjelmn@cs.unm.edu>
 * Copyright © 2019 Google LLC. All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "libusbi.h"

#include <assert.h>
#include <string.h>

/* How long a synchronous control transfer may outlast its own timeout before
 * the waiter gives up on its completion. libusb cancels a transfer when its
 * timeout expires, and a cancelled transfer normally comes back within
 * milliseconds; the margin is longer than a host controller's own command
 * timeout (5 s on xHCI). A completion that has not come back by then is taken
 * as lost (usbfs drops a completion whose copy to user memory faults). */
#ifndef LIBUSB_SYNC_CONTROL_GRACE_MS
#define LIBUSB_SYNC_CONTROL_GRACE_MS 6000
#endif

/* One poll waits at most this long, so a waiter whose transfer completes
 * through another context, which never wakes this one, notices soon. */
#define SYNC_CONTROL_POLL_MS 100

/* The longest a synchronous control waits for another thread's event
 * handling before it looks again whether it can handle events itself. */
#define SYNC_CONTROL_HANDOVER_MS 10

/* Past its deadline a control waiter keeps polling, for this much longer and
 * no longer, before it takes the completion as lost: its own thread, or the
 * thread that owns the event lock, may have been held past the deadline
 * while the completion sat ready, behind a backlog maybe. The window is
 * time, not passes, so traffic that keeps completing cannot stretch it. A
 * thread held for longer than the deadline plus this window can still make
 * a healthy control read as lost: the limit of this bound. The bound also
 * excludes time spent in transfer callbacks that do not return, on the
 * waiter's own thread while it handles events (an unrelated callback that
 * waits for this control, say) or on another event handling thread that
 * holds the event locks (libusb_unlock_events() takes the event waiters
 * lock, which that thread holds around its callbacks). libusb already
 * requires callbacks not to block, and neither librtlsdr's nor libairspy's
 * callbacks (nor dsd-neo's) block. */
#ifndef LIBUSB_SYNC_CONTROL_LATE_MS
#define LIBUSB_SYNC_CONTROL_LATE_MS 500
#endif

enum sync_control_state {
	SYNC_CONTROL_PENDING = 0,
	SYNC_CONTROL_COMPLETED,
	SYNC_CONTROL_ABANDONED,
};

/* A synchronous control transfer's completion state. It lives on the heap
 * with the transfer, not on the waiter's stack, so a callback that comes
 * after the waiter left writes into memory that is still there. The state
 * moves once, from PENDING to COMPLETED (the callback) or to ABANDONED (the
 * waiter, at its deadline or once another thread retired the handle), under
 * a lock of its own, and the callback wakes the waiter through a condition
 * of its own: never the context's event waiters lock, which libusb holds
 * around every transfer callback, so an application callback blocked on
 * another handle cannot hold the waiter past its deadline. Synchronous
 * bulk and interrupt transfers keep upstream's wait: a retirement leaves one
 * in flight waiting, and neither librtlsdr's nor libairspy's streaming paths
 * use one. */
struct sync_control {
	usbi_mutex_t lock;
	usbi_cond_t cond;
	enum sync_control_state state;
	struct libusb_transfer *transfer;
	struct list_head abandoned_list;
};

/* Every abandoned control transfer, with its buffer and state, for the life
 * of the process: a late callback may still write into them, and this keeps
 * them reachable after it takes the transfer off the in-flight list. */
static usbi_mutex_static_t abandoned_controls_lock = USBI_MUTEX_INITIALIZER;
static struct list_head abandoned_controls = { &abandoned_controls, &abandoned_controls };

/**
 * @defgroup libusb_syncio Synchronous device I/O
 *
 * This page documents libusb's synchronous (blocking) API for USB device I/O.
 * This interface is easy to use but has some limitations. More advanced users
 * may wish to consider using the \ref libusb_asyncio "asynchronous I/O API" instead.
 */

static void LIBUSB_CALL sync_transfer_cb(struct libusb_transfer *transfer)
{
	usbi_dbg(TRANSFER_CTX(transfer), "actual_length=%d", transfer->actual_length);

	int *completed = transfer->user_data;
	*completed = 1;
	/*
	 * Right after setting 'completed', another thread might free the transfer, so don't
	 * access it beyond this point. The instantiating thread (not necessarily the
	 * current one) interprets the result and frees the transfer.
	 */
}

static void LIBUSB_CALL sync_control_cb(struct libusb_transfer *transfer)
{
	struct sync_control *sc = transfer->user_data;

	usbi_dbg(TRANSFER_CTX(transfer), "actual_length=%d", transfer->actual_length);

	/* After an abandonment the waiter is gone and everything here is
	 * kept: nothing more to do. */
	usbi_mutex_lock(&sc->lock);
	if (sc->state == SYNC_CONTROL_PENDING)
		sc->state = SYNC_CONTROL_COMPLETED;
	usbi_cond_broadcast(&sc->cond);
	usbi_mutex_unlock(&sc->lock);
}

static enum sync_control_state sync_control_get(struct libusb_context *ctx,
	struct sync_control *sc)
{
	enum sync_control_state state;

	(void)ctx;
	usbi_mutex_lock(&sc->lock);
	state = sc->state;
	usbi_mutex_unlock(&sc->lock);
	return state;
}

/* The single decision: returns the state that won. */
static enum sync_control_state sync_control_decide(struct libusb_context *ctx,
	struct sync_control *sc, enum sync_control_state to)
{
	enum sync_control_state state;

	(void)ctx;
	usbi_mutex_lock(&sc->lock);
	if (sc->state == SYNC_CONTROL_PENDING)
		sc->state = to;
	state = sc->state;
	usbi_mutex_unlock(&sc->lock);
	return state;
}

/* Handle events for at most *tv, unless the transfer is already decided.
 * The state is checked with the event lock held, so a completion on this
 * context cannot slip in between the check and the poll. Expired transfer
 * timeouts are handled on either path: libusb's ordinary timeout processing
 * cancels this transfer at its own timeout, and the grace only bounds a
 * cancellation whose callback never comes. */
static int sync_control_poll(struct libusb_context *ctx, struct sync_control *sc,
	struct timeval *tv)
{
	struct timeval next;
	struct timeval handover = { 0, SYNC_CONTROL_HANDOVER_MS * 1000L };
	int r = 0;

	if (libusb_try_lock_events(ctx) == 0) {
		if (sync_control_get(ctx, sc) == SYNC_CONTROL_PENDING)
			r = libusb_handle_events_locked(ctx, tv);
		libusb_unlock_events(ctx);
		return r;
	}

	/* Another thread is handling events: wait for it to finish a pass,
	 * but no longer than to the next transfer timeout, and then handle
	 * the timeouts that expired, as libusb_handle_events_timeout_completed()
	 * does. That thread's poll may have started before this transfer was
	 * submitted, so this transfer's own timeout is enforced here. */
	if (libusb_get_next_timeout(ctx, &next) == 1) {
		if (!timerisset(&next)) {
			usbi_handle_timeouts(ctx);
			return 0;
		}
		if (timercmp(&next, tv, <))
			*tv = next;
	}

	/* The wait is on this transfer's own condition, not libusb's event
	 * waiters lock and condition: libusb holds that lock around every
	 * transfer callback, an application's included, and a waiter that
	 * needed it back could not leave at its deadline. A handler that
	 * stops handling events does not wake this wait, so it is short,
	 * after which this thread may take the events over. */
	if (timercmp(tv, &handover, >))
		*tv = handover;
	if (!libusb_event_handler_active(ctx))
		return 0;
	usbi_mutex_lock(&sc->lock);
	if (sc->state == SYNC_CONTROL_PENDING)
		r = usbi_cond_timedwait(&sc->cond, &sc->lock, tv);
	usbi_mutex_unlock(&sc->lock);
	if (r == LIBUSB_ERROR_TIMEOUT)
		usbi_handle_timeouts(ctx);
	return 0;
}

/* Whether another thread retired the transfer's handle, and took its event
 * source out: from then on no callback of it comes through this context. */
static int sync_handle_retired(struct libusb_context *ctx,
	struct libusb_transfer *transfer)
{
	struct libusb_device_handle *dev_handle;
	int retired = 0;

	usbi_mutex_lock(&ctx->flying_transfers_lock);
	dev_handle = transfer->dev_handle;
	if (dev_handle && usbi_handle_retired(dev_handle))
		retired = usbi_atomic_load(&dev_handle->retire_complete) != 0;
	usbi_mutex_unlock(&ctx->flying_transfers_lock);
	return retired;
}

/* Keep an abandoned control transfer, its buffer and state for the life of
 * the process. */
static void sync_keep(struct sync_control *sc)
{
	usbi_mutex_static_lock(&abandoned_controls_lock);
	list_add_tail(&sc->abandoned_list, &abandoned_controls);
	usbi_mutex_static_unlock(&abandoned_controls_lock);
}

/* Past the deadline: take what is already ready, without waiting, while the
 * backend reaps something. */
/* Past the deadline: keep polling, each poll waiting at most 1 ms, until
 * the transfer is decided, another thread retired its handle, or the late
 * window, counted from the deadline and not stretched by anything that
 * completes meanwhile, is over. */
static void sync_control_late_window(struct libusb_context *ctx,
	struct sync_control *sc, const struct timespec *deadline)
{
	struct timespec end = *deadline, now;
	struct timeval tv;

	end.tv_sec += LIBUSB_SYNC_CONTROL_LATE_MS / 1000;
	end.tv_nsec += (long)(LIBUSB_SYNC_CONTROL_LATE_MS % 1000) * 1000000L;
	if (end.tv_nsec >= NSEC_PER_SEC) {
		end.tv_nsec -= NSEC_PER_SEC;
		end.tv_sec++;
	}

	while (sync_control_get(ctx, sc) == SYNC_CONTROL_PENDING) {
		/* another thread retired the handle: no completion comes */
		if (sync_handle_retired(ctx, sc->transfer))
			return;
		usbi_get_monotonic_time(&now);
		if (now.tv_sec > end.tv_sec ||
		    (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
			return;
		tv.tv_sec = 0;
		tv.tv_usec = 1000;
		(void)sync_control_poll(ctx, sc, &tv);
	}
}

/* Wait for a synchronous control transfer submitted at *submitted. Returns 0
 * once its callback ran. Another thread retiring the handle meanwhile
 * abandons the transfer (kept, with its buffer and state) and returns
 * LIBUSB_ERROR_IO. One that missed its deadline is abandoned the same way,
 * retires the handle and returns LIBUSB_ERROR_TIMEOUT. */
static int sync_control_wait(struct libusb_transfer *transfer,
	struct sync_control *sc, const struct timespec *submitted)
{
	struct libusb_context *ctx = HANDLE_CTX(transfer->dev_handle);
	struct libusb_device_handle *dev_handle = transfer->dev_handle;
	struct timespec deadline = { 0, 0 }, now;
	struct timeval tv;
	int bounded = transfer->timeout != 0;
	int retired = 0;
	int first = 0;
	int64_t remaining_ms;
	int r;

	if (bounded) {
		int64_t ms = (int64_t)transfer->timeout + LIBUSB_SYNC_CONTROL_GRACE_MS;

		deadline = *submitted;
		deadline.tv_sec += (time_t)(ms / 1000);
		deadline.tv_nsec += (long)(ms % 1000) * 1000000L;
		if (deadline.tv_nsec >= NSEC_PER_SEC) {
			deadline.tv_nsec -= NSEC_PER_SEC;
			deadline.tv_sec++;
		}
	}

	while (sync_control_get(ctx, sc) == SYNC_CONTROL_PENDING) {
		/* no completion comes for a retired handle's transfer */
		if (sync_handle_retired(ctx, transfer)) {
			retired = 1;
			break;
		}

		remaining_ms = SYNC_CONTROL_POLL_MS;
		if (bounded) {
			usbi_get_monotonic_time(&now);
			remaining_ms = ((int64_t)deadline.tv_sec - (int64_t)now.tv_sec) * 1000
				+ (deadline.tv_nsec - now.tv_nsec) / 1000000L;
			if (remaining_ms <= 0)
				break;
			if (remaining_ms > SYNC_CONTROL_POLL_MS)
				remaining_ms = SYNC_CONTROL_POLL_MS;
		}
		tv.tv_sec = (time_t)(remaining_ms / 1000);
		tv.tv_usec = (long)(remaining_ms % 1000) * 1000L;

		r = sync_control_poll(ctx, sc, &tv);
		if (r < 0) {
			if (r == LIBUSB_ERROR_INTERRUPTED)
				continue;
			usbi_err(ctx, "libusb_handle_events failed: %s, cancelling transfer and retrying",
				 libusb_error_name(r));
			libusb_cancel_transfer(transfer);
			continue;
		}

		usbi_mutex_lock(&ctx->flying_transfers_lock);
		if (NULL == transfer->dev_handle) {
			/* transfer completion after libusb_close() */
			usbi_mutex_unlock(&ctx->flying_transfers_lock);
			if (sync_control_decide(ctx, sc, SYNC_CONTROL_COMPLETED) == SYNC_CONTROL_COMPLETED)
				transfer->status = LIBUSB_TRANSFER_NO_DEVICE;
			continue;
		}
		usbi_mutex_unlock(&ctx->flying_transfers_lock);
	}

	if (sync_control_get(ctx, sc) != SYNC_CONTROL_PENDING)
		return 0;

	if (!retired) {
		sync_control_late_window(ctx, sc, &deadline);
		if (sync_control_get(ctx, sc) != SYNC_CONTROL_PENDING)
			return 0;
		/* retired by another thread in the window, or right now: the
		 * outcome of a control in flight at a retirement */
		retired = sync_handle_retired(ctx, transfer);
	}

	if (retired) {
		if (sync_control_decide(ctx, sc, SYNC_CONTROL_ABANDONED) != SYNC_CONTROL_ABANDONED)
			return 0;
		usbi_warn(ctx, "control transfer %p abandoned: device handle %p was retired",
			  (void *) transfer, (void *) dev_handle);
		sync_keep(sc);
		return LIBUSB_ERROR_IO;
	}

	/* Cancel once more, then decide. A callback that runs from here on
	 * finds the transfer abandoned and leaves it. */
	libusb_cancel_transfer(transfer);
	if (sync_control_decide(ctx, sc, SYNC_CONTROL_ABANDONED) != SYNC_CONTROL_ABANDONED)
		return 0;
	sync_keep(sc);

	/* Only the call that retires the handle reports the timeout; another
	 * thread may have retired it since the check above (another control
	 * at its own deadline, say), and this control then had its handle
	 * retired while in flight. */
	if (usbi_retire_device_handle(dev_handle, &first, 1) == 0 && !first) {
		usbi_warn(ctx, "control transfer %p abandoned: device handle %p was retired",
			  (void *) transfer, (void *) dev_handle);
		return LIBUSB_ERROR_IO;
	}

	usbi_err(ctx, "control transfer %p got no completion within %u ms (and a %u ms late window) of its %u ms timeout: abandoned it and retired device handle %p",
		 (void *) transfer, (unsigned)LIBUSB_SYNC_CONTROL_GRACE_MS,
		 (unsigned)LIBUSB_SYNC_CONTROL_LATE_MS, transfer->timeout,
		 (void *) dev_handle);
	return LIBUSB_ERROR_TIMEOUT;
}

static void sync_transfer_wait_for_completion(struct libusb_transfer *transfer)
{
	int r, *completed = transfer->user_data;
	struct libusb_context *ctx = HANDLE_CTX(transfer->dev_handle);

	while (!*completed) {
		r = libusb_handle_events_completed(ctx, completed);
		if (r < 0) {
			if (r == LIBUSB_ERROR_INTERRUPTED)
				continue;
			usbi_err(ctx, "libusb_handle_events failed: %s, cancelling transfer and retrying",
				 libusb_error_name(r));
			libusb_cancel_transfer(transfer);
			continue;
		}
		if (NULL == transfer->dev_handle) {
			/* transfer completion after libusb_close() */
			transfer->status = LIBUSB_TRANSFER_NO_DEVICE;
			*completed = 1;
		}
	}
}

/** \ingroup libusb_syncio
 * Perform a USB control transfer.
 *
 * The direction of the transfer is inferred from the bmRequestType field of
 * the setup packet.
 *
 * The wValue, wIndex and wLength fields values should be given in host-endian
 * byte order.
 *
 * \param dev_handle a handle for the device to communicate with
 * \param bmRequestType the request type field for the setup packet
 * \param bRequest the request field for the setup packet
 * \param wValue the value field for the setup packet
 * \param wIndex the index field for the setup packet
 * \param data a suitably-sized data buffer for either input or output
 * (depending on direction bits within bmRequestType)
 * \param wLength the length field for the setup packet. The data buffer should
 * be at least this size.
 * \param timeout timeout (in milliseconds) that this function should wait
 * before giving up due to no response being received. For an unlimited
 * timeout, use value 0.
 * \returns on success, the number of bytes actually transferred
 * \returns \ref LIBUSB_ERROR_TIMEOUT if the transfer timed out
 * \returns \ref LIBUSB_ERROR_PIPE if the control request was not supported by the
 * device
 * \returns \ref LIBUSB_ERROR_NO_DEVICE if the device has been disconnected
 * \returns \ref LIBUSB_ERROR_BUSY if called from event handling context
 * \returns \ref LIBUSB_ERROR_INVALID_PARAM if the transfer size is larger than
 * the operating system and/or hardware can support (see \ref asynclimits)
 * \returns another LIBUSB_ERROR code on other failures
 */
int API_EXPORTED libusb_control_transfer(libusb_device_handle *dev_handle,
	uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
	unsigned char *data, uint16_t wLength, unsigned int timeout)
{
	struct libusb_transfer *transfer;
	struct sync_control *sc;
	struct timespec submitted;
	unsigned char *buffer;
	int r;

	/* a retired handle first, from an event callback too */
	if (usbi_handle_retired(dev_handle))
		return LIBUSB_ERROR_IO;

	if (usbi_handling_events(HANDLE_CTX(dev_handle)))
		return LIBUSB_ERROR_BUSY;

	transfer = libusb_alloc_transfer(0);
	if (!transfer)
		return LIBUSB_ERROR_NO_MEM;

	buffer = malloc(LIBUSB_CONTROL_SETUP_SIZE + wLength);
	if (!buffer) {
		libusb_free_transfer(transfer);
		return LIBUSB_ERROR_NO_MEM;
	}

	sc = calloc(1, sizeof(*sc));
	if (!sc) {
		free(buffer);
		libusb_free_transfer(transfer);
		return LIBUSB_ERROR_NO_MEM;
	}
	usbi_mutex_init(&sc->lock);
	usbi_cond_init(&sc->cond);
	sc->state = SYNC_CONTROL_PENDING;
	sc->transfer = transfer;

	libusb_fill_control_setup(buffer, bmRequestType, bRequest, wValue, wIndex,
		wLength);
	/* a request with no data stage may pass data as NULL */
	if ((bmRequestType & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_OUT && wLength)
		memcpy(buffer + LIBUSB_CONTROL_SETUP_SIZE, data, wLength);

	libusb_fill_control_transfer(transfer, dev_handle, buffer,
		sync_control_cb, sc, timeout);
	transfer->flags = LIBUSB_TRANSFER_FREE_BUFFER;
	usbi_get_monotonic_time(&submitted);
	r = libusb_submit_transfer(transfer);
	if (r < 0) {
		libusb_free_transfer(transfer);
		usbi_cond_destroy(&sc->cond);
		usbi_mutex_destroy(&sc->lock);
		free(sc);
		return r;
	}

	r = sync_control_wait(transfer, sc, &submitted);
	if (r < 0)
		return r;	/* abandoned: the transfer, its buffer and sc are kept */

	if ((bmRequestType & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN &&
	    transfer->actual_length)
		memcpy(data, libusb_control_transfer_get_data(transfer),
			(size_t)transfer->actual_length);

	switch (transfer->status) {
	case LIBUSB_TRANSFER_COMPLETED:
		r = transfer->actual_length;
		break;
	case LIBUSB_TRANSFER_TIMED_OUT:
		r = LIBUSB_ERROR_TIMEOUT;
		break;
	case LIBUSB_TRANSFER_STALL:
		r = LIBUSB_ERROR_PIPE;
		break;
	case LIBUSB_TRANSFER_NO_DEVICE:
		r = LIBUSB_ERROR_NO_DEVICE;
		break;
	case LIBUSB_TRANSFER_OVERFLOW:
		r = LIBUSB_ERROR_OVERFLOW;
		break;
	case LIBUSB_TRANSFER_ERROR:
	case LIBUSB_TRANSFER_CANCELLED:
		r = LIBUSB_ERROR_IO;
		break;
	default:
		usbi_warn(HANDLE_CTX(dev_handle),
			"unrecognised status code %d", transfer->status);
		r = LIBUSB_ERROR_OTHER;
	}

	libusb_free_transfer(transfer);
	usbi_cond_destroy(&sc->cond);
	usbi_mutex_destroy(&sc->lock);
	free(sc);
	return r;
}

static int do_sync_bulk_transfer(struct libusb_device_handle *dev_handle,
	unsigned char endpoint, unsigned char *buffer, int length,
	int *transferred, unsigned int timeout, unsigned char type)
{
	struct libusb_transfer *transfer;
	int completed = 0;
	int r;

	/* a retired handle first, from an event callback too */
	if (usbi_handle_retired(dev_handle))
		return LIBUSB_ERROR_IO;

	if (usbi_handling_events(HANDLE_CTX(dev_handle)))
		return LIBUSB_ERROR_BUSY;

	transfer = libusb_alloc_transfer(0);
	if (!transfer)
		return LIBUSB_ERROR_NO_MEM;

	libusb_fill_bulk_transfer(transfer, dev_handle, endpoint, buffer, length,
		sync_transfer_cb, &completed, timeout);
	transfer->type = type;

	r = libusb_submit_transfer(transfer);
	if (r < 0) {
		libusb_free_transfer(transfer);
		return r;
	}

	sync_transfer_wait_for_completion(transfer);

	if (transferred) {
		assert(transfer->actual_length >= 0);
		*transferred = transfer->actual_length;
	}

	switch (transfer->status) {
	case LIBUSB_TRANSFER_COMPLETED:
		r = 0;
		break;
	case LIBUSB_TRANSFER_TIMED_OUT:
		r = LIBUSB_ERROR_TIMEOUT;
		break;
	case LIBUSB_TRANSFER_STALL:
		r = LIBUSB_ERROR_PIPE;
		break;
	case LIBUSB_TRANSFER_OVERFLOW:
		r = LIBUSB_ERROR_OVERFLOW;
		break;
	case LIBUSB_TRANSFER_NO_DEVICE:
		r = LIBUSB_ERROR_NO_DEVICE;
		break;
	case LIBUSB_TRANSFER_ERROR:
	case LIBUSB_TRANSFER_CANCELLED:
		r = LIBUSB_ERROR_IO;
		break;
	default:
		usbi_warn(HANDLE_CTX(dev_handle),
			"unrecognised status code %d", transfer->status);
		r = LIBUSB_ERROR_OTHER;
	}

	libusb_free_transfer(transfer);
	return r;
}

/** \ingroup libusb_syncio
 * Perform a USB bulk transfer. The direction of the transfer is inferred from
 * the direction bits of the endpoint address.
 *
 * For bulk reads, the <tt>length</tt> field indicates the maximum length of
 * data you are expecting to receive. If less data arrives than expected,
 * this function will return that data, so be sure to check the
 * <tt>transferred</tt> output parameter.
 *
 * You should also check the <tt>transferred</tt> parameter for bulk writes.
 * Not all of the data may have been written.
 *
 * Also check <tt>transferred</tt> when dealing with a timeout error code.
 * libusb may have to split your transfer into a number of chunks to satisfy
 * underlying O/S requirements, meaning that the timeout may expire after
 * the first few chunks have completed. libusb is careful not to lose any data
 * that may have been transferred; do not assume that timeout conditions
 * indicate a complete lack of I/O. See \ref asynctimeout for more details.
 *
 * \param dev_handle a handle for the device to communicate with
 * \param endpoint the address of a valid endpoint to communicate with
 * \param data a suitably-sized data buffer for either input or output
 * (depending on endpoint)
 * \param length for bulk writes, the number of bytes from data to be sent. for
 * bulk reads, the maximum number of bytes to receive into the data buffer.
 * \param transferred output location for the number of bytes actually
 * transferred. Since version 1.0.21 (\ref LIBUSB_API_VERSION >= 0x01000105),
 * it is legal to pass a NULL pointer if you do not wish to receive this
 * information.
 * \param timeout timeout (in milliseconds) that this function should wait
 * before giving up due to no response being received. For an unlimited
 * timeout, use value 0.
 *
 * \returns 0 on success (and populates <tt>transferred</tt>)
 * \returns \ref LIBUSB_ERROR_TIMEOUT if the transfer timed out (and populates
 * <tt>transferred</tt>)
 * \returns \ref LIBUSB_ERROR_PIPE if the endpoint halted
 * \returns \ref LIBUSB_ERROR_OVERFLOW if the device offered more data, see
 * \ref libusb_packetoverflow
 * \returns \ref LIBUSB_ERROR_NO_DEVICE if the device has been disconnected
 * \returns \ref LIBUSB_ERROR_BUSY if called from event handling context
 * \returns \ref LIBUSB_ERROR_INVALID_PARAM if the transfer size is larger than
 * the operating system and/or hardware can support (see \ref asynclimits)
 * \returns another LIBUSB_ERROR code on other failures
 */
int API_EXPORTED libusb_bulk_transfer(libusb_device_handle *dev_handle,
	unsigned char endpoint, unsigned char *data, int length,
	int *transferred, unsigned int timeout)
{
	return do_sync_bulk_transfer(dev_handle, endpoint, data, length,
		transferred, timeout, LIBUSB_TRANSFER_TYPE_BULK);
}

/** \ingroup libusb_syncio
 * Perform a USB interrupt transfer. The direction of the transfer is inferred
 * from the direction bits of the endpoint address.
 *
 * For interrupt reads, the <tt>length</tt> field indicates the maximum length
 * of data you are expecting to receive. If less data arrives than expected,
 * this function will return that data, so be sure to check the
 * <tt>transferred</tt> output parameter.
 *
 * You should also check the <tt>transferred</tt> parameter for interrupt
 * writes. Not all of the data may have been written.
 *
 * Also check <tt>transferred</tt> when dealing with a timeout error code.
 * libusb may have to split your transfer into a number of chunks to satisfy
 * underlying O/S requirements, meaning that the timeout may expire after
 * the first few chunks have completed. libusb is careful not to lose any data
 * that may have been transferred; do not assume that timeout conditions
 * indicate a complete lack of I/O. See \ref asynctimeout for more details.
 *
 * The default endpoint bInterval value is used as the polling interval.
 *
 * \param dev_handle a handle for the device to communicate with
 * \param endpoint the address of a valid endpoint to communicate with
 * \param data a suitably-sized data buffer for either input or output
 * (depending on endpoint)
 * \param length for bulk writes, the number of bytes from data to be sent. for
 * bulk reads, the maximum number of bytes to receive into the data buffer.
 * \param transferred output location for the number of bytes actually
 * transferred. Will never be negative. Since version 1.0.21
 * (\ref LIBUSB_API_VERSION >= 0x01000105), it is legal to pass a NULL
 * pointer if you do not wish to receive this information.
 * \param timeout timeout (in milliseconds) that this function should wait
 * before giving up due to no response being received. For an unlimited
 * timeout, use value 0.
 *
 * \returns 0 on success (and populates <tt>transferred</tt>)
 * \returns \ref LIBUSB_ERROR_TIMEOUT if the transfer timed out
 * \returns \ref LIBUSB_ERROR_PIPE if the endpoint halted
 * \returns \ref LIBUSB_ERROR_OVERFLOW if the device offered more data, see
 * \ref libusb_packetoverflow
 * \returns \ref LIBUSB_ERROR_NO_DEVICE if the device has been disconnected
 * \returns \ref LIBUSB_ERROR_BUSY if called from event handling context
 * \returns \ref LIBUSB_ERROR_INVALID_PARAM if the transfer size is larger than
 * the operating system and/or hardware can support (see \ref asynclimits)
 * \returns another LIBUSB_ERROR code on other error
 */
int API_EXPORTED libusb_interrupt_transfer(libusb_device_handle *dev_handle,
	unsigned char endpoint, unsigned char *data, int length,
	int *transferred, unsigned int timeout)
{
	return do_sync_bulk_transfer(dev_handle, endpoint, data, length,
		transferred, timeout, LIBUSB_TRANSFER_TYPE_INTERRUPT);
}
