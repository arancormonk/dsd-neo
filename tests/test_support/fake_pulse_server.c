// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A stand-in PulseAudio server (fake_pulse_server.h). The wire format is libpulse's: packets of a 20-byte descriptor
   (length, channel, offset, flags; channel -1 is a command, another a stream's audio) and a payload, a command's being
   tagged values, the first two its number and its tag. */

#include "fake_pulse_server.h"

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <pulse/def.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "dsd-neo/core/safe_api.h"

enum {
    CMD_ERROR = 0,
    CMD_REPLY = 2,
    CMD_CREATE_PLAYBACK = 3,
    CMD_CREATE_RECORD = 5,
    CMD_AUTH = 8,
    CMD_CLIENT_NAME = 9,
    CMD_DRAIN = 12,
    CMD_SINK_INFO = 21,
    CMD_SINK_LIST = 22,
    CMD_SOURCE_LIST = 24,
    CMD_REQUEST = 61,
    CMD_PLAYBACK_KILLED = 64,
    CMD_RECORD_KILLED = 65,
    CMD_PLAYBACK_MOVED = 78,
    CMD_RECORD_MOVED = 79,
};

enum {
    PROTOCOL_VERSION = 13,
    DESCRIPTOR_BYTES = 20,
    MAX_PACKET = 1 << 18,
    MAX_CLIENTS = 16,
    MAX_DEVICES = 8,
    STREAM_CHANNEL = 0,
};

#define NO_INDEX 0xFFFFFFFFU

/* A client that hung up must not raise SIGPIPE: by a flag of send() where there is one, else by a socket option. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

typedef struct {
    int fd;
    int stalled;
    size_t have;
    uint8_t packet[DESCRIPTOR_BYTES + MAX_PACKET];
} client;

typedef struct {
    uint32_t index;
    char name[1024];
} device;

typedef struct {
    device items[MAX_DEVICES];
    size_t count;
} device_list;

static struct {
    pthread_t thread;
    pthread_mutex_t mu;
    int listener;
    int wake[2];
    char path[128];
    client* clients[MAX_CLIENTS];
    device_list sinks;
    device_list sources;
    char attach[1024];
    int loose;
    fake_pulse_request faulty;
    fake_pulse_fault fault;
    unsigned int delay_ms;
    uint32_t appetite;
    int refill;
    /* The last stream (its client's place, -1: gone). */
    int stream_client;
    int stream_records;
    fake_pulse_seen seen;
} g;

/* ---- Tagged values ---- */

typedef struct {
    uint8_t bytes[1 << 14];
    size_t len;
} writer;

typedef struct {
    const uint8_t* at;
    size_t left;
} reader;

static void
put_bytes(writer* w, const void* data, size_t n) {
    assert(w->len + n <= sizeof w->bytes);
    DSD_MEMCPY(w->bytes + w->len, data, n);
    w->len += n;
}

static void
put_u8(writer* w, unsigned int v) {
    const uint8_t b = (uint8_t)v;
    put_bytes(w, &b, 1U);
}

static void
put_raw_u32(writer* w, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    put_bytes(w, b, sizeof b);
}

static void
put_u32(writer* w, uint32_t v) {
    put_u8(w, 'L');
    put_raw_u32(w, v);
}

static void
put_usec(writer* w, uint32_t v) {
    put_u8(w, 'U');
    put_raw_u32(w, 0U);
    put_raw_u32(w, v);
}

static void
put_string(writer* w, const char* s) {
    put_u8(w, 't');
    put_bytes(w, s, strlen(s) + 1U);
}

static void
put_bool(writer* w, int v) {
    put_u8(w, v ? '1' : '0');
}

