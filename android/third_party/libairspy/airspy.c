/*
Copyright (c) 2013, Michael Ossmann <mike@ossmann.com>
Copyright (c) 2012, Jared Boone <jared@sharebrained.com>
Copyright (c) 2014, Youssef Touil <youssef@airspy.com>
Copyright (c) 2014, Benjamin Vernoux <bvernoux@airspy.com>
Copyright (c) 2015, Ian Gilmour <ian@sdrsharp.com>

All rights reserved.

Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following conditions are met:

		Redistributions of source code must retain the above copyright notice, this list of conditions and the following disclaimer.
		Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following disclaimer in the
		documentation and/or other materials provided with the distribution.
		Neither the name of AirSpy nor the names of its contributors may be used to endorse or promote products derived from this software
		without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libusb.h>

#if _MSC_VER > 1700  // To avoid error with Visual Studio 2017/2019 or more define which define timespec as it is already defined in pthread.h
#define HAVE_STRUCT_TIMESPEC
#endif

#include <pthread.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* streaming, stop_requested and the transfer count are shared by the
 * caller's thread, the transfer and consumer threads and the libusb
 * callbacks, so every access goes through these. MSVC's C compiler has no
 * <stdatomic.h> without /experimental:c11atomics, so it uses the Interlocked
 * functions (windows.h comes in through libusb.h). Every access is
 * sequentially consistent either way. */
#if defined(_MSC_VER)
typedef volatile LONG shared_int;

static int shared_load(shared_int* value)
{
	return (int)InterlockedCompareExchange(value, 0, 0);
}

static void shared_store(shared_int* value, int new_value)
{
	InterlockedExchange(value, new_value);
}

static void shared_add(shared_int* value, int delta)
{
	InterlockedExchangeAdd(value, delta);
}

static int shared_cas(shared_int* value, int expected, int desired)
{
	return InterlockedCompareExchange(value, desired, expected) == expected;
}

/* The value found: expected when the swap happened. */
static int shared_cas_seen(shared_int* value, int expected, int desired)
{
	return (int)InterlockedCompareExchange(value, desired, expected);
}

typedef volatile LONGLONG shared_ll;

static long long shared_ll_add(shared_ll* value, long long delta)
{
	return (long long)InterlockedExchangeAdd64(value, delta) + delta;
}
#else
#include <stdatomic.h>
typedef atomic_int shared_int;

static int shared_load(shared_int* value)
{
	return atomic_load(value);
}

static void shared_store(shared_int* value, int new_value)
{
	atomic_store(value, new_value);
}

static void shared_add(shared_int* value, int delta)
{
	atomic_fetch_add(value, delta);
}

static int shared_cas(shared_int* value, int expected, int desired)
{
	return atomic_compare_exchange_strong(value, &expected, desired);
}

/* The value found: expected when the swap happened. */
static int shared_cas_seen(shared_int* value, int expected, int desired)
{
	(void)atomic_compare_exchange_strong(value, &expected, desired);
	return expected;
}

typedef atomic_llong shared_ll;

static long long shared_ll_add(shared_ll* value, long long delta)
{
	return atomic_fetch_add(value, delta) + delta;
}
#endif

/* How long a stop waits, once its threads are joined, for libusb to call back
 * every cancelled transfer before it gives up on them. A cancelled transfer
 * normally comes back within milliseconds; the margin is longer than a host
 * controller's own command timeout (5 s on xHCI). A transfer that has not come
 * back by then has lost its completion (usbfs drops a completion whose copy to
 * user memory faults), and the device is wedged: kept for the life of the
 * process, with no further USB I/O. */
#ifndef AIRSPY_DRAIN_TIMEOUT_MS
#define AIRSPY_DRAIN_TIMEOUT_MS 6000
#endif

/* Past that deadline the drain keeps taking what already came back, in
 * polls of at most 1 ms, for this much longer and no longer, before it takes
 * a completion as lost: the thread that handles events may have been held
 * past the deadline while a backlog sat ready (usbfs reaps 26 URBs per
 * handle per pass, interleaved across transfers, and a transfer without
 * scatter-gather is one URB per 16 KiB). The window is time, not passes, so
 * traffic that keeps completing cannot stretch it. A thread held for longer
 * than the deadline plus this window can still make a healthy device read
 * as wedged: the limit of this bound. */
#ifndef AIRSPY_DRAIN_LATE_MS
#define AIRSPY_DRAIN_LATE_MS 500
#endif

/* Runs where a call was refused the teardown, before it returns; empty
 * unless a test holds the call there. */
#ifndef AIRSPY_TEARDOWN_REFUSED
#define AIRSPY_TEARDOWN_REFUSED()
#endif

/* milliseconds on a monotonic clock */
#ifdef _WIN32
static long long airspy_now_ms(void)
{
	return (long long)GetTickCount64();
}
#else
#include <time.h>
static long long airspy_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#endif

static void airspy_sleep_ms(void)
{
#ifdef _WIN32
	Sleep(1);
#else
	usleep(1000);
#endif
}

#include "airspy.h"
#include "iqconverter_float.h"
#include "iqconverter_int16.h"
#include "filters.h"

#ifndef bool
typedef int bool;
#define true 1
#define false 0
#endif

#define PACKET_SIZE (12)
#define UNPACKED_SIZE (16)
#define RAW_BUFFER_COUNT (8)

#ifdef AIRSPY_BIG_ENDIAN
#define TO_LE(x) __builtin_bswap32(x)
#else
#define TO_LE(x) x
#endif

#define SAMPLE_RESOLUTION 12
#define SAMPLE_ENCAPSULATION 16

#define SAMPLE_SHIFT (SAMPLE_ENCAPSULATION - SAMPLE_RESOLUTION)
#define SAMPLE_SCALE (1.0f / (1 << (15 - SAMPLE_SHIFT)))

#define SERIAL_NUMBER_UNUSED (0ULL)
#define FILE_DESCRIPTOR_UNUSED (-1)

#define USB_PRODUCT_ID (2)
#define STR_DESCRIPTOR_SIZE (250)

#define MIN_SAMPLERATE_BY_VALUE (1000000)
#define SAMPLE_TYPE_IS_IQ(x) ((x) == AIRSPY_SAMPLE_FLOAT32_IQ || (x) == AIRSPY_SAMPLE_INT16_IQ)

#define LIBUSB_CTRL_TIMEOUT_MS (500)

typedef struct {
	uint32_t freq_hz;
} set_freq_params_t;

typedef struct airspy_device
{
	libusb_context* usb_context;
	libusb_device_handle* usb_device;
	struct libusb_transfer** transfers;
	airspy_sample_block_cb_fn callback;
	shared_int streaming;
	shared_int stop_requested;
	pthread_t transfer_thread;
	pthread_t consumer_thread;
	bool transfer_thread_running;
	bool consumer_thread_running;
	pthread_cond_t consumer_cv;
	pthread_mutex_t consumer_mp;
	uint32_t supported_samplerate_count;
	uint32_t *supported_samplerates;
	uint32_t transfer_count;
	uint32_t buffer_size;
	/* transfers libusb still owns (submitted, not called back for good);
	 * a callback runs on whichever thread handles events */
	shared_int transfers_outstanding;
	/* callbacks running now, each counted from its start to its last
	 * touch of the device */
	shared_int callbacks_active;
	/* sticky: a transfer never came back, so the device, its transfers
	 * and buffers, its libusb handle and context are kept for the life of
	 * the process and see no further USB I/O */
	shared_int wedged;
	shared_int kept;
	struct airspy_device* kept_next;
	/* the consumer thread has finished (set by it, last) */
	shared_int consumer_done;
	/* TEARDOWN_OWNED: a stop, close, start, packing change or filter
	 * change from outside the stream's threads owns the threads' teardown
	 * and the transfers now, and another one meanwhile answers
	 * AIRSPY_ERROR_BUSY; TEARDOWN_WEDGED: the device is known wedged */
	shared_int teardown_owner;
	uint32_t dropped_buffers;
	uint32_t dropped_buffers_queue[RAW_BUFFER_COUNT];
	uint16_t *received_samples_queue[RAW_BUFFER_COUNT];
	volatile int received_samples_queue_head;
	volatile int received_samples_queue_tail;
	volatile int received_buffer_count;
	void *output_buffer;
	uint16_t *unpacked_samples;
	bool packing_enabled;
	iqconverter_float_t *cnv_f;
	iqconverter_int16_t *cnv_i;
	void* ctx;
	enum airspy_sample_type sample_type;
} airspy_device_t;

static const uint16_t airspy_usb_vid = 0x1d50;
static const uint16_t airspy_usb_pid = 0x60a1;

#define STR_PREFIX_SERIAL_AIRSPY_SIZE (10)

#define SERIAL_AIRSPY_EXPECTED_SIZE (26)

#define GAIN_COUNT (22)

