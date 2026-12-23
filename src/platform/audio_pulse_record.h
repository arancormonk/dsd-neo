// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A PulseAudio record stream whose queued audio can be read without waiting (issue #834).
 *
 * pa_simple's design on the threaded mainloop API: a context and a record stream connected as pa_simple_new() connects
 * them (but for its timing flags, which serve its latency query only), and a blocking read that waits on the mainloop
 * for audio as pa_simple_read() does. pa_simple hides its stream, so it cannot say what the client holds; this keeps
 * the stream in reach, and pulse_record_read_held() takes only what the client holds now and never waits. An input
 * discard reads through it, so a source that stops delivering (one suspended during a retune) cannot hold the decoder.
 */

#ifndef DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_RECORD_H
#define DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_RECORD_H

#include <pulse/def.h>
#include <pulse/sample.h>
#include <stddef.h>
#include <stdint.h>

struct pulse_record;

/** Open a record stream named "Audio Input" for @p app on source @p dev (NULL: the default), with @p spec and @p attr,
 * connected as pa_simple_new() connects one, with its latency flag (PA_STREAM_ADJUST_LATENCY); with @p pin set,
 * PA_STREAM_DONT_MOVE instead: the stream stays on the source it opened on, and fails rather than move when that
 * source goes. A pinned open with no @p dev asks the server for its default source and connects to that one by name,
 * so the pin holds the default as it was at the open (with no name, stream-restore rules could pick another). A
 * pinned stream's source latency is not sized to the fragment: the source keeps its own. Once a pinned stream is
 * ready, the open checks it records the source it connected to (pa_stream_get_device_name()): PA_STREAM_DONT_MOVE
 * holds a stream where the server attached it, and a session policy can attach it to another source with no move
 * reported. Another source fails the open with PA_ERR_KILLED; a source the stream cannot name, with the context's
 * error (PA_ERR_NOTSUPPORTED when it reports none). A source given by index or by a special name ("@DEFAULT_SOURCE@")
 * reports its own name, and fails. A pinned stream the server moves anyway fails: a move while the open waits fails the
 * open with PA_ERR_KILLED, one back to the source asked for included, and after the open every read from then on
 * returns PA_ERR_KILLED.
 *
 * Without @p pin, a @p dev that starts as a number (blanks, a sign, a digit) opens the source with that name or that
 * index, or fails with PA_ERR_NOENTITY: a server may take the number a name starts with for an index, and 0 for its
 * default source.
 *
 * Unlike pa_simple_new(), the open gives up after 5 s (PA_ERR_TIMEOUT) when the server does not connect it. The 5 s
 * cover the waits after the context is created and pa_context_connect() returned: libpulse can block before that,
 * outside them (pa_context_new() may ask the X11 display for client settings). A pinned open connects without
 * autospawn (PA_CONTEXT_NOAUTOSPAWN), so libpulse starts no daemon itself; a server socket the service manager listens
 * on can still start one when the context connects, and the open waits for it within the 5 s. An ordinary open
 * connects with autospawn as pa_simple_new() does, and a daemon libpulse starts and waits for inside
 * pa_context_connect() is outside the 5 s. NULL on failure, with the PulseAudio error code in @p err. */
struct pulse_record* pulse_record_open(const char* app, const char* dev, const pa_sample_spec* spec,
                                       const pa_buffer_attr* attr, int pin, int* err);

/** The audio the stream lost or skipped since it opened (issue #947), counted once per event: a hole in the stream the
 * reads skip (audio missing at the read index), a suspend of its source, a move to another source. Takes the mainloop
 * lock. */
uint64_t pulse_record_losses(struct pulse_record* rec);

/** Whether the stream is pinned and the server moved it anyway (its reads fail from then on): 1 with PA_ERR_KILLED in
 * @p err, else 0. Takes the mainloop lock for a pinned stream only. For audio read before the move and held outside
 * the stream (an input discard's carry), which must not be returned once the stream records another source. */
int pulse_record_moved_off(struct pulse_record* rec, int* err);

/** Read exactly @p bytes, waiting for the source as long as it takes, as pa_simple_read() does. 0, or -1 with the
 * PulseAudio error code in @p err (the context or the stream failed, or ended). */
int pulse_record_read(struct pulse_record* rec, void* data, size_t bytes, int* err);

/** Read up to @p bytes of what the client holds now, never waiting: the bytes read (0 when it holds none), or -1
 * with the PulseAudio error code in @p err. @p bytes and what it returns are whole frames: the stream hands its audio
 * over in whole frames. */
long pulse_record_read_held(struct pulse_record* rec, void* data, size_t bytes, int* err);

/** Close the stream and free it (NULL is a no-op). */
void pulse_record_free(struct pulse_record* rec);

#endif /* DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_RECORD_H */