static uint32_t
raw_u32(const uint8_t* b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static const uint8_t*
take(reader* r, size_t n) {
    assert(r->left >= n);
    const uint8_t* at = r->at;
    r->at += n;
    r->left -= n;
    return at;
}

static uint32_t
get_u32(reader* r) {
    const uint8_t* b = take(r, 5U);
    assert(b[0] == 'L');
    return raw_u32(b + 1);
}

/* A string into @p out ("" for the null string). */
static void
get_string(reader* r, char* out, size_t cap) {
    const uint8_t tag = *take(r, 1U);
    out[0] = '\0';
    if (tag == 'N') {
        return;
    }
    assert(tag == 't');
    const uint8_t* end = memchr(r->at, '\0', r->left);
    assert(end != NULL);
    const size_t n = (size_t)(end - r->at) + 1U;
    assert(n <= cap);
    DSD_MEMCPY(out, take(r, n), n);
}

static int
get_bool(reader* r) {
    return *take(r, 1U) == '1';
}

/* ---- Packets ---- */

static void
send_packet(int place, const writer* payload) {
    if (place < 0 || g.clients[place] == NULL) {
        return;
    }
    writer* packet = calloc(1, sizeof *packet);
    assert(packet != NULL);
    put_raw_u32(packet, (uint32_t)payload->len);
    put_raw_u32(packet, NO_INDEX);
    put_raw_u32(packet, 0U);
    put_raw_u32(packet, 0U);
    put_raw_u32(packet, 0U);
    put_bytes(packet, payload->bytes, payload->len);
    size_t sent = 0U;
    while (sent < packet->len) {
        const ssize_t n = send(g.clients[place]->fd, packet->bytes + sent, packet->len - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break; /* the client hung up: the server's thread notices */
        }
        sent += (size_t)n;
    }
    free(packet);
}

static void
begin(writer* w, uint32_t command, uint32_t tag) {
    w->len = 0U;
    put_u32(w, command);
    put_u32(w, tag);
}

static void
send_error(int place, uint32_t tag, uint32_t code) {
    writer w;
    begin(&w, CMD_ERROR, tag);
    put_u32(&w, code);
    send_packet(place, &w);
}

static void
send_ack(int place, uint32_t tag) {
    writer w;
    begin(&w, CMD_REPLY, tag);
    send_packet(place, &w);
}

/* ---- Devices ---- */

static const device*
by_index(const device_list* list, uint32_t index) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].index == index) {
            return &list->items[i];
        }
    }
    return NULL;
}

/* The device a client's @p name means; NULL when there is none. */
static const device*
look_up(const device_list* list, const char* name, const char* default_name) {
    const device* fallback = list->count > 0U ? &list->items[0] : NULL;
    if (name[0] == '\0' || strcmp(name, default_name) == 0) {
        return fallback;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].name, name) == 0) {
            return &list->items[i];
        }
    }
    char* end = NULL;
    errno = 0;
    const unsigned long index = strtoul(name, &end, 10);
    if (end == name || errno != 0 || (!g.loose && *end != '\0')) {
        return NULL;
    }
    return g.loose && index == 0U ? fallback : by_index(list, (uint32_t)index);
}

static void
put_device(writer* w, const device* d) {
    put_u32(w, d->index);
    put_string(w, d->name);
    put_string(w, "A stand-in device");
    put_u8(w, 'a'); /* s16le, one channel, 48 kHz */
    put_u8(w, 3U);
    put_u8(w, 1U);
    put_raw_u32(w, 48000U);
    put_u8(w, 'm'); /* mono */
    put_u8(w, 1U);
    put_u8(w, 0U);
    put_u32(w, NO_INDEX);
    put_u8(w, 'v');
    put_u8(w, 1U);
    put_raw_u32(w, 0x10000U);
    put_bool(w, 0);
    put_u32(w, NO_INDEX);
    put_u8(w, 'N');
    put_usec(w, 0U);
    put_string(w, "stand-in");
    put_u32(w, 0U);
    put_u8(w, 'P'); /* no properties */
    put_u8(w, 'N');
    put_usec(w, 0U);
}

static void
answer_list(int place, uint32_t tag, const device_list* list) {
    writer w;
    begin(&w, CMD_REPLY, tag);
    for (size_t i = 0; i < list->count; i++) {
        put_device(&w, &list->items[i]);
    }
    send_packet(place, &w);
}

static void
answer_sink_info(int place, uint32_t tag, reader* r) {
    char name[1024];
    (void)get_u32(r);
    get_string(r, name, sizeof name);
    const device* d = look_up(&g.sinks, name, "@DEFAULT_SINK@");
    if (d == NULL) {
        send_error(place, tag, PA_ERR_NOENTITY);
        return;
    }
    writer w;
    begin(&w, CMD_REPLY, tag);
    put_device(&w, d);
    send_packet(place, &w);
}

/* ---- Streams ---- */