uint8_t airspy_linearity_vga_gains[GAIN_COUNT] = { 13, 12, 11, 11, 11, 11, 11, 10, 10, 10, 10, 10, 10, 10, 10, 10, 9, 8, 7, 6, 5, 4 };
uint8_t airspy_linearity_mixer_gains[GAIN_COUNT] = { 12, 12, 11, 9, 8, 7, 6, 6, 5, 0, 0, 1, 0, 0, 2, 2, 1, 1, 1, 1, 0, 0 };
uint8_t airspy_linearity_lna_gains[GAIN_COUNT] = { 14, 14, 14, 13, 12, 10, 9, 9, 8, 9, 8, 6, 5, 3, 1, 0, 0, 0, 0, 0, 0, 0 };
uint8_t airspy_sensitivity_vga_gains[GAIN_COUNT] = { 13, 12, 11, 10, 9, 8, 7, 6, 5, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4, 4 };
uint8_t airspy_sensitivity_mixer_gains[GAIN_COUNT] = { 12, 12, 12, 12, 11, 10, 10, 9, 9, 8, 7, 4, 4, 4, 3, 2, 2, 1, 0, 0, 0, 0 };
uint8_t airspy_sensitivity_lna_gains[GAIN_COUNT] = { 14, 14, 14, 14, 14, 14, 14, 14, 14, 13, 12, 12, 9, 9, 8, 7, 6, 5, 3, 2, 1, 0 };

#define TEARDOWN_OWNED 1
#define TEARDOWN_WEDGED 2

/* Mark the device wedged, in the teardown word too, where a call refused
 * the teardown reads it without touching the device again. */
static void mark_wedged(airspy_device_t* device)
{
	int seen = shared_load(&device->teardown_owner);
	int found;

	shared_store(&device->wedged, 1);
	while ((seen & TEARDOWN_WEDGED) == 0)
	{
		found = shared_cas_seen(&device->teardown_owner, seen, seen | TEARDOWN_WEDGED);
		if (found == seen)
		{
			break;
		}
		seen = found;
	}
}

static int device_wedged(airspy_device_t* device)
{
	if (shared_load(&device->wedged))
	{
		return 1;
	}
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
	/* a control transfer that missed its deadline retired the handle */
	if (device->usb_device != NULL && libusb_device_handle_retired(device->usb_device))
	{
		mark_wedged(device);
		return 1;
	}
#endif
	return 0;
}

/* A wedge takes precedence over any other error. */
static int prefer_wedge(airspy_device_t* device, int result)
{
	return device_wedged(device) ? AIRSPY_ERROR_WEDGED : result;
}

/* Every wedged device, kept for the life of the process (and reachable, so
 * leak checkers do not report it), with running totals for the log line. */
#if defined(_MSC_VER)
static struct airspy_device* volatile kept_devices;

static void kept_push(struct airspy_device* device)
{
	struct airspy_device* head;

	do
	{
		head = kept_devices;
		device->kept_next = head;
	} while (InterlockedCompareExchangePointer((PVOID volatile*)&kept_devices, device, head) != head);
}
#else
static atomic_uintptr_t kept_devices;

static void kept_push(struct airspy_device* device)
{
	uintptr_t head = atomic_load(&kept_devices);

	do
	{
		device->kept_next = (struct airspy_device*)head;
	} while (!atomic_compare_exchange_weak(&kept_devices, &head, (uintptr_t)device));
}
#endif
static shared_int kept_count;
static shared_ll kept_bytes;

/* Mark the device wedged (retiring its libusb handle where libusb can) and
 * keep it, once, with everything it allocated. */
static void airspy_keep(airspy_device_t* device, const char* where)
{
	unsigned long long transfer_bytes = 0;
	unsigned long long queue_bytes = 0;
	unsigned long long output_bytes = 0;
	unsigned long long bytes;
	size_t sample_count;

	mark_wedged(device);
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
	if (device->usb_device != NULL)
	{
		libusb_retire_device_handle(device->usb_device);
	}
#endif
	if (!shared_cas(&device->kept, 0, 1))
	{
		return;
	}

	if (device->transfers != NULL)
	{
		sample_count = device->packing_enabled ? ((device->buffer_size / 2) * 4) / 3 : device->buffer_size / 2;
		transfer_bytes = (unsigned long long)device->transfer_count * device->buffer_size;
		queue_bytes = (unsigned long long)RAW_BUFFER_COUNT * device->buffer_size;
		output_bytes = (unsigned long long)sample_count * sizeof(float);
		if (device->packing_enabled)
		{
			output_bytes += (unsigned long long)sample_count * sizeof(uint16_t);
		}
	}
	bytes = transfer_bytes + queue_bytes + output_bytes + sizeof(*device);
	kept_push(device);
	shared_add(&kept_count, 1);
	fprintf(stderr, "airspy: receiver wedged (%s): a USB transfer never came back; keeping its %u transfers "
		"(%llu bytes of transfer buffers, %llu of sample queue, %llu of conversion output, %s packing) and the "
		"device, with its libusb handle and context, for the life of the process (%d receivers, %lld bytes of "
		"buffers and device state kept in all)\n",
		where, device->transfers != NULL ? device->transfer_count : 0, transfer_bytes, queue_bytes, output_bytes,
		device->packing_enabled ? "with" : "without", shared_load(&kept_count),
		shared_ll_add(&kept_bytes, (long long)bytes));
}

/* Every vendor request goes through here: a wedged device sees no further
 * USB I/O. */
static int airspy_control_transfer(airspy_device_t* device, uint8_t request_type, uint8_t request,
	uint16_t value, uint16_t index, unsigned char* data, uint16_t length, unsigned int timeout)
{
	if (device_wedged(device))
	{
		return LIBUSB_ERROR_IO;
	}
	return libusb_control_transfer(device->usb_device, request_type, request, value, index, data, length, timeout);
}

static int cancel_transfers(airspy_device_t* device)
{
	uint32_t transfer_index;

	/* no USB I/O on a wedged device */
	if (device_wedged(device))
	{
		return AIRSPY_ERROR_WEDGED;
	}

	if (device->transfers != NULL)
	{
		for (transfer_index = 0; transfer_index<device->transfer_count; transfer_index++)
		{
			if (device->transfers[transfer_index] != NULL)
			{
				libusb_cancel_transfer(device->transfers[transfer_index]);
			}
		}
		return AIRSPY_SUCCESS;
	}
	else {
		return AIRSPY_ERROR_OTHER;
	}
}

static int free_transfers(airspy_device_t* device)
{
	int i;
	uint32_t transfer_index;

	if (device->transfers != NULL)
	{
		// libusb_close() should free all transfers referenced from this array.
		for (transfer_index = 0; transfer_index < device->transfer_count; transfer_index++)
		{
			if (device->transfers[transfer_index] != NULL)
			{
				free(device->transfers[transfer_index]->buffer);
				libusb_free_transfer(device->transfers[transfer_index]);
				device->transfers[transfer_index] = NULL;
			}
		}
		free(device->transfers);
		device->transfers = NULL;

		if (device->output_buffer != NULL)
		{
			free(device->output_buffer);
			device->output_buffer = NULL;
		}

		if (device->unpacked_samples != NULL)
		{
			free(device->unpacked_samples);
			device->unpacked_samples = NULL;
		}

		for (i = 0; i < RAW_BUFFER_COUNT; i++)
		{
			if (device->received_samples_queue[i] != NULL)
			{
				free(device->received_samples_queue[i]);
				device->received_samples_queue[i] = NULL;
			}
		}
	}

	return AIRSPY_SUCCESS;
}

static int allocate_transfers(airspy_device_t* const device)
{
	int i;
	size_t sample_count;
	uint32_t transfer_index;

	if (device->transfers == NULL)
	{
		for (i = 0; i < RAW_BUFFER_COUNT; i++)
		{
			device->received_samples_queue[i] = (uint16_t *)malloc(device->buffer_size);
			if (device->received_samples_queue[i] == NULL)
			{
				return AIRSPY_ERROR_NO_MEM;
			}

			memset(device->received_samples_queue[i], 0, device->buffer_size);
		}

		if (device->packing_enabled)
		{
			sample_count = ((device->buffer_size / 2) * 4) / 3;
		}
		else
		{
			sample_count = device->buffer_size / 2;
		}

		device->output_buffer = (float *)malloc(sample_count * sizeof(float));
		if (device->output_buffer == NULL)
		{
			return AIRSPY_ERROR_NO_MEM;
		}

		if (device->packing_enabled)
		{
			device->unpacked_samples = (uint16_t*)malloc(sample_count * sizeof(uint16_t));
			if (device->unpacked_samples == NULL)
			{
				return AIRSPY_ERROR_NO_MEM;
			}
		}

		device->transfers = (struct libusb_transfer**) calloc(device->transfer_count, sizeof(struct libusb_transfer));
		if (device->transfers == NULL)
		{
			return AIRSPY_ERROR_NO_MEM;
		}

		for (transfer_index = 0; transfer_index<device->transfer_count; transfer_index++)
		{
			device->transfers[transfer_index] = libusb_alloc_transfer(0);
			if (device->transfers[transfer_index] == NULL)
			{
				return AIRSPY_ERROR_LIBUSB;
			}

			libusb_fill_bulk_transfer(
				device->transfers[transfer_index],
				device->usb_device,
				0,
				(unsigned char*)malloc(device->buffer_size),
				device->buffer_size,
				NULL,
				device,
				0
				);

			if (device->transfers[transfer_index]->buffer == NULL)
			{
				return AIRSPY_ERROR_NO_MEM;
			}
		}
		return AIRSPY_SUCCESS;
	}
	else
	{
		return AIRSPY_ERROR_BUSY;
	}
}

