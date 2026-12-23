// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A stand-in PulseAudio server for tests that drive the real libpulse (issues #1058, #1068).
 *
 * It speaks enough of the native protocol (version 13, the first with everything the audio backend asks for) on a Unix
 * socket for a client to connect, look devices up, list them, and open, feed and drain streams. It plays nothing: a
 * test sets which devices it has, how it treats a name it does not know, how much audio it takes, and at which request
 * it stops answering. One thread serves every connection. Every call here is safe from the test's thread while it runs.
 */

#ifndef DSD_NEO_TESTS_FAKE_PULSE_SERVER_H
#define DSD_NEO_TESTS_FAKE_PULSE_SERVER_H

#include <stddef.h>
#include <stdint.h>

/** A device, sink or source. */
typedef struct {
    uint32_t index;
    const char* name;
} fake_pulse_device;

/** A request the server can meet with a fault. */
typedef enum {
    FAKE_PULSE_NOTHING,
    FAKE_PULSE_AUTH,
    FAKE_PULSE_CLIENT_NAME,
    FAKE_PULSE_SINK_QUERY,
    FAKE_PULSE_SINK_LIST,
    FAKE_PULSE_SOURCE_LIST,
    FAKE_PULSE_CREATE,
    FAKE_PULSE_DRAIN,
} fake_pulse_request;

/** What it does then: answer neither it nor anything after it from the same client; hang up; or answer with an error
 * (PA_ERR_ACCESS). */
typedef enum {
    FAKE_PULSE_STALL,
    FAKE_PULSE_HANG_UP,
    FAKE_PULSE_REFUSE,
} fake_pulse_fault;

/** What the last playback or record stream was asked for with. */
typedef struct {
    int asked;          /* streams asked for since the start */
    char device[1024];  /* the device named; "" when none */
    int dont_move;      /* PA_STREAM_DONT_MOVE */
    int adjust_latency; /* PA_STREAM_ADJUST_LATENCY */
    uint32_t tlength;   /* playback only */
    uint32_t prebuf;    /* playback only */
    uint64_t bytes;     /* audio received since the start, all streams */
    int drains;         /* drains asked for since the start */
    int sink_lists;     /* lists of sinks asked for since the start */
    int source_lists;   /* lists of sources asked for since the start */
    int connections;    /* clients accepted since the start */
    int clients;        /* clients connected now */
} fake_pulse_seen;

/** Serve on the socket @p path, which must fit a sun_path (a relative one does). 0, or -1 with errno set when the
 * socket cannot be made (a sandbox can forbid it). */
int fake_pulse_start(const char* path);

/** Hang up on every client, stop serving and remove the socket. */
void fake_pulse_stop(void);

/** The sinks, and the sources, from now on: @p count of them, the first one the default. */
void fake_pulse_set_sinks(const fake_pulse_device* sinks, size_t count);
void fake_pulse_set_sources(const fake_pulse_device* sources, size_t count);

/** With @p loose set, treat a device's name as PipeWire was measured to: what atoi() reads from a name is an index,
 * "0" is the default, and a stream for a name nobody has goes to the default device. Without it, as PulseAudio does:
 * a name or a plain index, and an error for any other. */
void fake_pulse_set_loose(int loose);

/** Attach streams to the sink or source @p name whatever they ask for (NULL: no longer), as a session policy can. */
void fake_pulse_set_attach(const char* name);

/** Meet every request @p request from now on with @p fault; FAKE_PULSE_NOTHING: answer all again (what went unanswered
 * stays so). */
void fake_pulse_set_fault(fake_pulse_request request, fake_pulse_fault fault);

/** Take this long over every answer. */
void fake_pulse_set_delay_ms(unsigned int delay_ms);

/** New streams are asked for @p bytes of audio at first; with @p refill, for more as it arrives. */
void fake_pulse_set_appetite(uint32_t bytes, int refill);

/** Ask the last stream for @p bytes more. */
void fake_pulse_ask_for(uint32_t bytes);

/** Tell the last stream it was moved to @p device. */
void fake_pulse_move(const fake_pulse_device* device);

/** End the last stream, as when its device goes. */
void fake_pulse_kill_stream(void);

/** What the server has seen so far. */
fake_pulse_seen fake_pulse_look(void);

#endif /* DSD_NEO_TESTS_FAKE_PULSE_SERVER_H */
