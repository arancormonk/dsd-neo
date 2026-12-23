// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A PulseAudio playback device that opens on the sink it names, and whose waits end (issues #1058, #1068).
 *
 * pa_simple's design on the threaded mainloop API, for output what audio_pulse_record.h is for input. pa_simple cannot
 * pin its stream, cannot say which sink the server attached it to, and waits for the server with no bound its caller
 * sets: an open or a drain until libpulse gives a request up after 30 s, a write for ever. Here every wait has a
 * deadline, or can be ended from another thread (pulse_playback_cancel()).
 *
 * One struct pulse_playback serves an output stream for its whole life: its device is opened, shut when it failed, and
 * opened again. One thread at a time calls it, but for pulse_playback_interrupt() and pulse_playback_cancel(). Every
 * function that can fail returns 0 or a PulseAudio error code, and pulse_playback_error() then says what went wrong.
 */

#ifndef DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_PLAYBACK_H
#define DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_PLAYBACK_H

#include <pulse/def.h>
#include <pulse/sample.h>
#include <stddef.h>

struct pulse_playback;

/** A closed playback device for @p app on sink @p dev (NULL or "": the server's default, which the stream then follows;
 * at most DSD_AUDIO_DEVICE_NAME_MAX bytes), with its mainloop running. NULL when that cannot be made. */
struct pulse_playback* pulse_playback_create(const char* app, const char* dev, const pa_sample_spec* spec,
                                             const pa_buffer_attr* attr);

/** Open the device: connect to the server and make a stream named "Audio Output" that is ready to play.
 *
 * With no sink named, the stream plays on the server's default sink and may be moved, as pa_simple_new()'s.
 * "@DEFAULT_SINK@" is passed on as it is and does the same.
 *
 * A sink named is opened, or the open fails. A server may play a stream for a sink nobody has on its default sink
 * (PipeWire does), so the open first asks the server for the sink, and fails with PA_ERR_NOENTITY when it has none, or
 * answers with another one. A sink may be given by its index. The stream connects to the sink by its name with
 * PA_STREAM_DONT_MOVE, and must be attached to it once ready (PA_ERR_KILLED when it is not: a session policy can route
 * a stream elsewhere with no move reported). A pinned stream the server moves anyway fails from then on with
 * PA_ERR_KILLED. A later open asks for the sink the first one found, by its name, and takes no other: an index can be
 * another sink's after the server restarted. (Two sinks can
 * share a name on PipeWire, though its session manager renames such devices. The open of one by its index fails when
 * the server plays on the other, but a later open, by name, can take the other.)
 *
 * The open gives up after 5 s (PA_ERR_TIMEOUT), all its waits together. libpulse can block before them, outside that
 * bound: creating the context may ask the X11 display for client settings, and connecting starts a daemon when no
 * server runs and the client configuration allows it, as pa_simple_new() does.
 *
 * On failure the device is left shut. */
int pulse_playback_open(struct pulse_playback* pb);

/** Shut the device without waiting for the server (nothing to do for one that is shut): what it still held is not
 * played. It can be opened again. */
void pulse_playback_shut(struct pulse_playback* pb);

/** Hand the server @p bytes (whole frames), waiting while it takes none. With @p limit_ms not 0, a wait of that long in
 * which the server took nothing fails with PA_ERR_TIMEOUT. */
int pulse_playback_write(struct pulse_playback* pb, const void* data, size_t bytes, unsigned int limit_ms);

/** Wait until what was written has played: for at most @p limit_ms, then PA_ERR_TIMEOUT (0: until libpulse gives the
 * request up, after 30 s). */
int pulse_playback_drain(struct pulse_playback* pb, unsigned int limit_ms);

/** Whether the device is open and has not failed: 0 once its sink went, the server moved it off, or the connection
 * ended, with the reason in pulse_playback_error(). Never waits for the server. */
int pulse_playback_alive(struct pulse_playback* pb);

/** Fail the write or drain another thread is in, and every later one until the device is shut, with PA_ERR_TIMEOUT: the
 * server has had its time. From any thread. */
void pulse_playback_interrupt(struct pulse_playback* pb);

/** Make the wait another thread is in, and every later call but shut and free, fail at once. From any thread; for good:
 * the device is about to be freed. */
void pulse_playback_cancel(struct pulse_playback* pb);

/** What the last call that failed met. Valid until the next call. */
const char* pulse_playback_error(const struct pulse_playback* pb);

/** Shut the device and free it (NULL is a no-op). Never waits for the server. */
void pulse_playback_free(struct pulse_playback* pb);

#endif /* DSD_NEO_SRC_PLATFORM_AUDIO_PULSE_PLAYBACK_H */