static int prepare_transfers(airspy_device_t* device, const uint_fast8_t endpoint_address, libusb_transfer_cb_fn callback)
{
	int error;
	uint32_t transfer_index;
	if (device->transfers != NULL)
	{
		/* Every transfer takes its slot before it is submitted, so the count
		 * cannot reach zero while the rest are still going out. */
		shared_store(&device->transfers_outstanding, (int)device->transfer_count);

		for (transfer_index = 0; transfer_index<device->transfer_count; transfer_index++)
		{
			device->transfers[transfer_index]->endpoint = endpoint_address;
			device->transfers[transfer_index]->callback = callback;

			error = libusb_submit_transfer(device->transfers[transfer_index]);
			if (error != 0)
			{
				/* this transfer and the ones never submitted give their
				 * slots back */
				shared_add(&device->transfers_outstanding, -(int)(device->transfer_count - transfer_index));
				return AIRSPY_ERROR_LIBUSB;
			}
		}
		return AIRSPY_SUCCESS;
	}
	else {
		// This shouldn't happen.
		return AIRSPY_ERROR_OTHER;
	}
}

static void convert_samples_int16(uint16_t *src, int16_t *dest, int count)
{
	int i;
	for (i = 0; i < count; i += 4)
	{
		dest[i + 0] = (src[i + 0] - 2048) << SAMPLE_SHIFT;
		dest[i + 1] = (src[i + 1] - 2048) << SAMPLE_SHIFT;
		dest[i + 2] = (src[i + 2] - 2048) << SAMPLE_SHIFT;
		dest[i + 3] = (src[i + 3] - 2048) << SAMPLE_SHIFT;
	}
}

static void convert_samples_float(uint16_t *src, float *dest, int count)
{
	int i;
	for (i = 0; i < count; i += 4)
	{
		dest[i + 0] = (src[i + 0] - 2048) * SAMPLE_SCALE;
		dest[i + 1] = (src[i + 1] - 2048) * SAMPLE_SCALE;
		dest[i + 2] = (src[i + 2] - 2048) * SAMPLE_SCALE;
		dest[i + 3] = (src[i + 3] - 2048) * SAMPLE_SCALE;
	}
}

static inline void unpack_samples(uint32_t *input, uint16_t *output, int length)
{
	int i, j;

	for (i = 0, j = 0; j < length; i += 3, j += 8)
	{
		output[j + 0] = (input[i] >> 20) & 0xfff;
		output[j + 1] = (input[i] >> 8) & 0xfff;
		output[j + 2] = ((input[i] & 0xff) << 4) | ((input[i + 1] >> 28) & 0xf);
		output[j + 3] = ((input[i + 1] & 0xfff0000) >> 16);
		output[j + 4] = ((input[i + 1] & 0xfff0) >> 4);
		output[j + 5] = ((input[i + 1] & 0xf) << 8) | ((input[i + 2] & 0xff000000) >> 24);
		output[j + 6] = ((input[i + 2] >> 12) & 0xfff);
		output[j + 7] = ((input[i + 2] & 0xfff));
	}
}

/* The device whose consumer or transfer thread this is, if any: a call from
 * one of them (a sample callback, say) must not reap the stream it runs in,
 * since that would join the calling thread itself. */
#if defined(_MSC_VER)
#define AIRSPY_THREAD_LOCAL __declspec(thread)
#else
#define AIRSPY_THREAD_LOCAL _Thread_local
#endif
static AIRSPY_THREAD_LOCAL airspy_device_t* io_consumer_device;
static AIRSPY_THREAD_LOCAL airspy_device_t* io_transfer_device;

static int on_io_thread(airspy_device_t* device)
{
	return io_consumer_device == device || io_transfer_device == device;
}

static int device_wedged(airspy_device_t* device);

/* Take the teardown for this call, or the answer for a caller that cannot
 * have it, the wedge in preference, else busy. On the stream's own threads,
 * which never own it (a reap there would join the calling thread), the
 * device is still there: a teardown from another thread joins them before
 * it frees anything. A call refused because another caller owns it answers
 * from the word it found alone and touches the device no more, since that
 * owner may be a close that frees it; the wedge is then the one the word
 * holds. */
static int take_teardown(airspy_device_t* device)
{
	int seen;
	int found;

	if (on_io_thread(device))
	{
		return device_wedged(device) ? AIRSPY_ERROR_WEDGED : AIRSPY_ERROR_BUSY;
	}
	seen = shared_load(&device->teardown_owner);
	while ((seen & TEARDOWN_OWNED) == 0)
	{
		found = shared_cas_seen(&device->teardown_owner, seen, seen | TEARDOWN_OWNED);
		if (found == seen)
		{
			return AIRSPY_SUCCESS;
		}
		seen = found;
	}
	AIRSPY_TEARDOWN_REFUSED();
	return (seen & TEARDOWN_WEDGED) ? AIRSPY_ERROR_WEDGED : AIRSPY_ERROR_BUSY;
}

static void give_teardown(airspy_device_t* device)
{
	int seen = shared_load(&device->teardown_owner);
	int found;

	for (;;)
	{
		found = shared_cas_seen(&device->teardown_owner, seen, seen & ~TEARDOWN_OWNED);
		if (found == seen)
		{
			return;
		}
		seen = found;
	}
}

static int stop_rx_owned(airspy_device_t* device);

static void* consumer_threadproc(void *arg)
{
	int sample_count;
	uint16_t* input_samples;
	uint32_t dropped_buffers;
	airspy_device_t* device = (airspy_device_t*)arg;
	airspy_transfer_t transfer;

	io_consumer_device = device;

#ifdef _WIN32

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

#endif

	pthread_mutex_lock(&device->consumer_mp);

	while (shared_load(&device->streaming) && !shared_load(&device->stop_requested))
	{
		while (device->received_buffer_count == 0 && shared_load(&device->streaming) && !shared_load(&device->stop_requested))
		{
			pthread_cond_wait(&device->consumer_cv, &device->consumer_mp);
		}
		if (!shared_load(&device->streaming) || shared_load(&device->stop_requested))
		{
			break;
		}

		input_samples = device->received_samples_queue[device->received_samples_queue_tail];
		dropped_buffers = device->dropped_buffers_queue[device->received_samples_queue_tail];
		device->received_samples_queue_tail = (device->received_samples_queue_tail + 1) & (RAW_BUFFER_COUNT - 1);

		pthread_mutex_unlock(&device->consumer_mp);

		if (device->packing_enabled)
		{
			sample_count = ((device->buffer_size / 2) * 4) / 3;

			if (device->sample_type != AIRSPY_SAMPLE_RAW)
			{
				unpack_samples((uint32_t*)input_samples, device->unpacked_samples, sample_count);

				input_samples = device->unpacked_samples;
			}
		}
		else
		{
			sample_count = device->buffer_size / 2;
		}

		switch (device->sample_type)
		{
		case AIRSPY_SAMPLE_FLOAT32_IQ:
			convert_samples_float(input_samples, (float *)device->output_buffer, sample_count);
			iqconverter_float_process(device->cnv_f, (float *) device->output_buffer, sample_count);
			sample_count /= 2;
			transfer.samples = device->output_buffer;
			break;

		case AIRSPY_SAMPLE_FLOAT32_REAL:
			convert_samples_float(input_samples, (float *)device->output_buffer, sample_count);
			transfer.samples = device->output_buffer;
			break;

		case AIRSPY_SAMPLE_INT16_IQ:
			convert_samples_int16(input_samples, (int16_t *)device->output_buffer, sample_count);
			iqconverter_int16_process(device->cnv_i, (int16_t *) device->output_buffer, sample_count);
			sample_count /= 2;
			transfer.samples = device->output_buffer;
			break;

		case AIRSPY_SAMPLE_INT16_REAL:
			convert_samples_int16(input_samples, (int16_t *)device->output_buffer, sample_count);
			transfer.samples = device->output_buffer;
			break;

		case AIRSPY_SAMPLE_UINT16_REAL:
		case AIRSPY_SAMPLE_RAW:
			transfer.samples = input_samples;
			break;

		case AIRSPY_SAMPLE_END:
			// Just to shut GCC's moaning
			break;
		}

		transfer.device = device;
		transfer.ctx = device->ctx;
		transfer.sample_count = sample_count;
		transfer.sample_type = device->sample_type;
		transfer.dropped_samples = (uint64_t) dropped_buffers * (uint64_t) sample_count;

		if (device->callback(&transfer) != 0)
		{
			shared_store(&device->streaming, false);
		}

		pthread_mutex_lock(&device->consumer_mp);
		device->received_buffer_count--;
	}

	shared_store(&device->streaming, false);

	pthread_mutex_unlock(&device->consumer_mp);

	/* the consumer's last touch of the device: a stop waiting for it to
	 * leave the application's callback may join it now */
	shared_store(&device->consumer_done, 1);

	return NULL;
}

/* A transfer is back for good: called back and not resubmitted. A stop may
 * free the transfers once this count and the active count are both zero. */
static void transfer_returned(airspy_device_t* device)
{
	shared_add(&device->transfers_outstanding, -1);
}