static void
answer_create(int place, uint32_t tag, reader* r, int records) {
    const device_list* list = records ? &g.sources : &g.sinks;
    const uint8_t* spec = take(r, 7U);
    assert(spec[0] == 'a');
    assert(r->left >= 2U && r->at[0] == 'm');
    const size_t map_bytes = 2U + (size_t)r->at[1];
    const uint8_t* map = take(r, map_bytes);
    (void)get_u32(r);
    get_string(r, g.seen.device, sizeof g.seen.device);
    (void)get_u32(r); /* maxlength */
    (void)get_bool(r);
    g.seen.tlength = get_u32(r); /* a record stream's fragment size */
    if (!records) {
        g.seen.prebuf = get_u32(r);
        (void)get_u32(r); /* minreq */
        (void)get_u32(r);
        assert(r->left >= 2U && r->at[0] == 'v');
        (void)take(r, 2U + 4U * (size_t)r->at[1]);
    }
    (void)take(r, 5U); /* five booleans */
    g.seen.dont_move = get_bool(r);
    (void)take(r, 2U);
    g.seen.adjust_latency = get_bool(r);

    const device* d = look_up(list, g.seen.device, records ? "@DEFAULT_SOURCE@" : "@DEFAULT_SINK@");
    if (d == NULL && g.loose && list->count > 0U) {
        d = &list->items[0];
    }
    for (size_t i = 0; g.attach[0] != '\0' && i < list->count; i++) {
        if (strcmp(list->items[i].name, g.attach) == 0) {
            d = &list->items[i];
        }
    }
    if (d == NULL) {
        send_error(place, tag, PA_ERR_NOENTITY);
        return;
    }
    g.stream_client = place;
    g.stream_records = records;
    writer w;
    begin(&w, CMD_REPLY, tag);
    put_u32(&w, STREAM_CHANNEL);
    put_u32(&w, 1U);
    if (!records) {
        put_u32(&w, g.appetite);
    }
    put_u32(&w, 1U << 22);
    put_u32(&w, g.seen.tlength);
    if (!records) {
        put_u32(&w, g.seen.prebuf);
        put_u32(&w, 1U);
    }
    put_bytes(&w, spec, 7U);
    put_bytes(&w, map, map_bytes);
    put_u32(&w, d->index);
    put_string(&w, d->name);
    put_bool(&w, 0);
    put_usec(&w, 0U);
    send_packet(place, &w);
}

static void
ask_stream_for(uint32_t bytes) {
    writer w;
    begin(&w, CMD_REQUEST, NO_INDEX);
    put_u32(&w, STREAM_CHANNEL);
    put_u32(&w, bytes);
    send_packet(g.stream_client, &w);
}

/* ---- Requests ---- */

static fake_pulse_request
request_of(uint32_t command) {
    switch (command) {
        case CMD_AUTH: return FAKE_PULSE_AUTH;
        case CMD_CLIENT_NAME: return FAKE_PULSE_CLIENT_NAME;
        case CMD_SINK_INFO: return FAKE_PULSE_SINK_QUERY;
        case CMD_SINK_LIST: return FAKE_PULSE_SINK_LIST;
        case CMD_SOURCE_LIST: return FAKE_PULSE_SOURCE_LIST;
        case CMD_CREATE_PLAYBACK:
        case CMD_CREATE_RECORD: return FAKE_PULSE_CREATE;
        case CMD_DRAIN: return FAKE_PULSE_DRAIN;
        default: return FAKE_PULSE_NOTHING;
    }
}

static void
count_request(uint32_t command) {
    g.seen.sink_lists += command == CMD_SINK_LIST;
    g.seen.source_lists += command == CMD_SOURCE_LIST;
    g.seen.asked += command == CMD_CREATE_PLAYBACK || command == CMD_CREATE_RECORD;
    g.seen.drains += command == CMD_DRAIN;
}

static void
answer_value(int place, uint32_t tag, uint32_t value) {
    writer w;
    begin(&w, CMD_REPLY, tag);
    put_u32(&w, value);
    send_packet(place, &w);
}