static void transfer_callback_body(airspy_device_t* device, struct libusb_transfer* usb_transfer);

static void airspy_libusb_transfer_callback(struct libusb_transfer* usb_transfer)
{
	airspy_device_t* device = (airspy_device_t*)usb_transfer->user_data;

	/* Active from here to the last touch of the device. A drain marks a
	 * wedge before it reads this count, and the body reads the wedge after
	 * this, so either the drain waits for this callback or the callback
	 * queues nothing. */
	shared_add(&device->callbacks_active, 1);
	transfer_callback_body(device, usb_transfer);
	shared_add(&device->callbacks_active, -1);
}

static void transfer_callback_body(airspy_device_t* device, struct libusb_transfer* usb_transfer)
{
	uint16_t *temp;

	if (!shared_load(&device->streaming) || shared_load(&device->stop_requested) || shared_load(&device->wedged))
	{
		transfer_returned(device);
		return;
	}

	if (usb_transfer->status == LIBUSB_TRANSFER_COMPLETED && usb_transfer->actual_length == usb_transfer->length)
	{
		pthread_mutex_lock(&device->consumer_mp);

		if (device->received_buffer_count < RAW_BUFFER_COUNT)
		{
			temp = device->received_samples_queue[device->received_samples_queue_head];
			device->received_samples_queue[device->received_samples_queue_head] = (uint16_t *)usb_transfer->buffer;
			usb_transfer->buffer = (uint8_t *)temp;

			device->dropped_buffers_queue[device->received_samples_queue_head] = device->dropped_buffers;
			device->dropped_buffers = 0;
			
			device->received_samples_queue_head = (device->received_samples_queue_head + 1) & (RAW_BUFFER_COUNT - 1);
			device->received_buffer_count++;

			pthread_cond_signal(&device->consumer_cv);
		}
		else
		{
			device->dropped_buffers++;
		}

		pthread_mutex_unlock(&device->consumer_mp);

		if (libusb_submit_transfer(usb_transfer) != 0)
		{
			shared_store(&device->streaming, false);
			transfer_returned(device);
		}
	}
	else
	{
		shared_store(&device->streaming, false);
		transfer_returned(device);
	}
}

static void* transfer_threadproc(void* arg)
{
	airspy_device_t* device = (airspy_device_t*)arg;
	int error;
	struct timeval timeout = { 0, 500000 };

	io_transfer_device = device;

#ifdef _WIN32

	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

#endif

	while (shared_load(&device->streaming) && !shared_load(&device->stop_requested))
	{
		/* A control transfer that missed its deadline retired the
		 * handle: nothing of this stream comes back any more. */
		if (device_wedged(device))
		{
			break;
		}
		error = libusb_handle_events_timeout_completed(device->usb_context, &timeout, NULL);
		if (error < 0)
		{
			if (error != LIBUSB_ERROR_INTERRUPTED)
				shared_store(&device->streaming, false);
		}
	}
	
	shared_store(&device->streaming, false);

	return NULL;
}

/* libusb calls a cancelled transfer back later, and owns it and its buffer
 * until then: wait for every callback (and for every callback to finish)
 * before anything frees or resubmits a transfer. Each pass cancels again, in
 * case a callback on another thread resubmitted before it saw the stop; a
 * transfer that is not in flight only returns LIBUSB_ERROR_NOT_FOUND. At the
 * end of the late window (AIRSPY_DRAIN_LATE_MS past the deadline, itself
 * AIRSPY_DRAIN_TIMEOUT_MS from the stop's first cancellation) a completion is
 * taken as lost for good: the device is wedged and kept, and
 * AIRSPY_ERROR_WEDGED returned. The drain makes at least one poll, so what
 * came back while slow joins outlasted the window is still taken. */
static int wait_for_transfers(airspy_device_t* device, long long deadline)
{
	struct timeval timeout;
	long long left, now;
	long long late_end = deadline + AIRSPY_DRAIN_LATE_MS;
	int polled = 0;

	while (shared_load(&device->transfers_outstanding) > 0 || shared_load(&device->callbacks_active) > 0)
	{
		if (device_wedged(device))
		{
			break;
		}
		now = airspy_now_ms();
		if (polled && now >= late_end)
		{
			break;
		}
		left = deadline - now;
		if (left < 1)
		{
			left = now < late_end ? 1 : 0;
		}
		if (left > 500)
		{
			left = 500;
		}
		timeout.tv_sec = (long)(left / 1000);
		timeout.tv_usec = (long)(left % 1000) * 1000;

		cancel_transfers(device);
		if (libusb_handle_events_timeout_completed(device->usb_context, &timeout, NULL) < 0)
		{
			/* a poll that keeps failing must not spin */
			airspy_sleep_ms();
		}
		polled = 1;
	}

	if (shared_load(&device->transfers_outstanding) > 0 || shared_load(&device->callbacks_active) > 0 || device_wedged(device))
	{
		/* Wedged: nothing is freed, and no USB I/O follows. A callback
		 * under way finishes first. */
		airspy_keep(device, "the transfer drain");
		while (shared_load(&device->callbacks_active) > 0)
		{
			airspy_sleep_ms();
		}
		return AIRSPY_ERROR_WEDGED;
	}
	return AIRSPY_SUCCESS;
}

/* A wedge removes USB I/O only: the stop still closes callback admission,
 * wakes and joins both threads (the consumer calls the application), so no
 * sample callback runs once it returns. The drain's deadline runs from the
 * first cancellation here, through the joins: a consumer slow to return
 * delays the stop's return, not its deadline. */
/* While a consumer slow to leave the application's callback finishes, the
 * stop drains the cancelled transfers on its own thread, within the same
 * deadline and late window, so what comes back meanwhile is taken however
 * long the consumer takes; the consumer is still joined afterwards. If the
 * window ends with a transfer still out, the drain is decided there: the
 * device is wedged and kept, and nothing that completes after the window
 * reopens that. Returns AIRSPY_ERROR_WEDGED when it decided so. */
static int drain_while_consumer_runs(airspy_device_t* device, long long deadline)
{
	struct timeval timeout;
	long long left, now;
	long long late_end = deadline + AIRSPY_DRAIN_LATE_MS;
	int result = AIRSPY_SUCCESS;

	while (!shared_load(&device->consumer_done))
	{
		if (result == AIRSPY_SUCCESS &&
			(shared_load(&device->transfers_outstanding) > 0 || shared_load(&device->callbacks_active) > 0))
		{
			now = airspy_now_ms();
			if (device_wedged(device) || now >= late_end)
			{
				airspy_keep(device, "the transfer drain");
				result = AIRSPY_ERROR_WEDGED;
				continue;
			}
			left = deadline - now;
			if (left < 1)
			{
				left = 1;
			}
			if (left > 10)
			{
				left = 10;
			}
			timeout.tv_sec = 0;
			timeout.tv_usec = (long)left * 1000;

			cancel_transfers(device);
			if (libusb_handle_events_timeout_completed(device->usb_context, &timeout, NULL) < 0)
			{
				/* a poll that keeps failing must not spin */
				airspy_sleep_ms();
			}
		}
		else
		{
			airspy_sleep_ms();
		}
	}
	return result;
}

static int kill_io_threads(airspy_device_t* device)
{
	int result = AIRSPY_SUCCESS;
	long long deadline;

	if (shared_load(&device->stop_requested))
	{
		deadline = airspy_now_ms() + AIRSPY_DRAIN_TIMEOUT_MS;
		shared_store(&device->stop_requested, false);
		shared_store(&device->streaming, false);
		cancel_transfers(device);

		pthread_mutex_lock(&device->consumer_mp);
		pthread_cond_signal(&device->consumer_cv);
		pthread_mutex_unlock(&device->consumer_mp);

		/* A thread is let go only once it is joined. A stop from the
		 * stream's own thread (a sample callback stopping its stream)
		 * never joins that thread: it stays owned, and a later stop or
		 * close from another thread joins it before anything is freed. */
		if (device->transfer_thread_running && io_transfer_device != device) {
		    if (pthread_join(device->transfer_thread, NULL) == 0)
		        device->transfer_thread_running = false;
		}
		if (device->consumer_thread_running && io_consumer_device != device) {
		    result = drain_while_consumer_runs(device, deadline);
		    if (pthread_join(device->consumer_thread, NULL) == 0)
		        device->consumer_thread_running = false;
		}

		/* a drain decided while the consumer ran is not reopened */
		if (result == AIRSPY_ERROR_WEDGED)
		{
			while (shared_load(&device->callbacks_active) > 0)
			{
				airspy_sleep_ms();
			}
		}
		else
		{
			result = wait_for_transfers(device, deadline);
		}
	}

	return result;
}

/* A stream that ended by itself (a failed transfer or event poll, or the
 * sample callback asking to stop) leaves its threads to join, and transfers
 * that may still be in flight: reap it as a stop would. Returns the drain's
 * result: AIRSPY_ERROR_WEDGED means nothing may be freed or resubmitted. */
static int reap_ended_stream(airspy_device_t* device)
{
	shared_store(&device->stop_requested, true);
	return kill_io_threads(device);
}

static int create_io_threads(airspy_device_t* device, airspy_sample_block_cb_fn callback)
{
	int result;
	pthread_attr_t attr;

	if (!shared_load(&device->streaming) && !shared_load(&device->stop_requested))
	{
		device->callback = callback;
		shared_store(&device->streaming, true);

		result = prepare_transfers(device, LIBUSB_ENDPOINT_IN | 1, (libusb_transfer_cb_fn)airspy_libusb_transfer_callback);
		if (result != AIRSPY_SUCCESS)
		{
			/* the transfers already submitted are in flight: take them
			 * back, so the failed start leaves the device idle */
			if (reap_ended_stream(device) == AIRSPY_ERROR_WEDGED)
			{
				return AIRSPY_ERROR_WEDGED;
			}
			return result;
		}

		device->received_samples_queue_head = 0;
		device->received_samples_queue_tail = 0;
		device->received_buffer_count = 0;

		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

		shared_store(&device->consumer_done, 0);
		result = pthread_create(&device->consumer_thread, &attr, consumer_threadproc, device);
		if (result != 0)
		{
			pthread_attr_destroy(&attr);
			if (reap_ended_stream(device) == AIRSPY_ERROR_WEDGED)
			{
				return AIRSPY_ERROR_WEDGED;
			}
			return AIRSPY_ERROR_THREAD;
		}
		device->consumer_thread_running = true;

		result = pthread_create(&device->transfer_thread, &attr, transfer_threadproc, device);
		if (result != 0)
		{
			pthread_attr_destroy(&attr);
			if (reap_ended_stream(device) == AIRSPY_ERROR_WEDGED)
			{
				return AIRSPY_ERROR_WEDGED;
			}
			return AIRSPY_ERROR_THREAD;
		}
		device->transfer_thread_running = true;

		pthread_attr_destroy(&attr);
	}
	else {
		return AIRSPY_ERROR_BUSY;
	}

	return AIRSPY_SUCCESS;
}

static void airspy_open_exit(airspy_device_t* device)
{
	if (device->usb_device != NULL)
	{
		libusb_release_interface(device->usb_device, 0);
		libusb_close(device->usb_device);
		device->usb_device = NULL;
	}
	libusb_exit(device->usb_context);
	device->usb_context = NULL;
}

static void airspy_open_device(airspy_device_t* device,
	int* ret,
	uint16_t vid,
	uint16_t pid,
	uint64_t serial_number_val)
{
	int i;
	int result;
	libusb_device_handle** libusb_dev_handle;
	int serial_number_len;
	libusb_device_handle* dev_handle;
	libusb_device *dev;
	libusb_device** devices = NULL;

	ssize_t cnt;
	int serial_descriptor_index;
	struct libusb_device_descriptor device_descriptor;
	unsigned char serial_number[SERIAL_AIRSPY_EXPECTED_SIZE + 1];

	libusb_dev_handle = &device->usb_device;
	*libusb_dev_handle = NULL;

	cnt = libusb_get_device_list(device->usb_context, &devices);
	if (cnt < 0)
	{
		*ret = AIRSPY_ERROR_NOT_FOUND;
		return;
	}

	i = 0;
	while ((dev = devices[i++]) != NULL)
	{
		libusb_get_device_descriptor(dev, &device_descriptor);

		if ((device_descriptor.idVendor == vid) &&
			(device_descriptor.idProduct == pid))
		{
			if (serial_number_val != SERIAL_NUMBER_UNUSED)
			{
				serial_descriptor_index = device_descriptor.iSerialNumber;
				if (serial_descriptor_index > 0)
				{
					if (libusb_open(dev, libusb_dev_handle) != 0)
					{
						*libusb_dev_handle = NULL;
						continue;
					}
					dev_handle = *libusb_dev_handle;
					serial_number_len = libusb_get_string_descriptor_ascii(dev_handle,
						serial_descriptor_index,
						serial_number,
						sizeof(serial_number));
#ifdef LIBUSB_HAS_RETIRE_DEVICE_HANDLE
					/* the serial read never came back: libusb keeps the
					 * retired handle and its context, and so does the open */
					if (libusb_device_handle_retired(dev_handle))
					{
						*libusb_dev_handle = NULL;
						libusb_free_device_list(devices, 1);
						*ret = AIRSPY_ERROR_WEDGED;
						return;
					}
#endif
					if (serial_number_len == SERIAL_AIRSPY_EXPECTED_SIZE)
					{
						uint64_t serial = 0;
						// use same code to determine device's serial number as in airspy_list_devices()
						{
							char *start, *end;

							serial_number[SERIAL_AIRSPY_EXPECTED_SIZE] = 0;
							start = (char*)(serial_number + STR_PREFIX_SERIAL_AIRSPY_SIZE);
							end = NULL;
							serial = strtoull(start, &end, 16);
						}

						if (serial == serial_number_val)
						{
#ifdef __linux__
							/* Check whether a kernel driver is attached to interface #0. If so, we'll
							* need to detach it.
							*/
							if (libusb_kernel_driver_active(dev_handle, 0))
							{
								libusb_detach_kernel_driver(dev_handle, 0);
							}
#endif
							result = libusb_set_configuration(dev_handle, 1);
							if (result != 0)
							{
								libusb_close(dev_handle);
								*libusb_dev_handle = NULL;
								continue;
							}
							result = libusb_claim_interface(dev_handle, 0);
							if (result != 0)
							{
								libusb_close(dev_handle);
								*libusb_dev_handle = NULL;
								continue;
							}
							break;
						}
						else
						{
							libusb_close(dev_handle);
							*libusb_dev_handle = NULL;
							continue;
						}
					}
					else
					{
						libusb_close(dev_handle);
						*libusb_dev_handle = NULL;
						continue;
					}
				}
			}
			else
			{
				if (libusb_open(dev, libusb_dev_handle) == 0)
				{
					dev_handle = *libusb_dev_handle;
#ifdef __linux__
					/* Check whether a kernel driver is attached to interface #0. If so, we'll
					* need to detach it.
					*/
					if (libusb_kernel_driver_active(dev_handle, 0))
					{
						libusb_detach_kernel_driver(dev_handle, 0);
					}
#endif
					result = libusb_set_configuration(dev_handle, 1);
					if (result != 0)
					{
						libusb_close(dev_handle);
						*libusb_dev_handle = NULL;
						continue;
					}
					result = libusb_claim_interface(dev_handle, 0);
					if (result != 0)
					{
						libusb_close(dev_handle);
						*libusb_dev_handle = NULL;
						continue;
					}
					break;
				}
			}
		}
	}
	libusb_free_device_list(devices, 1);

	dev_handle = device->usb_device;
	if (dev_handle == NULL)
	{
		*ret = AIRSPY_ERROR_NOT_FOUND;
		return;
	}

	*ret = AIRSPY_SUCCESS;
	return;
}

static void airspy_open_device_fd(airspy_device_t* device,
	int* ret,
	int fd)
{
	int result = -1;

#ifdef __ANDROID__
	result = libusb_wrap_sys_device(device->usb_context, (intptr_t)fd, &device->usb_device);
#else
	device->usb_device = NULL;
	*ret = AIRSPY_ERROR_UNSUPPORTED;
	return;
#endif

	if (result != 0 || device->usb_device == NULL)
	{
		*ret = AIRSPY_ERROR_LIBUSB;
		return;
	}

#ifdef __linux__
	/* Check whether a kernel driver is attached to interface #0. If so, we'll
	* need to detach it.
	*/
	if (libusb_kernel_driver_active(device->usb_device, 0))
	{
		libusb_detach_kernel_driver(device->usb_device, 0);
	}
#endif

	result = libusb_set_configuration(device->usb_device, 1);
	if (result != 0)
	{
		libusb_close(device->usb_device);
		device->usb_device = NULL;
		*ret = AIRSPY_ERROR_LIBUSB;
		return;
	}

	result = libusb_claim_interface(device->usb_device, 0);
	if (result != 0)
	{
		libusb_close(device->usb_device);
		device->usb_device = NULL;
		*ret = AIRSPY_ERROR_LIBUSB;
		return;
	}

	*ret = AIRSPY_SUCCESS;
	return;
}

static int airspy_read_samplerates_from_fw(struct airspy_device* device, uint32_t* buffer, const uint32_t len)
{
	int result;

	result = airspy_control_transfer(
		device,
		LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		AIRSPY_GET_SAMPLERATES,
		0,
		len,
		(unsigned char*)buffer,
		(len > 0 ? len : 1) * sizeof(uint32_t),
		LIBUSB_CTRL_TIMEOUT_MS);

	if (result < 1)
	{
		return AIRSPY_ERROR_OTHER;
	}

	return AIRSPY_SUCCESS;
}

static int airspy_open_init(airspy_device_t** device, uint64_t serial_number, int fd)
{
	airspy_device_t* lib_device;
	int libusb_error;
	int result;

	*device = NULL;

	lib_device = (airspy_device_t*)calloc(1, sizeof(airspy_device_t));
	if (lib_device == NULL)
	{
		return AIRSPY_ERROR_NO_MEM;
	}

#ifdef __ANDROID__
	// LibUSB does not support device discovery on android
	libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY, NULL);