static void
handle_command(int place, const uint8_t* payload, size_t len) {
    reader r = {payload, len};
    const uint32_t command = get_u32(&r);
    const uint32_t tag = get_u32(&r);
    if (g.clients[place]->stalled) {
        return;
    }
    count_request(command);
    if (g.faulty != FAKE_PULSE_NOTHING && request_of(command) == g.faulty) {
        if (g.fault == FAKE_PULSE_REFUSE) {
            send_error(place, tag, PA_ERR_ACCESS);
            return;
        }
        g.clients[place]->stalled = 1;
        if (g.fault == FAKE_PULSE_HANG_UP) {
            (void)shutdown(g.clients[place]->fd, SHUT_RDWR);
        }
        return;
    }
    switch (command) {
        case CMD_AUTH: answer_value(place, tag, PROTOCOL_VERSION); break;
        case CMD_CLIENT_NAME: answer_value(place, tag, 1U); break;
        case CMD_SINK_INFO: answer_sink_info(place, tag, &r); break;
        case CMD_SINK_LIST: answer_list(place, tag, &g.sinks); break;
        case CMD_SOURCE_LIST: answer_list(place, tag, &g.sources); break;
        case CMD_CREATE_PLAYBACK: answer_create(place, tag, &r, 0); break;
        case CMD_CREATE_RECORD: answer_create(place, tag, &r, 1); break;
        default: send_ack(place, tag); break;
    }
}

static void
drop_client(int place) {
    (void)close(g.clients[place]->fd);
    free(g.clients[place]);
    g.clients[place] = NULL;
    g.seen.clients--;
    if (g.stream_client == place) {
        g.stream_client = -1;
    }
}

/* Read what client @p place sent: one read, then every whole packet of it. */
static void
serve_client(int place) {
    client* c = g.clients[place];
    const ssize_t n = recv(c->fd, c->packet + c->have, sizeof c->packet - c->have, 0);
    if (n <= 0) {
        if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
            drop_client(place);
        }
        return;
    }
    c->have += (size_t)n;
    while (c->have >= DESCRIPTOR_BYTES) {
        const size_t len = raw_u32(c->packet);
        assert(len <= MAX_PACKET);
        if (c->have < DESCRIPTOR_BYTES + len) {
            break;
        }
        if (raw_u32(c->packet + 4) == NO_INDEX) {
            handle_command(place, c->packet + DESCRIPTOR_BYTES, len);
        } else {
            g.seen.bytes += len;
            if (g.refill && !c->stalled) {
                ask_stream_for((uint32_t)len);
            }
        }
        c->have -= DESCRIPTOR_BYTES + len;
        DSD_MEMMOVE(c->packet, c->packet + DESCRIPTOR_BYTES + len, c->have);
    }
}

static void
accept_client(void) {
    const int fd = accept(g.listener, NULL, NULL);
    if (fd < 0) {
        return;
    }
#ifdef SO_NOSIGPIPE
    const int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i] == NULL) {
            g.clients[i] = calloc(1, sizeof(client));
            assert(g.clients[i] != NULL);
            g.clients[i]->fd = fd;
            g.seen.connections++;
            g.seen.clients++;
            return;
        }
    }
    assert(!"too many clients");
}

static void*
serve(void* arg) {
    (void)arg;
    for (;;) {
        struct pollfd fds[MAX_CLIENTS + 2];
        DSD_MEMSET(fds, 0, sizeof fds);
        (void)pthread_mutex_lock(&g.mu);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            fds[i].fd = g.clients[i] != NULL ? g.clients[i]->fd : -1;
            fds[i].events = POLLIN;
        }
        (void)pthread_mutex_unlock(&g.mu);
        fds[MAX_CLIENTS].fd = g.listener;
        fds[MAX_CLIENTS].events = POLLIN;
        fds[MAX_CLIENTS + 1].fd = g.wake[0];
        fds[MAX_CLIENTS + 1].events = POLLIN;
        if (poll(fds, MAX_CLIENTS + 2, -1) < 0) {
            assert(errno == EINTR);
            continue;
        }
        if (fds[MAX_CLIENTS + 1].revents != 0) {
            return NULL;
        }
        (void)pthread_mutex_lock(&g.mu);
        const unsigned int delay_ms = g.delay_ms;
        (void)pthread_mutex_unlock(&g.mu);
        if (delay_ms > 0U) {
            const struct timespec nap = {(time_t)(delay_ms / 1000U), (long)(delay_ms % 1000U) * 1000000L};
            (void)nanosleep(&nap, NULL);
        }
        (void)pthread_mutex_lock(&g.mu);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (fds[i].fd >= 0 && fds[i].revents != 0) {
                serve_client(i);
            }
        }
        if (fds[MAX_CLIENTS].revents != 0) {
            accept_client();
        }
        (void)pthread_mutex_unlock(&g.mu);
    }
}

/* ---- The test's side ---- */