#endif

	libusb_error = libusb_init(&lib_device->usb_context);
	if (libusb_error != 0)
	{
		free(lib_device);
		return AIRSPY_ERROR_LIBUSB;
	}

	if (fd == FILE_DESCRIPTOR_UNUSED) {
		airspy_open_device(lib_device,
			&result,
			airspy_usb_vid,
			airspy_usb_pid,
			serial_number);
	}
	else {
		airspy_open_device_fd(lib_device,
			&result,
			fd);
	}

	if (lib_device->usb_device == NULL)
	{
		if (result == AIRSPY_ERROR_WEDGED)
		{
			/* kept with its context: a transfer of it never came back */
			airspy_keep(lib_device, "open");
			return result;
		}
		libusb_exit(lib_device->usb_context);
		free(lib_device);
		return result;
	}

	lib_device->transfers = NULL;
	lib_device->callback = NULL;
	lib_device->transfer_count = 16;
	lib_device->buffer_size = 262144;
	lib_device->packing_enabled = false;
	shared_store(&lib_device->streaming, false);
	shared_store(&lib_device->stop_requested, false);
	shared_store(&lib_device->teardown_owner, 0);
	lib_device->sample_type = AIRSPY_SAMPLE_FLOAT32_IQ;

	result = airspy_read_samplerates_from_fw(lib_device, &lib_device->supported_samplerate_count, 0);
	if (result == AIRSPY_SUCCESS)
	{
		lib_device->supported_samplerates = (uint32_t *) malloc(lib_device->supported_samplerate_count * sizeof(uint32_t));
		result = airspy_read_samplerates_from_fw(lib_device, lib_device->supported_samplerates, lib_device->supported_samplerate_count);
		if (result != AIRSPY_SUCCESS)
		{
			free(lib_device->supported_samplerates);
		}
	}

	if (result != AIRSPY_SUCCESS)
	{
		lib_device->supported_samplerate_count = 2;
		lib_device->supported_samplerates = (uint32_t *) malloc(lib_device->supported_samplerate_count * sizeof(uint32_t));
		lib_device->supported_samplerates[0] = 10000000;
		lib_device->supported_samplerates[1] = 2500000;
	}

	airspy_set_packing(lib_device, 0);

	/* A control transfer that missed its deadline retired the handle: the
	 * device is kept, as close would keep it, and never freed. */
	if (device_wedged(lib_device))
	{
		airspy_keep(lib_device, "open");
		return AIRSPY_ERROR_WEDGED;
	}

	result = allocate_transfers(lib_device);
	if (result != 0)
	{
		airspy_open_exit(lib_device);
		free(lib_device->supported_samplerates);
		free(lib_device);
		return AIRSPY_ERROR_NO_MEM;
	}

	lib_device->cnv_f = iqconverter_float_create(HB_KERNEL_FLOAT, HB_KERNEL_FLOAT_LEN);
	lib_device->cnv_i = iqconverter_int16_create(HB_KERNEL_INT16, HB_KERNEL_INT16_LEN);

	pthread_cond_init(&lib_device->consumer_cv, NULL);
	pthread_mutex_init(&lib_device->consumer_mp, NULL);

	*device = lib_device;

	return AIRSPY_SUCCESS;
}

#ifdef __cplusplus
extern "C"
{
#endif

	void ADDCALL airspy_lib_version(airspy_lib_version_t* lib_version)
	{
		lib_version->major_version = AIRSPY_VER_MAJOR;
		lib_version->minor_version = AIRSPY_VER_MINOR;
		lib_version->revision = AIRSPY_VER_REVISION;
	}

	/* airspy_init() deprecated */
	int ADDCALL airspy_init(void)
	{
		return AIRSPY_SUCCESS;
	}

	/* airspy_exit() deprecated */
	int ADDCALL airspy_exit(void)
	{
		return AIRSPY_SUCCESS;
	}

int airspy_list_devices(uint64_t *serials, int count)
{
	libusb_device_handle* libusb_dev_handle;
	struct libusb_context *context;
	libusb_device** devices = NULL;
	libusb_device *dev;
	struct libusb_device_descriptor device_descriptor;

	int serial_descriptor_index;
	int serial_number_len;
	int output_count;
	int i;
	unsigned char serial_number[SERIAL_AIRSPY_EXPECTED_SIZE + 1];

	if (serials)
	{
		memset(serials, 0, sizeof(uint64_t) * count);
	}

#ifdef __ANDROID__
	// LibUSB does not support device discovery on android
	libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY, NULL);
#endif

	if (libusb_init(&context) != 0)
	{
		return AIRSPY_ERROR_LIBUSB;
	}

	if (libusb_get_device_list(context, &devices) < 0)
	{
		return AIRSPY_ERROR_NOT_FOUND;
	}

	i = 0;
	output_count = 0;
	while ((dev = devices[i++]) != NULL && (!serials || output_count < count))
	{
		libusb_get_device_descriptor(dev, &device_descriptor);

		if ((device_descriptor.idVendor == airspy_usb_vid) &&
			(device_descriptor.idProduct == airspy_usb_pid))
		{
			serial_descriptor_index = device_descriptor.iSerialNumber;
			if (serial_descriptor_index > 0)
			{
				if (libusb_open(dev, &libusb_dev_handle) != 0)
				{
					continue;
				}

				serial_number_len = libusb_get_string_descriptor_ascii(libusb_dev_handle,
					serial_descriptor_index,
					serial_number,
					sizeof(serial_number));

				if (serial_number_len == SERIAL_AIRSPY_EXPECTED_SIZE)
				{
					char *start, *end;
					uint64_t serial;

					serial_number[SERIAL_AIRSPY_EXPECTED_SIZE] = 0;
					start = (char*)(serial_number + STR_PREFIX_SERIAL_AIRSPY_SIZE);
					end = NULL;
					serial = strtoull(start, &end, 16);
					if (serial == 0 && start == end)
					{
						libusb_close(libusb_dev_handle);
						continue;
					}

					if (serials)
					{
						serials[output_count] = serial;
					}
					output_count++;
				}

				libusb_close(libusb_dev_handle);
			}
		}
	}

	libusb_free_device_list(devices, 1);
	libusb_exit(context);
	return output_count;
}

	int ADDCALL airspy_open_sn(airspy_device_t** device, uint64_t serial_number)
	{
		int result;

		result = airspy_open_init(device, serial_number, FILE_DESCRIPTOR_UNUSED);
		return result;
	}

	int ADDCALL airspy_open_fd(airspy_device_t** device, int fd)
	{
		int result;

		result = airspy_open_init(device, SERIAL_NUMBER_UNUSED, fd);
		return result;
	}

	int ADDCALL airspy_open(airspy_device_t** device)
	{
		int result;

		result = airspy_open_init(device, SERIAL_NUMBER_UNUSED, FILE_DESCRIPTOR_UNUSED);
		return result;
	}

	int ADDCALL airspy_close(airspy_device_t* device)
	{
		int result;

		result = AIRSPY_SUCCESS;

		if (device != NULL)
		{
			/* not from the stream's own threads: close frees what they
			 * run on */
			if (on_io_thread(device))
			{
				return AIRSPY_ERROR_BUSY;
			}

			result = take_teardown(device);
			if (result != AIRSPY_SUCCESS)
			{
				return result;
			}

			result = stop_rx_owned(device);

			/* Decided after the nested stop, before the first step that
			 * frees: a wedged device is kept, never closed, since a
			 * transfer of it that never came back may still complete
			 * into its memory. */
			if (device_wedged(device))
			{
				airspy_keep(device, "close");
				give_teardown(device);
				return AIRSPY_ERROR_WEDGED;
			}

			iqconverter_float_free(device->cnv_f);
			iqconverter_int16_free(device->cnv_i);

			pthread_cond_destroy(&device->consumer_cv);
			pthread_mutex_destroy(&device->consumer_mp);

			free_transfers(device);
			airspy_open_exit(device);
			free(device->supported_samplerates);
			free(device);
		}

		return result;
	}

	int ADDCALL airspy_get_samplerates(struct airspy_device* device, uint32_t* buffer, const uint32_t len)
	{
		uint32_t i;

		if (len == 0)
		{
			*buffer = device->supported_samplerate_count;
		}
		else if (len <= device->supported_samplerate_count)
		{
			memcpy(buffer, device->supported_samplerates, len * sizeof(uint32_t));

			if (!SAMPLE_TYPE_IS_IQ(device->sample_type))
			{
				for (i = 0; i < len; i++)
				{
					buffer[i] *= 2;
				}
			}
		}
		else
		{
			return AIRSPY_ERROR_INVALID_PARAM;
		}

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_samplerate(airspy_device_t* device, uint32_t samplerate)
	{
		int result;
		uint8_t retval;
		uint8_t length;
		uint32_t i;

		if (samplerate >= MIN_SAMPLERATE_BY_VALUE)
		{
			for (i = 0; i < device->supported_samplerate_count; i++)
			{
				if (samplerate == device->supported_samplerates[i])
				{
					samplerate = i;
					break;
				}
			}

			if (samplerate >= MIN_SAMPLERATE_BY_VALUE)
			{
				if (SAMPLE_TYPE_IS_IQ(device->sample_type))
				{
					samplerate *= 2;
				}
				samplerate /= 1000;
			}
		}

		if (!device_wedged(device))
		{
			libusb_clear_halt(device->usb_device, LIBUSB_ENDPOINT_IN | 1);
		}

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_SAMPLERATE,
			0,
			samplerate,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_receiver_mode(airspy_device_t* device, receiver_mode_t value)
	{
		int result;
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_RECEIVER_MODE,
			value,
			0,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	static int start_rx_owned(airspy_device_t* device, airspy_sample_block_cb_fn callback, void* ctx)
	{
		int result;

		/* a wedged device sees no further USB I/O */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}

		/* not from the stream's own threads: the reap below would
		 * join the calling thread */
		if (on_io_thread(device))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* A stream that ended by itself is reaped first: its consumer may
		 * still use the converters reset below, and its transfers may
		 * still be in flight. */
		if (!shared_load(&device->streaming) && !shared_load(&device->stop_requested))
		{
			result = reap_ended_stream(device);
			if (result != AIRSPY_SUCCESS)
			{
				return result;
			}
		}

		iqconverter_float_reset(device->cnv_f);
		iqconverter_int16_reset(device->cnv_i);

		memset(device->dropped_buffers_queue, 0, RAW_BUFFER_COUNT * sizeof(uint32_t));
		device->dropped_buffers = 0;

		result = airspy_set_receiver_mode(device, RECEIVER_MODE_OFF);
		if (result != AIRSPY_SUCCESS)
		{
			return prefer_wedge(device, result);
		}

		if (!device_wedged(device))
		{
			libusb_clear_halt(device->usb_device, LIBUSB_ENDPOINT_IN | 1);
		}

		result = airspy_set_receiver_mode(device, RECEIVER_MODE_RX);
		if (result == AIRSPY_SUCCESS)
		{
			device->ctx = ctx;
			result = create_io_threads(device, callback);
			if (result != AIRSPY_SUCCESS && result != AIRSPY_ERROR_BUSY)
			{
				/* The failed start took its transfers back; switch the
				 * receiver off again too, as a stop would. Best effort:
				 * the caller gets the start's own error. A busy device
				 * is streaming already, so its receiver stays on. */
				airspy_set_receiver_mode(device, RECEIVER_MODE_OFF);
			}
		}

		if (result != AIRSPY_SUCCESS)
		{
			return prefer_wedge(device, result);
		}
		return result;
	}

	int ADDCALL airspy_start_rx(airspy_device_t* device, airspy_sample_block_cb_fn callback, void* ctx)
	{
		int result = take_teardown(device);

		if (result != AIRSPY_SUCCESS)
		{
			return result;
		}
		result = start_rx_owned(device, callback, ctx);
		give_teardown(device);
		return result;
	}

	int ADDCALL airspy_stop_rx(airspy_device_t* device)
	{
		int result;

		/* From the stream's own threads (a sample callback) a stop only
		 * asks the stream to end, as a callback returning nonzero does:
		 * no joins and no change of ownership. Teardown belongs to a stop
		 * or close from another thread, which joins both threads and
		 * returns only once the consumer has exited. */
		if (on_io_thread(device))
		{
			shared_store(&device->streaming, false);
			pthread_mutex_lock(&device->consumer_mp);
			pthread_cond_signal(&device->consumer_cv);
			pthread_mutex_unlock(&device->consumer_mp);
			return device_wedged(device) ? AIRSPY_ERROR_WEDGED : AIRSPY_SUCCESS;
		}

		result = take_teardown(device);
		if (result != AIRSPY_SUCCESS)
		{
			return result;
		}
		result = stop_rx_owned(device);
		give_teardown(device);
		return result;
	}

	static int stop_rx_owned(airspy_device_t* device)
	{
		int result1, result2;

		shared_store(&device->stop_requested, true);
		result1 = airspy_set_receiver_mode(device, RECEIVER_MODE_OFF);
		result2 = kill_io_threads(device);

		/* a wedge first, whichever step met it */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}
		if (result1 != AIRSPY_SUCCESS)
		{
			return result1;
		}
		return result2;
	}

	int ADDCALL airspy_si5351c_read(airspy_device_t* device, uint8_t register_number, uint8_t* value)
	{
		uint8_t temp_value;
		int result;

		temp_value = 0;
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SI5351C_READ,
			0,
			register_number,
			(unsigned char*)&temp_value,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			*value = temp_value;
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_si5351c_write(airspy_device_t* device, uint8_t register_number, uint8_t value)
	{
		int result;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SI5351C_WRITE,
			value,
			register_number,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_r820t_read(airspy_device_t* device, uint8_t register_number, uint8_t* value)
	{
		int result;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_R820T_READ,
			0,
			register_number,
			(unsigned char*)value,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_r820t_write(airspy_device_t* device, uint8_t register_number, uint8_t value)
	{
		int result;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_R820T_WRITE,
			value,
			register_number,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_gpio_read(airspy_device_t* device, airspy_gpio_port_t port, airspy_gpio_pin_t pin, uint8_t* value)
	{
		int result;
		uint8_t port_pin;

		port_pin = ((uint8_t)port) << 5;
		port_pin = port_pin | pin;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_GPIO_READ,
			0,
			port_pin,
			(unsigned char*)value,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_gpio_write(airspy_device_t* device, airspy_gpio_port_t port, airspy_gpio_pin_t pin, uint8_t value)
	{
		int result;
		uint8_t port_pin;

		port_pin = ((uint8_t)port) << 5;
		port_pin = port_pin | pin;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_GPIO_WRITE,
			value,
			port_pin,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}


	int ADDCALL airspy_gpiodir_read(airspy_device_t* device, airspy_gpio_port_t port, airspy_gpio_pin_t pin, uint8_t* value)
	{
		int result;
		uint8_t port_pin;

		port_pin = ((uint8_t)port) << 5;
		port_pin = port_pin | pin;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_GPIODIR_READ,
			0,
			port_pin,
			(unsigned char*)value,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_gpiodir_write(airspy_device_t* device, airspy_gpio_port_t port, airspy_gpio_pin_t pin, uint8_t value)
	{
		int result;
		uint8_t port_pin;

		port_pin = ((uint8_t)port) << 5;
		port_pin = port_pin | pin;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_GPIODIR_WRITE,
			value,
			port_pin,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_spiflash_erase(airspy_device_t* device)
	{
		int result;
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SPIFLASH_ERASE,
			0,
			0,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_spiflash_erase_sector(airspy_device_t* device, const uint16_t sector_num)
	{
		int result;
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SPIFLASH_ERASE_SECTOR,
			sector_num,
			0,
			NULL,
			0,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result != 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_spiflash_write(airspy_device_t* device, const uint32_t address, const uint16_t length, unsigned char* const data)
	{
		int result;

		if (address > 0x0FFFFF)
		{
			return AIRSPY_ERROR_INVALID_PARAM;
		}

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SPIFLASH_WRITE,
			address >> 16,
			address & 0xFFFF,
			data,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_spiflash_read(airspy_device_t* device, const uint32_t address, const uint16_t length, unsigned char* data)
	{
		int result;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SPIFLASH_READ,
			address >> 16,
			address & 0xFFFF,
			data,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_board_id_read(airspy_device_t* device, uint8_t* value)
	{
		int result;
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_BOARD_ID_READ,
			0,
			0,
			value,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_version_string_read(airspy_device_t* device, char* version, uint8_t length)
	{
#define VERSION_LOCAL_SIZE (128)
		int result;
		char version_local[VERSION_LOCAL_SIZE] = "";

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_VERSION_STRING_READ,
			0,
			0,
			(unsigned char*)version_local,
			(VERSION_LOCAL_SIZE - 1),
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 0)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else
		{
			if (length > 0)
			{
				const int num_bytes_to_copy = (length > VERSION_LOCAL_SIZE ? VERSION_LOCAL_SIZE : length) - 1;
				memcpy(version, version_local, num_bytes_to_copy);
				version[num_bytes_to_copy] = 0;
				return AIRSPY_SUCCESS;
			}
			else
			{
				return AIRSPY_ERROR_INVALID_PARAM;
			}
		}
	}

	int ADDCALL airspy_board_partid_serialno_read(airspy_device_t* device, airspy_read_partid_serialno_t* read_partid_serialno)
	{
		uint8_t length;
		int result;

		length = sizeof(airspy_read_partid_serialno_t);
		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_BOARD_PARTID_SERIALNO_READ,
			0,
			0,
			(unsigned char*)read_partid_serialno,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {

			read_partid_serialno->part_id[0] = TO_LE(read_partid_serialno->part_id[0]);
			read_partid_serialno->part_id[1] = TO_LE(read_partid_serialno->part_id[1]);
			read_partid_serialno->serial_no[0] = TO_LE(read_partid_serialno->serial_no[0]);
			read_partid_serialno->serial_no[1] = TO_LE(read_partid_serialno->serial_no[1]);
			read_partid_serialno->serial_no[2] = TO_LE(read_partid_serialno->serial_no[2]);
			read_partid_serialno->serial_no[3] = TO_LE(read_partid_serialno->serial_no[3]);

			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_sample_type(struct airspy_device* device, enum airspy_sample_type sample_type)
	{
		/* a wedge first, as every other setter answers it */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}

		device->sample_type = sample_type;
		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_freq(airspy_device_t* device, const uint32_t freq_hz)
	{
		set_freq_params_t set_freq_params;
		uint8_t length;
		int result;

		set_freq_params.freq_hz = TO_LE(freq_hz);
		length = sizeof(set_freq_params_t);

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_FREQ,
			0,
			0,
			(unsigned char*)&set_freq_params,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	static int set_filter_float32_owned(struct airspy_device* device, const float *kernel, const uint32_t len)
	{
		int result;

		/* a wedge first: a stream that a control wedge ended has not
		 * joined its consumer, which may still use the converter */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}

		if (shared_load(&device->streaming))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* not from the stream's own threads: the reap below would
		 * join the calling thread */
		if (on_io_thread(device))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* A stream that ended by itself is reaped first, as
		 * airspy_start_rx() does: its consumer may still use the
		 * converter replaced below. */
		if (!shared_load(&device->stop_requested))
		{
			result = reap_ended_stream(device);
			if (result != AIRSPY_SUCCESS)
			{
				return result;
			}
		}

		iqconverter_float_free(device->cnv_f);
		device->cnv_f = iqconverter_float_create(kernel, len);

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_conversion_filter_float32(struct airspy_device* device, const float *kernel, const uint32_t len)
	{
		int result = take_teardown(device);

		if (result != AIRSPY_SUCCESS)
		{
			return result;
		}
		result = set_filter_float32_owned(device, kernel, len);
		give_teardown(device);
		return result;
	}

	static int set_filter_int16_owned(struct airspy_device* device, const int16_t *kernel, const uint32_t len)
	{
		int result;

		/* a wedge first: a stream that a control wedge ended has not
		 * joined its consumer, which may still use the converter */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}

		if (shared_load(&device->streaming))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* not from the stream's own threads: the reap below would
		 * join the calling thread */
		if (on_io_thread(device))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* A stream that ended by itself is reaped first, as
		 * airspy_start_rx() does: its consumer may still use the
		 * converter replaced below. */
		if (!shared_load(&device->stop_requested))
		{
			result = reap_ended_stream(device);
			if (result != AIRSPY_SUCCESS)
			{
				return result;
			}
		}

		iqconverter_int16_free(device->cnv_i);
		device->cnv_i = iqconverter_int16_create(kernel, len);

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_conversion_filter_int16(struct airspy_device* device, const int16_t *kernel, const uint32_t len)
	{
		int result = take_teardown(device);

		if (result != AIRSPY_SUCCESS)
		{
			return result;
		}
		result = set_filter_int16_owned(device, kernel, len);
		give_teardown(device);
		return result;
	}

	int ADDCALL airspy_set_lna_gain(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		uint8_t length;

		if (value > 14)
			value = 14;

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_LNA_GAIN,
			0,
			value,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_mixer_gain(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		uint8_t length;

		if (value > 15)
			value = 15;

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_MIXER_GAIN,
			0,
			value,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_vga_gain(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		uint8_t length;

		if (value > 15)
			value = 15;

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_VGA_GAIN,
			0,
			value,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_lna_agc(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		uint8_t length;

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_LNA_AGC,
			0,
			value,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_mixer_agc(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		uint8_t length;

		length = 1;

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_MIXER_AGC,
			0,
			value,
			&retval,
			length,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < length)
		{
			return AIRSPY_ERROR_LIBUSB;
		}
		else {
			return AIRSPY_SUCCESS;
		}
	}

	int ADDCALL airspy_set_linearity_gain(struct airspy_device* device, uint8_t value)
	{
		int rc;

		if (value >= GAIN_COUNT)
		{
			value = GAIN_COUNT - 1;
		}

		value = GAIN_COUNT - 1 - value;

		rc = airspy_set_mixer_agc(device, 0);
		if (rc < 0)
			return rc;

		rc = airspy_set_lna_agc(device, 0);
		if (rc < 0)
			return rc;

		rc = airspy_set_vga_gain(device, airspy_linearity_vga_gains[value]);
		if (rc < 0)
			return rc;

		rc = airspy_set_mixer_gain(device, airspy_linearity_mixer_gains[value]);
		if (rc < 0)
			return rc;

		rc = airspy_set_lna_gain(device, airspy_linearity_lna_gains[value]);
		if (rc < 0)
			return rc;

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_sensitivity_gain(struct airspy_device* device, uint8_t value)
	{
		int rc;

		if (value >= GAIN_COUNT)
		{
			value = GAIN_COUNT - 1;
		}

		value = GAIN_COUNT - 1 - value;

		rc = airspy_set_mixer_agc(device, 0);
		if (rc < 0)
			return rc;

		rc = airspy_set_lna_agc(device, 0);
		if (rc < 0)
			return rc;

		rc = airspy_set_vga_gain(device, airspy_sensitivity_vga_gains[value]);
		if (rc < 0)
			return rc;

		rc = airspy_set_mixer_gain(device, airspy_sensitivity_mixer_gains[value]);
		if (rc < 0)
			return rc;

		rc = airspy_set_lna_gain(device, airspy_sensitivity_lna_gains[value]);
		if (rc < 0)
			return rc;

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_rf_bias(airspy_device_t* device, uint8_t value)
	{
		return airspy_gpio_write(device, GPIO_PORT1, GPIO_PIN13, value);
	}

	static int set_packing_owned(airspy_device_t* device, uint8_t value)
	{
		int result;
		uint8_t retval;
		bool packing_enabled;

		/* a wedge first: a control may have retired the handle while
		 * the stream has not noticed yet */
		if (device_wedged(device))
		{
			return AIRSPY_ERROR_WEDGED;
		}

		if (shared_load(&device->streaming))
		{
			return AIRSPY_ERROR_BUSY;
		}

		/* not from the stream's own threads: the reap below would
		 * join the calling thread */
		if (on_io_thread(device))
		{
			return AIRSPY_ERROR_BUSY;
		}

		result = airspy_control_transfer(
			device,
			LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
			AIRSPY_SET_PACKING,
			0,
			value,
			&retval,
			1,
			LIBUSB_CTRL_TIMEOUT_MS);

		if (result < 1)
		{
			return prefer_wedge(device, AIRSPY_ERROR_LIBUSB);
		}

		packing_enabled = value ? true : false;
		if (packing_enabled != device->packing_enabled)
		{
			/* a wedged device's transfers are never freed */
			result = reap_ended_stream(device);
			if (result != AIRSPY_SUCCESS)
			{
				return result;
			}
			free_transfers(device);

			device->packing_enabled = packing_enabled;
			device->buffer_size = packing_enabled ? (6144 * 24) : 262144;

			result = allocate_transfers(device);
			if (result != 0)
			{
				return AIRSPY_ERROR_NO_MEM;
			}
		}

		return AIRSPY_SUCCESS;
	}

	int ADDCALL airspy_set_packing(airspy_device_t* device, uint8_t value)
	{
		int result = take_teardown(device);

		if (result != AIRSPY_SUCCESS)
		{
			return result;
		}
		result = set_packing_owned(device, value);
		give_teardown(device);
		return result;
	}

	int ADDCALL airspy_is_wedged(airspy_device_t* device)
	{
		if (device == NULL)
		{
			return 0;
		}
		return device_wedged(device);
	}

	int ADDCALL airspy_is_streaming(airspy_device_t* device)
	{
		return (shared_load(&device->streaming) == true && shared_load(&device->stop_requested) == false);
	}

	const char* ADDCALL airspy_error_name(enum airspy_error errcode)
	{
		switch (errcode)
		{
		case AIRSPY_SUCCESS:
			return "AIRSPY_SUCCESS";

		case AIRSPY_TRUE:
			return "AIRSPY_TRUE";

		case AIRSPY_ERROR_INVALID_PARAM:
			return "AIRSPY_ERROR_INVALID_PARAM";

		case AIRSPY_ERROR_NOT_FOUND:
			return "AIRSPY_ERROR_NOT_FOUND";

		case AIRSPY_ERROR_BUSY:
			return "AIRSPY_ERROR_BUSY";

		case AIRSPY_ERROR_NO_MEM:
			return "AIRSPY_ERROR_NO_MEM";

		case AIRSPY_ERROR_LIBUSB:
			return "AIRSPY_ERROR_LIBUSB";

		case AIRSPY_ERROR_THREAD:
			return "AIRSPY_ERROR_THREAD";

		case AIRSPY_ERROR_STREAMING_THREAD_ERR:
			return "AIRSPY_ERROR_STREAMING_THREAD_ERR";

		case AIRSPY_ERROR_STREAMING_STOPPED:
			return "AIRSPY_ERROR_STREAMING_STOPPED";

		case AIRSPY_ERROR_WEDGED:
			return "AIRSPY_ERROR_WEDGED";

		case AIRSPY_ERROR_OTHER:
			return "AIRSPY_ERROR_OTHER";

		default:
			return "airspy unknown error";
		}
	}

	const char* ADDCALL airspy_board_id_name(enum airspy_board_id board_id)
	{
		switch (board_id)
		{
		case AIRSPY_BOARD_ID_PROTO_AIRSPY:
			return "AIRSPY";

		case AIRSPY_BOARD_ID_INVALID:
			return "Invalid Board ID";

		default:
			return "Unknown Board ID";
		}
	}

#ifdef __cplusplus
} // __cplusplus defined.
#endif