int
fake_pulse_start(const char* path) {
    struct sockaddr_un addr;
    DSD_MEMSET(&g, 0, sizeof g);
    DSD_MEMSET(&addr, 0, sizeof addr);
    g.appetite = 1U << 20;
    g.refill = 1;
    g.stream_client = -1;
    addr.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof addr.sun_path);
    DSD_SNPRINTF(addr.sun_path, sizeof addr.sun_path, "%s", path);
    DSD_SNPRINTF(g.path, sizeof g.path, "%s", path);
    g.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g.listener < 0) {
        return -1;
    }
    if (bind(g.listener, (const struct sockaddr*)&addr, sizeof addr) != 0 || listen(g.listener, MAX_CLIENTS) != 0) {
        const int why = errno;
        (void)close(g.listener);
        (void)unlink(g.path);
        errno = why;
        return -1;
    }
    int rc = pipe(g.wake);
    assert(rc == 0);
    rc = pthread_mutex_init(&g.mu, NULL);
    assert(rc == 0);
    rc = pthread_create(&g.thread, NULL, serve, NULL);
    assert(rc == 0);
    return 0;
}

void
fake_pulse_stop(void) {
    const ssize_t woke = write(g.wake[1], "", 1U);
    assert(woke == 1);
    const int rc = pthread_join(g.thread, NULL);
    assert(rc == 0);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i] != NULL) {
            drop_client(i);
        }
    }
    (void)close(g.listener);
    (void)close(g.wake[0]);
    (void)close(g.wake[1]);
    (void)unlink(g.path);
    (void)pthread_mutex_destroy(&g.mu);
}

static void
set_devices(device_list* list, const fake_pulse_device* devices, size_t count) {
    assert(count <= MAX_DEVICES);
    (void)pthread_mutex_lock(&g.mu);
    list->count = count;
    for (size_t i = 0; i < count; i++) {
        list->items[i].index = devices[i].index;
        DSD_SNPRINTF(list->items[i].name, sizeof list->items[i].name, "%s", devices[i].name);
    }
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_set_sinks(const fake_pulse_device* sinks, size_t count) {
    set_devices(&g.sinks, sinks, count);
}

void
fake_pulse_set_sources(const fake_pulse_device* sources, size_t count) {
    set_devices(&g.sources, sources, count);
}

void
fake_pulse_set_loose(int loose) {
    (void)pthread_mutex_lock(&g.mu);
    g.loose = loose;
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_set_attach(const char* name) {
    (void)pthread_mutex_lock(&g.mu);
    DSD_SNPRINTF(g.attach, sizeof g.attach, "%s", name != NULL ? name : "");
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_set_fault(fake_pulse_request request, fake_pulse_fault fault) {
    (void)pthread_mutex_lock(&g.mu);
    g.faulty = request;
    g.fault = fault;
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_set_delay_ms(unsigned int delay_ms) {
    (void)pthread_mutex_lock(&g.mu);
    g.delay_ms = delay_ms;
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_set_appetite(uint32_t bytes, int refill) {
    (void)pthread_mutex_lock(&g.mu);
    g.appetite = bytes;
    g.refill = refill;
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_ask_for(uint32_t bytes) {
    (void)pthread_mutex_lock(&g.mu);
    ask_stream_for(bytes);
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_move(const fake_pulse_device* device) {
    writer w;
    (void)pthread_mutex_lock(&g.mu);
    begin(&w, g.stream_records ? CMD_RECORD_MOVED : CMD_PLAYBACK_MOVED, NO_INDEX);
    put_u32(&w, STREAM_CHANNEL);
    put_u32(&w, device->index);
    put_string(&w, device->name);
    put_bool(&w, 0);
    for (int i = g.stream_records ? 2 : 0; i < 4; i++) {
        put_u32(&w, 4096U);
    }
    put_usec(&w, 0U);
    send_packet(g.stream_client, &w);
    (void)pthread_mutex_unlock(&g.mu);
}

void
fake_pulse_kill_stream(void) {
    writer w;
    (void)pthread_mutex_lock(&g.mu);
    begin(&w, g.stream_records ? CMD_RECORD_KILLED : CMD_PLAYBACK_KILLED, NO_INDEX);
    put_u32(&w, STREAM_CHANNEL);
    send_packet(g.stream_client, &w);
    (void)pthread_mutex_unlock(&g.mu);
}

fake_pulse_seen
fake_pulse_look(void) {
    (void)pthread_mutex_lock(&g.mu);
    const fake_pulse_seen seen = g.seen;
    (void)pthread_mutex_unlock(&g.mu);
    return seen;
}
