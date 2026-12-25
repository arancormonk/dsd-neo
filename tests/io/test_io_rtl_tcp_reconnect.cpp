// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * rtl_tcp connection handling (issue #518 B3, B4, B13, B16, B17), against a scripted fake rtl_tcp server on loopback.
 *
 * The server sends the 12-byte dongle_info_t header ("RTL0", tuner type, gain count, all it sends before I/Q) and then
 * u8 I/Q in a pattern that names each byte's place in its pair (I bytes at or above 0x80, Q bytes below) and the phase
 * it was sent in ("first" right after the header, "pre" before the server got any command on the connection, "post"
 * after). It parses the 5-byte commands it is sent and keeps the state a real server would (frequency, rate, gain mode
 * and gain, register 0x19 as test mode and the digital AGC last wrote it, ...), starting each connection from
 * defaults unlike a fresh server's, as a server restarted with other settings would.
 *
 * Device level, the test standing in for the stream's controller (it takes, publishes and releases each reconnected
 * connection the reader hands over): the exact header parser keeps the first I/Q bytes; the session's first open
 * succeeds and is cancellable; stops at every point of the reconnect join promptly; setters fail with no connection,
 * and the reconnect replays the last effective settings and the rtl_tcp gain policy; sends are whole and bound to their
 * connection; the discard path keeps I/Q pairing in the ring and the capture.
 *
 * Stream level, through a real stream and its controller thread: commands apply while the server is gone, the
 * pre-configuration I/Q of a reconnect never reaches the capture, stops with the hand-off queued or taken join, a
 * controller that cannot start fails the start, and an exit request during an outage ends the session promptly.
 */

#include <assert.h>
#include <atomic>
#include <cmath>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_ring.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <errno.h>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>
#include <vector>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/runtime/analog_channel.h"
#include "fake_getaddrinfo.h"
#include "rtl_stream_shared.hpp"
#include "rtl_stream_test_support.h"
#include "test_env.h"
#include "test_support.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
#include <xmmintrin.h>
#endif

struct rtl_device;

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)

namespace {

constexpr uint64_t kWaitMs = 5000U;
/* How long a flood of commands may take to fill the socket buffers of a server that stopped reading. */
constexpr uint64_t kFillWaitMs = 30000U;
/* How soon a stop or an exit request takes effect where everything waits a 50 ms slice at a time: well inside this
 * even under a sanitizer on a loaded runner, while a wait that cannot be cancelled (a back-off of up to 2 s, a send
 * blocked for its whole 2 s budget) does not end inside it. */
constexpr uint64_t kPromptMs = 1000U;
/* rtl_device_set_gain()'s automatic gain (the device's AUTO_GAIN). */
constexpr int kAutoGain = -100;
/* The receive timeout and the run of timeouts that make a stall here (DSD_NEO_TCP_RCVTIMEO, _MAX_TIMEOUTS). */
constexpr unsigned int kRcvTimeoMs = 200U;

/* The I/Q pattern: each byte's value names its place in the pair and the phase it was sent in. */
enum : int { PHASE_FIRST = 0, PHASE_PRE = 1, PHASE_POST = 2 };

unsigned char
pattern_byte(int phase, uint64_t offset) {
    static const unsigned char kI[3] = {0xF0U, 0xC0U, 0xE0U};
    static const unsigned char kQ[3] = {0x10U, 0x40U, 0x20U};
    return (offset & 1U) == 0U ? kI[phase] : kQ[phase];
}

int
byte_phase(unsigned char b) {
    switch (b) {
        case 0xF0U:
        case 0x10U: return PHASE_FIRST;
        case 0xC0U:
        case 0x40U: return PHASE_PRE;
        case 0xE0U:
        case 0x20U: return PHASE_POST;
        default: return -1;
    }
}

uint64_t
now_ms(void) {
    return dsd_realtime_mono_ms();
}

template <typename Pred>
bool
wait_until(Pred pred, uint64_t timeout_ms) {
    const uint64_t deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        if (pred()) {
            return true;
        }
        dsd_sleep_ms(1U);
    }
    return pred();
}

/* Start a thread (dsd_thread_create() expands at its call site, so once here). */
void
start_thread(dsd_thread_t* thread, dsd_thread_fn fn, void* arg) {
    const int created = dsd_thread_create(thread, fn, arg);
    assert(created == 0);
}

/* ---- The fake rtl_tcp server ---- */

struct cmd_rec {
    uint8_t id;
    uint32_t param;
};

/* What a real server would hold after the commands it got. */
struct server_model {
    uint32_t freq = 100000000U;
    uint32_t rate = 2400000U;
    int gain_manual = 1;
    int gain = 496;
    int reg19 = 0x25; /* digital AGC on */
    int ppm = 17;
    int bias = 1;
    int direct_sampling = 0;
    int offset = 0;
};

void
model_apply(server_model* m, uint8_t id, uint32_t p) {
    switch (id) {
        case 0x01: m->freq = p; break;
        case 0x02: m->rate = p; break;
        case 0x03: m->gain_manual = (int)p; break;
        case 0x04: m->gain = (int)p; break;
        case 0x05: m->ppm = (int)p; break;
        case 0x07: m->reg19 = p != 0U ? 0x03 : 0x05; break; /* rtlsdr_set_testmode() */
        case 0x08: m->reg19 = p != 0U ? 0x25 : 0x05; break; /* rtlsdr_set_agc_mode() */
        case 0x09: m->direct_sampling = (int)p; break;
        case 0x0A: m->offset = (int)p; break;
        case 0x0E: m->bias = (int)p; break;
        default: break;
    }
}

/* How the server treats one connection. */
struct conn_script {
    int send_header = 1;
    int magic_ok = 1;
    uint32_t gain_count = 29U;
    uint32_t tuner_type = 5U;         /* the header's RTLSDR_TUNER_* (5: R820T) */
    std::vector<size_t> header_parts; /* the header in these parts (empty: whole) */
    unsigned int header_gap_ms = 0U;
    size_t first_bytes = 0U;   /* this many I/Q bytes in the "first" phase after the header */
    int pre_until_command = 0; /* stream the "pre" phase until the first command arrives */
    /* When set: these "pre" fragments once, then nothing until the first command arrives (then chunks). */
    std::vector<size_t> pre_chunks;
    int hold_last_pre = 0; /* the last "pre" fragment waits for pre_go */
    int stream = 1;
    std::vector<size_t> chunks; /* the I/Q in chunks of these sizes, in turn (empty: 4096) */
    unsigned int chunk_gap_ms = 2U;
    int read_commands = 1;
    /* The listener's receive buffer (0: the system default), taken from the script server_reset() is given. It is set
     * before any connection is accepted: a buffer shrunk after the handshake leaves the window already advertised
     * open (macOS), so a server that stops reading would take that much longer to push back. */
    int rcvbuf = 0;
};

struct server_conn {
    std::vector<cmd_rec> cmds;
    server_model model;
    uint64_t sent = 0U;
    uint64_t pre_sent = 0U;
    int ended = 0;
};

struct fake_server {
    dsd_mutex_t lock{};
    int port = 0;
    dsd_socket_t listener = DSD_INVALID_SOCKET;
    std::atomic<int> quit{0};
    std::atomic<int> up{1};
    std::atomic<int> kill{0};
    std::atomic<int> paused{0};        /* the connection stays, its I/Q stops */
    std::atomic<int> pre_go{0};        /* a held last "pre" fragment may go */
    std::atomic<int> listening{0};     /* the listener is open */
    std::atomic<int> connected{0};     /* serving a connection */
    std::atomic<int> want_rcvbuf{0};   /* the listener's receive buffer server_reset() asked for */
    std::atomic<int> listen_rcvbuf{0}; /* the receive buffer the open listener was made with */
    std::vector<conn_script> scripts;
    conn_script fallback;
    std::vector<server_conn> conns;
    dsd_thread_t thread{};
};

fake_server g_srv;

dsd_socket_t
open_listener(int port, int rcvbuf, int* out_port) {
    const dsd_socket_t s = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    if (s == DSD_INVALID_SOCKET) {
        return s;
    }
    int one = 1;
    (void)dsd_socket_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (rcvbuf > 0) {
        (void)dsd_socket_setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    }
    struct sockaddr_in addr;
    DSD_MEMSET(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(0x7F000001U);
    if (dsd_socket_bind(s, reinterpret_cast<const struct sockaddr*>(&addr), (int)sizeof addr) != 0
        || dsd_socket_listen(s, 4) != 0) {
        dsd_socket_close(s);
        return DSD_INVALID_SOCKET;
    }
    if (out_port != nullptr) {
        socklen_t len = sizeof addr;
        assert(getsockname(s, reinterpret_cast<struct sockaddr*>(&addr), &len) == 0);
        *out_port = (int)ntohs(addr.sin_port);
    }
    return s;
}

bool
server_stop_serving(void) {
    return g_srv.quit.load() != 0 || g_srv.kill.load() != 0;
}

/* Send all of @p len bytes unless the connection ends or is to end. */
bool
server_send(dsd_socket_t sock, const unsigned char* buf, size_t len, size_t* out_sent) {
    size_t sent = 0U;
    while (sent < len && !server_stop_serving()) {
        const int n = dsd_socket_send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        const int e = dsd_socket_get_error();
        if (n < 0 && (e == EAGAIN || e == EWOULDBLOCK || e == EINTR)) {
            continue;
        }
        if (out_sent != nullptr) {
            *out_sent = sent;
        }
        return false;
    }
    if (out_sent != nullptr) {
        *out_sent = sent;
    }
    return sent == len;
}

void
server_serve(dsd_socket_t sock, const conn_script& sc, size_t idx) {
    (void)dsd_socket_set_send_timeout(sock, 20U);
    if (sc.send_header != 0) {
        unsigned char hdr[12] = {'R', 'T', 'L', '0', 0, 0, 0, 5, 0, 0, 0, 0};
        if (sc.magic_ok == 0) {
            hdr[0] = 'X';
        }
        hdr[4] = (unsigned char)(sc.tuner_type >> 24);
        hdr[5] = (unsigned char)(sc.tuner_type >> 16);
        hdr[6] = (unsigned char)(sc.tuner_type >> 8);
        hdr[7] = (unsigned char)sc.tuner_type;
        hdr[8] = (unsigned char)(sc.gain_count >> 24);
        hdr[9] = (unsigned char)(sc.gain_count >> 16);
        hdr[10] = (unsigned char)(sc.gain_count >> 8);
        hdr[11] = (unsigned char)sc.gain_count;
        const std::vector<size_t> parts = sc.header_parts.empty() ? std::vector<size_t>{sizeof hdr} : sc.header_parts;
        size_t off = 0U;
        for (size_t i = 0; i < parts.size() && off < sizeof hdr; ++i) {
            if (i > 0U) {
                dsd_sleep_ms(sc.header_gap_ms);
            }
            if (!server_send(sock, hdr + off, parts[i], nullptr)) {
                break;
            }
            off += parts[i];
        }
    }
    std::vector<unsigned char> buf(65536U);
    unsigned char carry[5];
    size_t carry_len = 0U;
    size_t chunk_idx = 0U;
    size_t pre_idx = 0U;
    while (!server_stop_serving()) {
        if (sc.read_commands != 0) {
            for (;;) {
                if (dsd_socket_wait(sock, DSD_SOCKET_WAIT_READ, 0U) <= 0) {
                    break;
                }
                const int n = dsd_socket_recv(sock, buf.data(), 4096U, 0);
                if (n <= 0) {
                    goto done;
                }
                dsd_mutex_lock(&g_srv.lock);
                for (int i = 0; i < n; ++i) {
                    carry[carry_len++] = buf[(size_t)i];
                    if (carry_len == 5U) {
                        const uint32_t p = ((uint32_t)carry[1] << 24) | ((uint32_t)carry[2] << 16)
                                           | ((uint32_t)carry[3] << 8) | (uint32_t)carry[4];
                        g_srv.conns[idx].cmds.push_back({carry[0], p});
                        model_apply(&g_srv.conns[idx].model, carry[0], p);
                        carry_len = 0U;
                    }
                }
                dsd_mutex_unlock(&g_srv.lock);
            }
        }
        dsd_mutex_lock(&g_srv.lock);
        const uint64_t base = g_srv.conns[idx].sent;
        const int no_command = g_srv.conns[idx].cmds.empty() ? 1 : 0;
        dsd_mutex_unlock(&g_srv.lock);
        size_t want = 0U;
        int pre = 0;
        if (!sc.pre_chunks.empty() && no_command != 0) {
            const bool held = sc.hold_last_pre != 0 && pre_idx + 1U == sc.pre_chunks.size() && g_srv.pre_go.load() == 0;
            want = (pre_idx < sc.pre_chunks.size() && !held) ? sc.pre_chunks[pre_idx++] : 0U;
            pre = 1;
        } else if (sc.stream != 0 && g_srv.paused.load() == 0) {
            want = sc.chunks.empty() ? 4096U : sc.chunks[chunk_idx++ % sc.chunks.size()];
            pre = (sc.pre_until_command != 0 && no_command != 0) ? 1 : 0;
        }
        if (want > 0U) {
            for (size_t i = 0; i < want; ++i) {
                const uint64_t k = base + i;
                int phase = (pre != 0) ? PHASE_PRE : PHASE_POST;
                if (k < sc.first_bytes) {
                    phase = PHASE_FIRST;
                }
                buf[i] = pattern_byte(phase, k);
            }
            /* Counted before it goes out, so the client never reads a byte the count does not hold yet. */
            dsd_mutex_lock(&g_srv.lock);
            g_srv.conns[idx].sent += want;
            if (pre != 0) {
                g_srv.conns[idx].pre_sent += want;
            }
            dsd_mutex_unlock(&g_srv.lock);
            size_t sent = 0U;
            const bool ok = server_send(sock, buf.data(), want, &sent);
            dsd_mutex_lock(&g_srv.lock);
            g_srv.conns[idx].sent -= want - sent;
            if (pre != 0) {
                g_srv.conns[idx].pre_sent -= want - sent;
            }
            dsd_mutex_unlock(&g_srv.lock);
            if (!ok) {
                if (server_stop_serving()) {
                    break;
                }
                goto done;
            }
        }
        dsd_sleep_ms(sc.stream != 0 ? sc.chunk_gap_ms : 2U);
    }
done:
    dsd_socket_shutdown(sock, SHUT_RDWR);
    dsd_socket_close(sock);
    dsd_mutex_lock(&g_srv.lock);
    g_srv.conns[idx].ended = 1;
    dsd_mutex_unlock(&g_srv.lock);
}

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
server_main(void* arg) {
    (void)arg;
    while (g_srv.quit.load() == 0) {
        if (g_srv.listener != DSD_INVALID_SOCKET && g_srv.listen_rcvbuf.load() != g_srv.want_rcvbuf.load()) {
            dsd_socket_close(g_srv.listener);
            g_srv.listener = DSD_INVALID_SOCKET;
        }
        if (g_srv.up.load() != 0 && g_srv.listener == DSD_INVALID_SOCKET) {
            const int rcvbuf = g_srv.want_rcvbuf.load();
            g_srv.listener = open_listener(g_srv.port, rcvbuf, nullptr);
            if (g_srv.listener != DSD_INVALID_SOCKET) {
                g_srv.listen_rcvbuf.store(rcvbuf);
            }
        }
        if (g_srv.up.load() == 0 && g_srv.listener != DSD_INVALID_SOCKET) {
            dsd_socket_close(g_srv.listener);
            g_srv.listener = DSD_INVALID_SOCKET;
        }
        g_srv.listening.store(g_srv.listener != DSD_INVALID_SOCKET ? 1 : 0);
        if (g_srv.listener == DSD_INVALID_SOCKET || dsd_socket_wait(g_srv.listener, DSD_SOCKET_WAIT_READ, 5U) <= 0) {
            dsd_sleep_ms(2U);
            continue;
        }
        const dsd_socket_t sock = dsd_socket_accept(g_srv.listener, nullptr, nullptr);
        if (sock == DSD_INVALID_SOCKET) {
            continue;
        }
        dsd_mutex_lock(&g_srv.lock);
        conn_script sc = g_srv.fallback;
        if (!g_srv.scripts.empty()) {
            sc = g_srv.scripts.front();
            g_srv.scripts.erase(g_srv.scripts.begin());
        }
        g_srv.conns.emplace_back();
        const size_t idx = g_srv.conns.size() - 1U;
        dsd_mutex_unlock(&g_srv.lock);
        if (sc.rcvbuf > 0) {
            /* The same size again on the accepted socket: the listener's sets the window the handshake advertises,
             * and setting it here as well keeps macOS from growing the buffer by autotuning, which a server that stops
             * reading would otherwise take megabytes and seconds to fill. */
            (void)dsd_socket_setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sc.rcvbuf, sizeof sc.rcvbuf);
        }
        g_srv.kill.store(0);
        g_srv.connected.store(1);
        server_serve(sock, sc, idx);
        g_srv.connected.store(0);
    }
    if (g_srv.listener != DSD_INVALID_SOCKET) {
        dsd_socket_close(g_srv.listener);
        g_srv.listener = DSD_INVALID_SOCKET;
    }
    DSD_THREAD_RETURN;
}

void
server_start(void) {
    assert(dsd_mutex_init(&g_srv.lock) == 0);
    g_srv.listener = open_listener(0, 0, &g_srv.port);
    assert(g_srv.listener != DSD_INVALID_SOCKET && g_srv.port > 0);
    start_thread(&g_srv.thread, server_main, nullptr);
}

void
server_shutdown(void) {
    g_srv.quit.store(1);
    dsd_thread_join(g_srv.thread);
    dsd_mutex_destroy(&g_srv.lock);
}

void server_kill(void);

/* Forget every connection and script; @p fallback serves every connection with no script queued. */
void
server_reset(const conn_script& fallback) {
    if (g_srv.connected.load() != 0) {
        server_kill();
    }
    g_srv.want_rcvbuf.store(fallback.rcvbuf);
    g_srv.up.store(1);
    assert(wait_until(
        [] { return g_srv.listening.load() != 0 && g_srv.listen_rcvbuf.load() == g_srv.want_rcvbuf.load(); }, kWaitMs));
    dsd_mutex_lock(&g_srv.lock);
    g_srv.scripts.clear();
    g_srv.fallback = fallback;
    g_srv.conns.clear();
    dsd_mutex_unlock(&g_srv.lock);
    g_srv.kill.store(0);
    g_srv.pre_go.store(0);
}

void
server_queue(const conn_script& sc) {
    dsd_mutex_lock(&g_srv.lock);
    g_srv.scripts.push_back(sc);
    dsd_mutex_unlock(&g_srv.lock);
}

size_t
server_conn_count(void) {
    dsd_mutex_lock(&g_srv.lock);
    const size_t n = g_srv.conns.size();
    dsd_mutex_unlock(&g_srv.lock);
    return n;
}

server_conn
server_conn_get(size_t idx) {
    dsd_mutex_lock(&g_srv.lock);
    assert(idx < g_srv.conns.size());
    server_conn c = g_srv.conns[idx];
    dsd_mutex_unlock(&g_srv.lock);
    return c;
}

/* End the connection being served, as a server that went away does. */
void
server_kill(void) {
    const size_t n = server_conn_count();
    assert(n > 0U);
    g_srv.kill.store(1);
    assert(wait_until([&] { return server_conn_get(n - 1U).ended != 0; }, kWaitMs));
}

/* Commands with id @p id the connection @p idx got. */
std::vector<uint32_t>
server_params(size_t idx, uint8_t id) {
    std::vector<uint32_t> out;
    const server_conn connection = server_conn_get(idx);
    for (const cmd_rec& c : connection.cmds) {
        if (c.id == id) {
            out.push_back(c.param);
        }
    }
    return out;
}

/* ---- A device on its own, the test playing its controller ---- */

/* Each test holds its rig on the heap (r_owner): the device, the controller's threads and the hooks keep its address
 * in globals. */
struct dev_rig {
    input_ring_state ring{};
    rtl_device* dev = nullptr;
    /* The controller: takes, publishes and releases every hand-off, unless held. It reads the hold and takes a hand-off
       under hold_lock, so once rig_hold() returns it takes none until the hold is released. */
    dsd_mutex_t hold_lock{};
    std::atomic<int> hold{0};
    std::atomic<int> quit{0};
    std::atomic<int> taken{0};
    std::atomic<int> published{0};
    std::atomic<int> failed{0};
    std::atomic<int> released{0};
    std::atomic<int> resume_rc{0};
    dsd_thread_t controller{};
    /* The ring's reader: every I/Q pair checked (I above zero, Q below), every float's phase kept. */
    std::atomic<int> drain_quit{0};
    std::atomic<uint64_t> floats{0U};
    std::atomic<uint64_t> misaligned{0U};
    std::atomic<int> draining{0}; /* holds a block from the ring that floats does not count yet */
    dsd_mutex_t phases_lock{};
    std::vector<int> phases;
    dsd_thread_t drainer{};
    /* The I/Q capture */
    dsd_iq_capture_writer* writer = nullptr;
    char dir[DSD_TEST_PATH_MAX] = {};
    char data_path[DSD_TEST_PATH_MAX] = {};
    char meta_path[DSD_TEST_PATH_MAX] = {};
};

void
rig_post(void* ctx) {
    (void)ctx;
}

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
rig_controller(void* arg) {
    auto* r = static_cast<dev_rig*>(arg);
    while (r->quit.load() == 0) {
        dsd_mutex_lock(&r->hold_lock);
        const int took = (r->hold.load() == 0 && rtl_device_tcp_handoff_take(r->dev) != 0) ? 1 : 0;
        dsd_mutex_unlock(&r->hold_lock);
        if (took != 0) {
            r->taken.fetch_add(1);
            char why[128] = {};
            if (rtl_device_tcp_publish_handoff(r->dev, why, sizeof why) == 0) {
                r->published.fetch_add(1);
                r->resume_rc.store(rtl_device_resume_stream(r->dev));
                r->released.fetch_add(1);
            } else {
                r->failed.fetch_add(1);
            }
            continue;
        }
        dsd_sleep_ms(1U);
    }
    DSD_THREAD_RETURN;
}

/* Hold (@p on 1) or release the controller's hand-offs. */
void
rig_hold(dev_rig& r, int on) {
    dsd_mutex_lock(&r.hold_lock);
    r.hold.store(on);
    dsd_mutex_unlock(&r.hold_lock);
}

int
float_phase(float v) {
    const float a = v < 0.0f ? -v : v;
    const float levels[3] = {(240.0f - 127.5f) / 127.5f, (192.0f - 127.5f) / 127.5f, (224.0f - 127.5f) / 127.5f};
    for (int p = 0; p < 3; ++p) {
        if (a > levels[p] - 0.01f && a < levels[p] + 0.01f) {
            return p;
        }
    }
    return -1;
}

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
rig_drain(void* arg) {
    auto* r = static_cast<dev_rig*>(arg);
    std::vector<float> block(8192U);
    uint64_t index = 0U;
    while (r->drain_quit.load() == 0) {
        if (input_ring_used(&r->ring) == 0U) {
            dsd_sleep_ms(1U);
            continue;
        }
        r->draining.store(1);
        const int got = input_ring_read_block(&r->ring, block.data(), block.size());
        if (got <= 0) {
            r->draining.store(0);
            continue;
        }
        dsd_mutex_lock(&r->phases_lock);
        for (int i = 0; i < got; ++i, ++index) {
            const float v = block[(size_t)i];
            const bool is_i = (index & 1U) == 0U;
            if ((is_i && !(v > 0.0f)) || (!is_i && !(v < 0.0f))) {
                r->misaligned.fetch_add(1U);
            }
            if (r->phases.size() < (size_t)8U * 1024U * 1024U) {
                r->phases.push_back(float_phase(v));
            }
        }
        dsd_mutex_unlock(&r->phases_lock);
        r->floats.fetch_add((uint64_t)got);
        r->draining.store(0);
    }
    DSD_THREAD_RETURN;
}

void
rig_open_capture(dev_rig& r) {
    assert(dsd_test_mkdtemp(r.dir, sizeof r.dir, "dsdneo_rtl_tcp") != nullptr);
    assert(dsd_test_path_join(r.data_path, sizeof r.data_path, r.dir, "capture.iq") == 0);
    assert(dsd_test_path_join(r.meta_path, sizeof r.meta_path, r.dir, "capture.iq.json") == 0);
    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    DSD_SNPRINTF(cfg.data_path, sizeof cfg.data_path, "%s", r.data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof cfg.metadata_path, "%s", r.meta_path);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof cfg.capture_stage, "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 960000U;
    cfg.center_frequency_hz = 851012500U;
    cfg.capture_center_frequency_hz = 851012500U;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 16U;
    cfg.post_downsample = 1U;
    cfg.demod_rate_hz = 60000U;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof cfg.source_backend, "%s", "rtl_tcp");
    DSD_SNPRINTF(cfg.source_args, sizeof cfg.source_args, "%s", "127.0.0.1");
    char err[256] = {};
    const int rc = dsd_iq_capture_open(&cfg, &r.writer, err, sizeof err);
    if (rc != DSD_IQ_OK || r.writer == nullptr) {
        DSD_FPRINTF(stderr, "capture open: %s\n", err);
    }
    assert(rc == DSD_IQ_OK && r.writer != nullptr);
}

/* Open the device on the fake server, named @p host: its first connection, the controller, the ring's reader and,
 * with @p capture, an I/Q capture. With @p offset hardware offset tuning is on, so nothing rotates the ring's I/Q. */
void
rig_open(dev_rig& r, int capture, int offset, const char* host = "127.0.0.1") {
    assert(input_ring_init(&r.ring, 1U << 20) == 0);
    assert(dsd_mutex_init(&r.phases_lock) == 0);
    assert(dsd_mutex_init(&r.hold_lock) == 0);
    r.dev = rtl_device_create_tcp(host, g_srv.port, &r.ring, 0);
    assert(r.dev != nullptr);
    rtl_device_set_recovery_callback(r.dev, rig_post, &r);
    if (offset != 0) {
        assert(rtl_device_set_offset_tuning_enabled(r.dev, 1) == 0);
    }
    if (capture != 0) {
        rig_open_capture(r);
        rtl_device_set_iq_capture_writer(r.dev, r.writer);
    }
    start_thread(&r.controller, rig_controller, &r);
    start_thread(&r.drainer, rig_drain, &r);
}

void
rig_start(const dev_rig& r) {
    assert(rtl_device_start_async(r.dev, 16384U) == 0);
}

/* Stop the device (within @p bound_ms) and take everything down. */
void
rig_close(dev_rig& r, uint64_t bound_ms = 2000U) {
    const uint64_t t0 = now_ms();
    (void)rtl_device_stop_async(r.dev);
    assert(now_ms() - t0 < bound_ms);
    r.quit.store(1);
    dsd_thread_join(r.controller);
    r.drain_quit.store(1);
    dsd_thread_join(r.drainer);
    rtl_device_set_recovery_callback(r.dev, nullptr, nullptr);
    rtl_device_set_iq_capture_writer(r.dev, nullptr);
    rtl_device_destroy(r.dev);
    r.dev = nullptr;
    if (r.writer != nullptr) {
        const dsd_iq_capture_final_stats stats{};
        dsd_iq_capture_close(r.writer, &stats);
        r.writer = nullptr;
    }
    input_ring_destroy(&r.ring);
    dsd_mutex_destroy(&r.phases_lock);
    dsd_mutex_destroy(&r.hold_lock);
}

std::vector<unsigned char>
read_file(const char* path) {
    std::vector<unsigned char> out;
    FILE* f = dsd_fopen_private(path, "rb");
    assert(f != nullptr);
    unsigned char buf[65536];
    size_t n = 0U;
    while ((n = fread(buf, 1U, sizeof buf, f)) > 0U) {
        out.insert(out.end(), buf, buf + n);
    }
    (void)fclose(f);
    return out;
}

const char* const kCaptureFiles[] = {"capture.iq", "capture.iq.json", nullptr};

void
rig_remove_capture(dev_rig& r) {
    assert(dsd_test_remove_temp_dir(r.dir, kCaptureFiles) == 0);
}

uint64_t
rig_generation(const dev_rig& r) {
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    return st.generation;
}

/* Wait until the drainer counted everything in the ring, the ring's writer being held. */
void
wait_drained(const dev_rig& r) {
    assert(wait_until([&] { return input_ring_used(&r.ring) == 0U && r.draining.load() == 0; }, kWaitMs));
}

/* Wait until a connection of @p dev with generation @p gen is published and released to the reader (by the test's
 * controller, or a stream's). */
void
wait_generation_of(rtl_device* dev, uint64_t gen) {
    assert(wait_until(
        [&] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(dev, &st);
            return st.generation == gen && st.handoff == RTL_TEST_TCP_HANDOFF_NONE;
        },
        kWaitMs));
}

void
wait_generation(const dev_rig& r, uint64_t gen) {
    wait_generation_of(r.dev, gen);
}

/* Wait until the server's connection @p idx exists and got @p n commands. */
void
wait_commands(size_t idx, size_t n) {
    assert(wait_until([&] { return server_conn_count() > idx && server_conn_get(idx).cmds.size() >= n; }, kWaitMs));
}

/* Wait until the server's connection @p idx holds a state @p pred accepts (its commands are parsed as they come), and
 * return it. */
template <typename Pred>
server_model
wait_model(size_t idx, Pred pred) {
    server_model m;
    const bool ok = wait_until(
        [&] {
            if (server_conn_count() <= idx) {
                return false;
            }
            m = server_conn_get(idx).model;
            return pred(m);
        },
        kWaitMs);
    assert(ok);
    return m;
}

/* Wait until the server's connection @p idx parsed every command sent before now: one more (a PPM value of its own)
 * goes out behind them; returns the state then. */
server_model
sync_server(rtl_device* dev, size_t idx) {
    static int marker = 40;
    const int ppm = ++marker;
    assert(rtl_device_set_ppm(dev, ppm) == 0);
    return wait_model(idx, [&](const server_model& m) { return m.ppm == ppm; });
}

/* Lose the connection and wait until the device let it go: no stream, or (the controller being quick) another
 * connection published already. */
void
lose_connection(const dev_rig& r) {
    const uint64_t gen = rig_generation(r);
    server_kill();
    assert(wait_until([&] { return rig_generation(r) != gen; }, kWaitMs));
}

conn_script
default_script(void) {
    return conn_script{};
}

/* ---- Header ---- */

/* header_has_no_gain_table: standard rtl_tcp sends the 12-byte header and then I/Q. With a nonzero gain count in it,
 * the first I/Q bytes (here 116, the gain count times four, which a gain-table skip would eat) reach the capture and
 * the ring intact, in pairs. */
void
test_header_has_no_gain_table(void) {
    conn_script sc;
    sc.gain_count = 29U;
    sc.first_bytes = (size_t)29U * 4U;
    server_reset(sc);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 1, 1);
    rig_start(r);
    assert(wait_until([&] { return r.floats.load() >= 65536U; }, kWaitMs));
    rig_close(r);
    const std::vector<unsigned char> data = read_file(r.data_path);
    assert(data.size() >= 4096U);
    for (size_t i = 0; i < sc.first_bytes; ++i) {
        assert(data[i] == pattern_byte(PHASE_FIRST, i));
    }
    assert(data[sc.first_bytes] == pattern_byte(PHASE_POST, sc.first_bytes));
    assert(r.phases.size() >= sc.first_bytes);
    for (size_t i = 0; i < sc.first_bytes; ++i) {
        assert(r.phases[i] == PHASE_FIRST);
    }
    assert(r.misaligned.load() == 0U);
    rig_remove_capture(r);
}

/* header_fragmented_across_timeouts: the header comes in three parts, each gap longer than the receive timeout; it is
 * read whole and the first I/Q byte after it is the first in the capture. A connection that ends inside the header,
 * or a header without the magic, fails the open. */
int g_header_cancel = 0;

/* Once a connection is served, end it 100 ms later. */
DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
kill_when_served(void* arg) {
    (void)arg;
    (void)wait_until([] { return g_srv.connected.load() != 0; }, kWaitMs);
    dsd_sleep_ms(100U);
    g_srv.kill.store(1);
    DSD_THREAD_RETURN;
}

/* Once a connection is served, raise the exit flag 200 ms later. */
DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
exit_when_served(void* arg) {
    (void)arg;
    (void)wait_until([] { return g_srv.connected.load() != 0; }, kWaitMs);
    dsd_sleep_ms(200U);
    dsd_exitflag_store(1);
    DSD_THREAD_RETURN;
}

int
header_cancelled(void* ctx) {
    (void)ctx;
    return g_header_cancel;
}

void
test_header_fragmented_across_timeouts(void) {
    conn_script sc;
    sc.header_parts = {5U, 4U, 3U};
    sc.header_gap_ms = kRcvTimeoMs + 150U;
    sc.first_bytes = 64U;
    server_reset(sc);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 1, 1);
    rig_start(r);
    assert(wait_until([&] { return r.floats.load() >= 16384U; }, kWaitMs));
    rig_close(r);
    const std::vector<unsigned char> data = read_file(r.data_path);
    assert(data.size() >= 64U);
    for (size_t i = 0; i < 64U; ++i) {
        assert(data[i] == pattern_byte(PHASE_FIRST, i));
    }
    rig_remove_capture(r);

    /* Not an rtl_tcp server: no device. */
    conn_script bad;
    bad.magic_ok = 0;
    server_reset(bad);
    const auto ring_owner = std::make_unique<input_ring_state>();
    input_ring_state& ring = *ring_owner;
    assert(input_ring_init(&ring, 4096U) == 0);
    assert(rtl_device_create_tcp("127.0.0.1", g_srv.port, &ring, 0) == nullptr);
    /* The connection ends inside the header. */
    conn_script cut;
    cut.header_parts = {7U};
    cut.stream = 0;
    cut.read_commands = 0;
    server_reset(cut);
    dsd_thread_t killer{};
    start_thread(&killer, kill_when_served, nullptr);
    assert(rtl_device_create_tcp("127.0.0.1", g_srv.port, &ring, 0) == nullptr);
    dsd_thread_join(killer);
    input_ring_destroy(&ring);

    /* The parser on its own: the results it names. */
    conn_script silent;
    silent.send_header = 0;
    silent.stream = 0;
    server_reset(silent);
    const dsd_socket_t s = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    assert(dsd_socket_resolve("127.0.0.1", g_srv.port, &addr) == 0);
    assert(dsd_socket_connect(s, reinterpret_cast<const struct sockaddr*>(&addr), (int)sizeof addr) == 0);
    uint32_t tuner = 0U;
    uint32_t gains = 0U;
    assert(rtl_device_test_tcp_read_header((intptr_t)s, 300U, header_cancelled, nullptr, &tuner, &gains)
           == RTL_TEST_TCP_HEADER_TIMEOUT);
    g_header_cancel = 1;
    assert(rtl_device_test_tcp_read_header((intptr_t)s, 3000U, header_cancelled, nullptr, &tuner, &gains)
           == RTL_TEST_TCP_HEADER_CANCELLED);
    g_header_cancel = 0;
    dsd_socket_close(s);
}

/* ---- Open and stop ---- */

/* initial_open_succeeds_and_cancelled_initial_open_stops: the session's first open runs before any reader (run 0); it
 * succeeds against a server, and an exit request cancels it while it waits for a silent server's header. */
void
test_initial_open_succeeds_and_cancelled_initial_open_stops(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    assert(rtl_device_has_stream(r.dev) == 1);
    assert(rig_generation(r) == 1U);
    rig_close(r);

    conn_script silent;
    silent.send_header = 0;
    silent.stream = 0;
    server_reset(silent);
    const auto ring_owner = std::make_unique<input_ring_state>();
    input_ring_state& ring = *ring_owner;
    assert(input_ring_init(&ring, 4096U) == 0);
    dsd_thread_t quitter{};
    start_thread(&quitter, exit_when_served, nullptr);
    const uint64_t t0 = now_ms();
    assert(rtl_device_create_tcp("127.0.0.1", g_srv.port, &ring, 0) == nullptr);
    const uint64_t took = now_ms() - t0;
    dsd_thread_join(quitter);
    assert(took < 1500U);
    dsd_exitflag_store(0);
    input_ring_destroy(&ring);
}

/* A loopback port bound and not listening, kept open by the caller: a port the caller's case needs only as an address
   (the socket-failure case, whose connect never starts). */
dsd_socket_t
refusing_socket(int* out_port) {
    const dsd_socket_t s = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    assert(s != DSD_INVALID_SOCKET);
    struct sockaddr_in addr;
    assert(dsd_socket_resolve("127.0.0.1", 0, &addr) == 0);
    assert(dsd_socket_bind(s, reinterpret_cast<const struct sockaddr*>(&addr), (int)sizeof addr) == 0);
    struct sockaddr_in bound;
    socklen_t len = sizeof bound;
    assert(getsockname(s, reinterpret_cast<struct sockaddr*>(&bound), &len) == 0);
    *out_port = (int)ntohs(bound.sin_port);
    return s;
}

/* A loopback port nothing listens on: bound, then released, so a connect to it is refused on every platform (a port
   bound but not listening drops the connect on macOS, where it then times out). Another process can take the port in
   between, which only turns the refusal into a connect that succeeds: the caller retries then. */
int
released_port(void) {
    int port = 0;
    const dsd_socket_t s = refusing_socket(&port);
    dsd_socket_close(s);
    return port;
}

dsd_input_failure_record
latch(void) {
    dsd_input_failure_record record{};
    dsd_input_failure_get_record(&record);
    return record;
}

/* Raise the exit flag once a reconnected connection was released to the reader, before it takes an open failure
 * back (and before it acknowledges the release, which the controller waits for). */
std::atomic<int> g_released_exits{0};

void
exit_on_release(void* ctx) {
    (void)ctx;
    g_released_exits.fetch_add(1);
    dsd_exitflag_store(1);
}

/* open_failure_latch (issue #1027): a failed open reports its failure as an open's, which only a connection that
 * opened takes back: its header read and published (the session's first), or handed over and released to the reader
 * (a reconnect), never the TCP connect alone. A server that sends no header leaves an earlier failure as it was, a
 * cancelled open neither reports nor clears (a stop after the release included), and a failure that is not an open's
 * stays through a reconnect. */
void
test_open_failure_latch(void) {
    const auto ring_owner = std::make_unique<input_ring_state>();
    input_ring_state& ring = *ring_owner;
    assert(input_ring_init(&ring, 4096U) == 0);
    dsd_input_failure_clear();
    dsd_exitflag_store(0);

    /* Refused: an open failure, on a port nothing listens on (released_port()). One another process took in between
       opens instead, and the case runs again on a new port. */
    int was_refused = 0;
    for (int attempt = 0; attempt < 5 && !was_refused; ++attempt) {
        dsd_input_failure_clear();
        struct rtl_device* opened = rtl_device_create_tcp("127.0.0.1", released_port(), &ring, 0);
        was_refused = opened == nullptr;
        if (opened != nullptr) {
            rtl_device_destroy(opened);
        }
    }
    assert(was_refused);
    dsd_input_failure_record refused = latch();
    assert(refused.kind == DSD_INPUT_FAILURE_REFUSED && refused.open_failure == 1);

    /* Connected, but no rtl_tcp header: nothing opened, so the refusal stays, unwritten. */
    conn_script bad;
    bad.magic_ok = 0;
    server_reset(bad);
    assert(rtl_device_create_tcp("127.0.0.1", g_srv.port, &ring, 0) == nullptr);
    dsd_input_failure_record now = latch();
    assert(now.kind == DSD_INPUT_FAILURE_REFUSED && now.generation == refused.generation);

    /* Cancelled while it waits for the header: neither a report nor a clear. */
    conn_script silent;
    silent.send_header = 0;
    silent.stream = 0;
    server_reset(silent);
    dsd_thread_t quitter{};
    start_thread(&quitter, exit_when_served, nullptr);
    assert(rtl_device_create_tcp("127.0.0.1", g_srv.port, &ring, 0) == nullptr);
    dsd_thread_join(quitter);
    dsd_exitflag_store(0);
    now = latch();
    assert(now.kind == DSD_INPUT_FAILURE_REFUSED && now.generation == refused.generation);
    input_ring_destroy(&ring);

    /* An open that succeeds takes the refusal back. */
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    now = latch();
    assert(now.kind == DSD_INPUT_FAILURE_NONE && now.generation == refused.generation + 1U);
    rig_start(r);

    /* A reconnect released to the reader takes an open failure back. */
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_TIMEOUT, 110);
    const int released = r.released.load();
    lose_connection(r);
    assert(wait_until([&] { return r.released.load() > released && latch().kind == DSD_INPUT_FAILURE_NONE; }, kWaitMs));

    /* A failure that is not an open's stays through one. */
    dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -19);
    const dsd_input_failure_record held = latch();
    const int released_again = r.released.load();
    lose_connection(r);
    assert(wait_until([&] { return r.released.load() > released_again; }, kWaitMs));
    now = latch();
    assert(now.kind == DSD_INPUT_FAILURE_DEVICE && now.native_code == -19 && now.generation == held.generation);
    rtl_device_test_tcp_set_released_hook(exit_on_release, nullptr);

    /* A stop that lands after the release: the open failure reported before it stays, unwritten. */
    dsd_input_failure_clear();
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_TIMEOUT, 110);
    const dsd_input_failure_record before_release = latch();
    lose_connection(r);
    assert(wait_until([] { return g_released_exits.load() > 0; }, kWaitMs));
    rig_close(r);
    rtl_device_test_tcp_set_released_hook(nullptr, nullptr);
    now = latch();
    assert(now.kind == DSD_INPUT_FAILURE_TIMEOUT && now.native_code == 110 && now.open_failure == 1);
    assert(now.generation == before_release.generation);
    dsd_exitflag_store(0);
    dsd_input_failure_clear();
}

/* stop_before_successful_connect: the server is gone and the reader keeps reconnecting (refused, backing off longer
 * each time); a stop joins it within a slice or two, wherever it was. */
void
test_stop_before_successful_connect(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    g_srv.up.store(0);
    lose_connection(r);
    dsd_sleep_ms(2500U);
    const uint64_t t0 = now_ms();
    (void)rtl_device_stop_async(r.dev);
    assert(now_ms() - t0 < kPromptMs);
    rig_close(r);
    g_srv.up.store(1);
}

/* stop_during_silent_header: the reconnect reached a server that never sends its header; a stop joins promptly and
 * the connection is closed. */
void
test_stop_during_silent_header(void) {
    server_reset(default_script());
    conn_script silent;
    silent.send_header = 0;
    silent.stream = 0;
    silent.read_commands = 1;
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    server_queue(silent);
    lose_connection(r);
    assert(wait_until([] { return server_conn_count() >= 2U && g_srv.connected.load() != 0; }, kWaitMs));
    dsd_sleep_ms(300U);
    const uint64_t t0 = now_ms();
    (void)rtl_device_stop_async(r.dev);
    assert(now_ms() - t0 < kPromptMs);
    assert(wait_until([] { return server_conn_get(1).ended != 0; }, kWaitMs));
    rig_close(r);
}

/* ---- Settings across a reconnect (D6) ---- */

/* read_buffer_failure_fails_start (issue #1023): the reader's receive buffer is allocated by the start, so a start with
 * no memory for it fails there, reported once as the device's failed open, with no reader running and no exit flag
 * raised; a start that follows runs, takes that open failure back, and its reader reads. */
void
test_read_buffer_failure_fails_start(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    dsd_input_failure_clear();
    const unsigned int generation = dsd_input_failure_generation();
    rtl_device_test_tcp_refuse_read_buffer(1);
    const int started = rtl_device_start_async(r.dev, 16384U);
    rtl_device_test_tcp_refuse_read_buffer(0);
    assert(started < 0);
    assert(dsd_exitflag_load() == 0);
    dsd_input_failure_record failure{};
    dsd_input_failure_get_record(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_DEVICE && failure.native_code == -ENOMEM && failure.open_failure == 1);
    assert(dsd_input_failure_generation() == generation + 1U);
    assert(dsd_input_failure_receiver_ended() == 0);
    rig_start(r);
    /* The start that opens the reader takes the open failure back (input_failure.h). */
    dsd_input_failure_get_record(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_NONE && failure.open_failure == 0);
    assert(rtl_device_wait_started(r.dev) == 0);
    assert(wait_until([&] { return r.floats.load() > 0U; }, kWaitMs));
    rig_close(r);
    assert(dsd_exitflag_load() == 0);
    dsd_input_failure_get_record(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_NONE);
}

/* connected_silent_server_is_ready (issue #1023): a server that connected and sent its header but sends no samples is
 * a receiver that is set up: the start is ready at once, before any sample. */
void
test_connected_silent_server_is_ready(void) {
    conn_script silent;
    silent.stream = 0;
    server_reset(silent);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    dsd_input_failure_clear();
    rig_start(r);
    const uint64_t t0 = now_ms();
    assert(rtl_device_wait_started(r.dev) == 0);
    assert(now_ms() - t0 < kPromptMs);
    assert(r.floats.load() == 0U && input_ring_used(&r.ring) == 0U);
    assert(dsd_exitflag_load() == 0);
    rig_close(r);
}

/* The session's settings on the first connection. */
void
configure(rtl_device* dev) {
    assert(rtl_device_set_frequency(dev, 851012500U) == 0);
    assert(rtl_device_set_sample_rate(dev, 960000U) == 0);
    assert(rtl_device_set_ppm(dev, 0) == 0);
    assert(rtl_device_set_bias_tee(dev, 0) == 0);
    assert(rtl_device_set_gain(dev, kAutoGain) == 0);
}

/* setting_change_while_disconnected_fails: with no connection a setter fails as "not connected" and changes nothing;
 * the server reconnected to ends with the last effective setting, not the refused one. */
void
test_setting_change_while_disconnected_fails(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    rig_hold(r, 1);
    lose_connection(r);
    assert(rtl_device_has_stream(r.dev) == 0);
    assert(rtl_device_set_frequency(r.dev, 852000000U) == RTL_DEVICE_ENOTCONN);
    assert(rtl_device_set_sample_rate(r.dev, 1200000U) == RTL_DEVICE_ENOTCONN);
    assert(rtl_device_get_sample_rate(r.dev) == 960000);
    assert(rtl_device_set_gain(r.dev, 280) == RTL_DEVICE_ENOTCONN);
    assert(rtl_device_is_auto_gain(r.dev) == 1);
    assert(rtl_device_set_bias_tee(r.dev, 1) == RTL_DEVICE_ENOTCONN);
    rig_hold(r, 0);
    wait_generation(r, 2U);
    (void)wait_model(1, [](const server_model& m) {
        return m.freq == 851012500U && m.rate == 960000U && m.gain_manual == 0 && m.reg19 == 0x25 && m.bias == 0;
    });
    rig_close(r);
}

/* latest_effective_settings_replayed: every control that took is replayed as last taken, those turned back to the
 * fresh-server value included, onto a server restarted with other defaults; nothing replays twice. */
void
test_latest_effective_settings_replayed(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    assert(rtl_device_set_ppm(r.dev, 5) == 0);
    assert(rtl_device_set_bias_tee(r.dev, 1) == 0);
    assert(rtl_device_set_frequency(r.dev, 853000000U) == 0);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    /* Turned back to what a fresh server holds: still replayed, since this server holds something else. */
    assert(rtl_device_set_ppm(r.dev, 0) == 0);
    assert(rtl_device_set_bias_tee(r.dev, 0) == 0);
    assert(rtl_device_set_frequency(r.dev, 854000000U) == 0);
    assert(rtl_device_set_xtal_freq(r.dev, 28800300U, 0U) == 0);
    assert(rtl_device_set_xtal_freq(r.dev, 0U, 28800400U) == 0);
    uint32_t settings_generation = 0U;
    /* Nothing recorded is ever skipped on rtl_tcp (#782 gate r4 K2): the replay is the only writer here. */
    assert(rtl_device_capture_settings_generation(r.dev, &settings_generation) == 0);
    rig_start(r);
    lose_connection(r);
    wait_generation(r, 2U);
    (void)wait_model(1, [](const server_model& m) {
        return m.freq == 854000000U && m.rate == 960000U && m.ppm == 0 && m.bias == 0 && m.gain_manual == 1
               && m.gain == 280 && m.reg19 == 0x05;
    });
    assert(rtl_device_capture_settings_generation(r.dev, &settings_generation) == 0);
    assert(server_params(1, 0x01).size() == 1U);
    const std::vector<uint32_t> rtl_xtal{28800300U};
    const std::vector<uint32_t> tuner_xtal{28800400U};
    assert(server_params(1, 0x0B) == rtl_xtal);
    assert(server_params(1, 0x0C) == tuner_xtal);
    rig_close(r);
}

/* reconnect_looks_the_host_up_again (issue #743 B18): a host name is looked up through getaddrinfo(), for IPv4, at the
 * first connection and again at each reconnect attempt, on the reader's thread, and the attempt goes where the new
 * answer points (gethostbyname(), which this replaced, is not thread-safe). On Linux the record first moves to
 * 127.0.0.2, where nothing listens (the server binds 127.0.0.1 only): the reconnects fail there and never reach the old
 * address; once it moves back the next attempt recovers. Elsewhere 127.0.0.2 may not answer at once, so only the
 * repeated lookup is checked. */
void
test_reconnect_looks_the_host_up_again(void) {
    server_reset(default_script());
    dsd_fake_resolver_reset(0x7F000001U, 0x7F000001U);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0, DSD_FAKE_RESOLVER_HOST);
    configure(r.dev);
    const int at_open = dsd_fake_resolver_lookups();
    assert(at_open >= 1);
    rig_start(r);
#if defined(__linux__)
    assert(wait_until([] { return g_srv.connected.load() != 0; }, kWaitMs));
    dsd_fake_resolver_set_later(0x7F000002U);
    const size_t conns = server_conn_count();
    server_kill();
    assert(wait_until([&] { return dsd_fake_resolver_lookups() >= at_open + 2; }, kWaitMs));
    assert(rig_generation(r) == 0U);
    assert(server_conn_count() == conns);
    dsd_fake_resolver_set_later(0x7F000001U);
    wait_generation(r, 2U);
    assert(server_conn_count() == conns + 1U);
#else
    lose_connection(r);
    wait_generation(r, 2U);
    assert(dsd_fake_resolver_lookups() > at_open);
#endif
    assert(dsd_fake_resolver_non_ipv4_lookups() == 0);
    rig_close(r);
}

/* hops_write_every_setting (#782 gate r4 K2): rtl_tcp has no acknowledgement from the hardware, so the stream cannot
 * know a write took (a server that refuses a gain still has it recorded as sent). Its writes are never skipped: behind
 * any tuner the header names, every same-rate hop sends the rate right after its frequency, and every repeated gain
 * request is sent again, as before D3. Each hop still restarts the throughput watchdog's grace, and so does each hop
 * after a reconnect. */
void
test_hops_write_every_setting(void) {
    /* R820T, E4000, FC0012, FC0013, R828D (whose local USB writes are skipped), FC2580 and a tuner this build does not
     * know. */
    for (uint32_t tuner : {5U, 1U, 2U, 3U, 6U, 4U, 0U}) {
        conn_script sc = default_script();
        sc.tuner_type = tuner;
        server_reset(sc);
        const auto r_owner = std::make_unique<dev_rig>();
        dev_rig& r = *r_owner;
        rig_open(r, 0, 0);
        uint32_t generation = 0U;
        assert(rtl_device_capture_settings_generation(r.dev, &generation) == 0);
        assert(rtl_device_capture_retune_resets(r.dev) == 0U);
        dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
        assert(opts != nullptr);
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtltcp:127.0.0.1:%d", g_srv.port);
        /* The start's programming before the reader runs, as a stream's open does. */
        rtl_stream_test_capture_result out{};
        assert(rtl_stream_test_capture_session_begin(r.dev, opts, 851012500U, &out) == 0);
        assert(out.rc == 0);
        rig_start(r);
        assert(rtl_stream_test_capture_session_step(RTL_STREAM_TEST_CAPTURE_GAIN_MANUAL, 0U, 300, &out) == 0);
        assert(out.rc == 0);
        (void)sync_server(r.dev, 0);
        const size_t rates = server_params(0, 0x02).size();
        const size_t freqs = server_params(0, 0x01).size();
        const size_t gains = server_params(0, 0x04).size();
        assert(rates == 1U && gains >= 1U);
        const uint32_t hops[] = {851262500U, 852037500U, 853087500U};
        for (uint32_t center : hops) {
            rtl_device_test_tcp_state before{};
            rtl_device_test_tcp_state_get(r.dev, &before);
            dsd_sleep_ms(2U);
            assert(rtl_stream_test_capture_session_step(RTL_STREAM_TEST_CAPTURE_HOP, center, 0, &out) == 0);
            assert(out.rc == 0);
            rtl_device_test_tcp_state after{};
            rtl_device_test_tcp_state_get(r.dev, &after);
            assert(after.watchdog_grace_from_ns > before.watchdog_grace_from_ns);
            /* The same gain again, as a scan target's profile asks on each hop. */
            assert(rtl_stream_test_capture_session_step(RTL_STREAM_TEST_CAPTURE_GAIN_MANUAL, 0U, 300, &out) == 0);
            assert(out.rc == 0);
        }
        (void)sync_server(r.dev, 0);
        assert(server_params(0, 0x01).size() == freqs + 3U);
        assert(server_params(0, 0x02).size() == rates + 3U);
        assert(server_params(0, 0x04).size() == gains + 3U);
        /* Each rate went out right after its hop's frequency. */
        const server_conn c = server_conn_get(0);
        size_t hop_freqs = 0U;
        for (size_t i = 0; i < c.cmds.size(); ++i) {
            if (c.cmds[i].id == 0x01 && i > 0U && c.cmds[i - 1U].id != 0x01) {
                assert(i + 1U < c.cmds.size() && c.cmds[i + 1U].id == 0x02);
                ++hop_freqs;
            }
        }
        assert(hop_freqs >= 3U);

        if (tuner == 5U) {
            /* A reconnect's replay changes nothing: each hop after it sends the rate again too. */
            lose_connection(r);
            wait_generation(r, 2U);
            (void)sync_server(r.dev, 1);
            const size_t replayed_rates = server_params(1, 0x02).size();
            assert(rtl_stream_test_capture_session_step(RTL_STREAM_TEST_CAPTURE_HOP, hops[0], 0, &out) == 0);
            assert(out.rc == 0);
            assert(rtl_stream_test_capture_session_step(RTL_STREAM_TEST_CAPTURE_HOP, hops[1], 0, &out) == 0);
            assert(out.rc == 0);
            (void)sync_server(r.dev, 1);
            assert(server_params(1, 0x02).size() == replayed_rates + 2U);
        }
        /* The reader stops before the session puts the stream's state back. */
        (void)rtl_device_stop_async(r.dev);
        rtl_stream_test_capture_session_end();
        free(opts);
        rig_close(r);
    }
}

/* capture_records_automatic_gain (B8): over rtl_tcp the gain getter answers 0 under automatic gain, which a capture used
 * to record as a known manual 0 dB. Now the sidecar says automatic and records no gain; a manual capture records the
 * gain the device reports, as before. */
void
test_capture_records_automatic_gain(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    assert(opts != nullptr);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtltcp:127.0.0.1:%d", g_srv.port);
    opts->rtlsdr_center_freq = 851012500U;
    opts->iq_capture_requested = 1;
    opts->iq_capture_format = DSD_IQ_FORMAT_CU8;
    rtl_stream_test_capture_result out{};
    assert(rtl_stream_test_capture_session_begin(r.dev, opts, 851012500U, &out) == 0);
    assert(out.rc == 0);
    /* No reader: a capture writer is installed before the device streams, as a stream open does, and the gain
     * commands below go out on the connection the device published when it was created. */

    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_tcp_capture_gain") != nullptr);
    static const char* const kGainFiles[] = {"gain.iq", "gain.iq.json", nullptr};
    char data_path[DSD_TEST_PATH_MAX];
    char meta_path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(data_path, sizeof data_path, dir, "gain.iq") == 0);
    assert(dsd_test_path_join(meta_path, sizeof meta_path, dir, "gain.iq.json") == 0);
    DSD_SNPRINTF(opts->iq_capture_path, sizeof opts->iq_capture_path, "%s", data_path);
    for (int automatic = 0; automatic <= 1; automatic++) {
        const int kind = automatic ? RTL_STREAM_TEST_CAPTURE_GAIN_AUTO : RTL_STREAM_TEST_CAPTURE_GAIN_MANUAL;
        assert(rtl_stream_test_capture_session_step(kind, 0U, 300, &out) == 0);
        assert(out.rc == 0);
        assert(rtl_device_is_auto_gain(r.dev) == automatic);
        int reported = 12345;
        assert(rtl_device_get_tuner_gain(r.dev, &reported) == 0);
        dsd_iq_capture_writer* writer = rtl_stream_test_capture_session_open_capture(opts);
        assert(writer != nullptr);
        rtl_stream_test_capture_session_close_capture(0U);
        dsd_iq_replay_config meta{};
        char err[256] = {0};
        assert(dsd_iq_replay_read_metadata(meta_path, &meta, err, sizeof err) == DSD_IQ_OK);
        if (automatic) {
            assert(reported == 0);
            assert(meta.tuner_gain_auto == 1 && meta.tuner_gain_unknown == 1 && meta.tuner_gain_tenth_db == 0);
        } else {
            assert(meta.tuner_gain_auto == 0 && meta.tuner_gain_unknown == 0 && meta.tuner_gain_tenth_db == reported);
        }
        dsd_iq_replay_config_clear(&meta);
    }
    assert(dsd_test_remove_temp_dir(dir, kGainFiles) == 0);
    rtl_stream_test_capture_session_end();
    free(opts);
    rig_close(r);
}

/* replay_failure_not_published: a replay that fails part way publishes nothing (no stream, setters still refused),
 * and the reader reconnects again, whose replay is published. */
void
test_replay_failure_not_published(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    rtl_device_test_tcp_fail_command(0x02);
    lose_connection(r);
    assert(wait_until([&] { return r.failed.load() >= 1; }, kWaitMs));
    assert(r.published.load() == 0);
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    assert(st.generation != 2U);
    wait_generation(r, 3U);
    assert(r.published.load() == 1);
    assert(rtl_device_has_stream(r.dev) == 1);
    assert(server_conn_get(1).ended != 0);
    (void)wait_model(2, [](const server_model& m) { return m.rate == 960000U; });
    rig_close(r);
}

/* ---- Sends ---- */

struct sender_ctx {
    rtl_device* dev = nullptr;
    int which = 0;
    std::atomic<int> failures{0};
};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
sender_main(void* arg) {
    auto* c = static_cast<sender_ctx*>(arg);
    for (int i = 1; i <= 150; ++i) {
        const int rc = c->which == 0 ? rtl_device_set_ppm(c->dev, i) : rtl_device_set_frequency(c->dev, 851000000U + i);
        if (rc != 0) {
            c->failures.fetch_add(1);
        }
    }
    DSD_THREAD_RETURN;
}

/* concurrent_partial_writes_never_interleave: two threads send commands at once, each send call writing one byte at a
 * time; the server reads only whole commands, each as sent. */
void
test_concurrent_partial_writes_never_interleave(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    const size_t before = server_conn_get(0).cmds.size();
    rtl_device_test_tcp_set_send_chunk(1U);
    sender_ctx a{r.dev, 0};
    sender_ctx b{r.dev, 1};
    dsd_thread_t ta{};
    dsd_thread_t tb{};
    start_thread(&ta, sender_main, &a);
    start_thread(&tb, sender_main, &b);
    dsd_thread_join(ta);
    dsd_thread_join(tb);
    rtl_device_test_tcp_set_send_chunk(0U);
    assert(a.failures.load() == 0 && b.failures.load() == 0);
    wait_commands(0, before + 300U);
    const server_conn c = server_conn_get(0);
    assert(c.cmds.size() == before + 300U);
    int ppm_next = 1;
    uint32_t freq_next = 851000001U;
    for (size_t i = before; i < c.cmds.size(); ++i) {
        if (c.cmds[i].id == 0x05) {
            assert(c.cmds[i].param == (uint32_t)ppm_next);
            ppm_next++;
        } else {
            assert(c.cmds[i].id == 0x01 && c.cmds[i].param == freq_next);
            freq_next++;
        }
    }
    rig_close(r);
}

/* old_sender_does_not_touch_replacement: a setter holding the first connection when it is lost and replaced fails on
 * it; it neither takes the replacement down nor records anything, and the replacement never gets its command. */
struct old_sender {
    dev_rig* rig = nullptr;
    std::atomic<int> armed{0};
    std::atomic<int> held{0};
    std::atomic<int> rc{1};
};

old_sender g_old;

void
hold_first_generation(uint64_t generation, void* ctx) {
    (void)ctx;
    if (generation != 1U || g_old.armed.exchange(0) == 0) {
        return;
    }
    g_old.held.store(1);
    lose_connection(*g_old.rig);
    wait_generation(*g_old.rig, 2U);
}

void
test_old_sender_does_not_touch_replacement(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    /* Every command read first, so the server closes cleanly and the held send meets a socket shut down here (EPIPE,
     * which commands_raise_no_sigpipe needs), not the server's reset. */
    (void)sync_server(r.dev, 0);
    g_old.rig = &r;
    g_old.armed.store(1);
    rtl_device_test_tcp_set_send_hook(hold_first_generation, nullptr);
    const int rc = rtl_device_set_frequency(r.dev, 860000000U);
    rtl_device_test_tcp_set_send_hook(nullptr, nullptr);
    assert(g_old.held.load() == 1);
    assert(rc == RTL_DEVICE_ENOTCONN);
    assert(rtl_device_has_stream(r.dev) == 1);
    assert(rig_generation(r) == 2U);
    (void)wait_model(1, [](const server_model& m) { return m.freq == 851012500U; });
    /* Nothing was recorded: a later reconnect replays the frequency that took. */
    lose_connection(r);
    wait_generation(r, 3U);
    (void)wait_model(2, [](const server_model& m) { return m.freq == 851012500U; });
    for (size_t i = 0; i < 3U; ++i) {
        for (const uint32_t f : server_params(i, 0x01)) {
            assert(f != 860000000U);
        }
    }
    rig_close(r);
}

/* A complete unit may reach the old server just before its connection is replaced. It is still an uncommitted
   gain change, so the next replay must reassert the last effective policy even if no gain previously took. */
void
test_gain_send_replaced_before_commit(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    g_old.rig = &r;
    g_old.held.store(0);
    g_old.armed.store(1);
    rtl_device_test_tcp_set_commit_hook(hold_first_generation, nullptr);
    const int rc = rtl_device_set_gain(r.dev, 280);
    rtl_device_test_tcp_set_commit_hook(nullptr, nullptr);
    assert(rc == RTL_DEVICE_ENOTCONN && g_old.held.load() == 1);
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    assert(st.gain_unknown == 1 && st.gain_took == 0);
    lose_connection(r);
    wait_generation(r, 3U);
    const server_model model = sync_server(r.dev, 2U);
    assert(model.gain_manual == 0 && model.reg19 == (st.digital_agc ? 0x25 : 0x05));
    rig_close(r);
}

struct hook_context {
    int id = 0;
    std::atomic<int> calls{0};
};

void
read_hook_one(void* ctx) {
    auto* context = static_cast<hook_context*>(ctx);
    assert(context && context->id == 1);
    context->calls.fetch_add(1);
}

void
read_hook_two(void* ctx) {
    auto* context = static_cast<hook_context*>(ctx);
    assert(context && context->id == 2);
    context->calls.fetch_add(1);
}

void
test_concurrent_hook_replacement(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    /* Heap-held: the hook keeps its context in a global while it is set. */
    const auto one_owner = std::make_unique<hook_context>();
    const auto two_owner = std::make_unique<hook_context>();
    hook_context& one = *one_owner;
    hook_context& two = *two_owner;
    one.id = 1;
    two.id = 2;
    rtl_device_test_tcp_set_read_hook(read_hook_one, &one);
    rig_start(r);
    assert(wait_until([&] { return one.calls.load() > 0; }, kWaitMs));
    const uint64_t end = now_ms() + 200U;
    while (now_ms() < end) {
        rtl_device_test_tcp_set_read_hook(read_hook_two, &two);
        rtl_device_test_tcp_set_read_hook(read_hook_one, &one);
    }
    rtl_device_test_tcp_set_read_hook(read_hook_two, &two);
    assert(wait_until([&] { return two.calls.load() > 0; }, kWaitMs));
    rig_close(r);
    rtl_device_test_tcp_set_read_hook(nullptr, nullptr);
}

/* stop_during_replay: a stop that comes while the replay runs ends it: nothing is published, the connection is closed,
 * and the reader joins. */
std::atomic<int> g_replay_stop_armed{0};
dev_rig* g_replay_rig = nullptr;

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
stopper_main(void* arg) {
    const auto* r = static_cast<dev_rig*>(arg);
    (void)rtl_device_stop_async(r->dev);
    DSD_THREAD_RETURN;
}

dsd_thread_t g_stopper{};
std::atomic<int> g_stopper_started{0};

void
stop_at_replay(uint64_t generation, void* ctx) {
    (void)ctx;
    if (generation != 2U || g_replay_stop_armed.exchange(0) == 0) {
        return;
    }
    start_thread(&g_stopper, stopper_main, g_replay_rig);
    g_stopper_started.store(1);
    assert(wait_until(
        [] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(g_replay_rig->dev, &st);
            return st.stop_requested != 0;
        },
        kWaitMs));
}

void
test_stop_during_replay(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    g_replay_rig = &r;
    g_stopper_started.store(0);
    g_replay_stop_armed.store(1);
    rtl_device_test_tcp_set_send_hook(stop_at_replay, nullptr);
    lose_connection(r);
    assert(wait_until([] { return g_stopper_started.load() != 0; }, kWaitMs));
    const uint64_t t0 = now_ms();
    dsd_thread_join(g_stopper);
    assert(now_ms() - t0 < 1000U);
    rtl_device_test_tcp_set_send_hook(nullptr, nullptr);
    assert(r.published.load() == 0);
    assert(rtl_device_has_stream(r.dev) == 0);
    assert(wait_until([] { return server_conn_count() >= 2U && server_conn_get(1).ended != 0; }, kWaitMs));
    rig_close(r);
    g_replay_rig = nullptr;
}

/* stop_during_backpressured_send: the server stops reading commands until a setter blocks in its send; a stop wakes
 * it (it fails) and joins the reader promptly. */
std::atomic<uint64_t> g_send_calls{0U};

void
count_sends(uint64_t generation, void* ctx) {
    (void)generation;
    (void)ctx;
    g_send_calls.fetch_add(1U);
}

struct flood_ctx {
    rtl_device* dev = nullptr;
    std::atomic<int> last_rc{0};
    std::atomic<int> done{0};
};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
flood_main(void* arg) {
    auto* c = static_cast<flood_ctx*>(arg);
    for (int i = 1; i < 10000000; ++i) {
        const int rc = rtl_device_set_ppm(c->dev, (i & 1) != 0 ? 3 : 4);
        if (rc != 0) {
            c->last_rc.store(rc);
            break;
        }
    }
    c->done.store(1);
    DSD_THREAD_RETURN;
}

void
test_stop_during_backpressured_send(void) {
    conn_script sc;
    sc.read_commands = 0;
    sc.rcvbuf = 4096;
    server_reset(sc);
    rtl_device_test_tcp_set_sndbuf(4096);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    rtl_device_test_tcp_set_send_hook(count_sends, nullptr);
    flood_ctx fc{r.dev};
    dsd_thread_t flood{};
    start_thread(&flood, flood_main, &fc);
    /* Blocked: no new send for 300 ms, and no failure yet. The budget is long because a stack that sizes its buffers
     * past the asked 4 KiB (macOS) takes the 5-byte commands seconds to fill; on Linux this blocks within milliseconds. */
    uint64_t seen = 0U;
    uint64_t since = now_ms();
    const bool blocked = wait_until(
        [&] {
            const uint64_t n = g_send_calls.load();
            if (n == 0U || n != seen) {
                seen = n;
                since = now_ms();
                return false;
            }
            return now_ms() - since >= 300U;
        },
        kFillWaitMs);
    if (!blocked) {
        DSD_FPRINTF(stderr, "stop_during_backpressured_send: %llu sends in %llu ms and still not blocked\n",
                    (unsigned long long)g_send_calls.load(), (unsigned long long)kFillWaitMs);
    }
    assert(blocked);
    assert(fc.done.load() == 0);
    const uint64_t t0 = now_ms();
    (void)rtl_device_stop_async(r.dev);
    assert(now_ms() - t0 < kPromptMs);
    assert(wait_until([&] { return fc.done.load() != 0; }, kPromptMs));
    assert(fc.last_rc.load() != 0);
    dsd_thread_join(flood);
    rtl_device_test_tcp_set_send_hook(nullptr, nullptr);
    rtl_device_test_tcp_set_sndbuf(0);
    rig_close(r);
}

/* stop_cancels_queued_handoff: a stop cancels a hand-off the controller has not taken, so its reader stops at once
 * even when it cannot see the stop itself (here held in its discard path until the hand-off leaves QUEUED, which only
 * the stop's cancel does in time); the connection is closed and the controller can no longer take it. */
dev_rig* g_queued_rig = nullptr;
std::atomic<int> g_discard_entered{0};

void
hold_while_queued(void* ctx) {
    (void)ctx;
    g_discard_entered.store(1);
    (void)wait_until(
        [] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(g_queued_rig->dev, &st);
            return st.handoff != RTL_TEST_TCP_HANDOFF_QUEUED;
        },
        3000U);
}

void
test_stop_cancels_queued_handoff(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    g_queued_rig = &r;
    g_discard_entered.store(0);
    rig_open(r, 0, 0);
    rig_hold(r, 1);
    rtl_device_test_tcp_set_discard_hook(hold_while_queued, nullptr);
    rig_start(r);
    lose_connection(r);
    assert(wait_until([] { return g_discard_entered.load() != 0; }, kWaitMs));
    const uint64_t t0 = now_ms();
    (void)rtl_device_stop_async(r.dev);
    assert(now_ms() - t0 < 1000U);
    assert(rtl_device_tcp_handoff_take(r.dev) == 0);
    assert(wait_until([] { return server_conn_count() >= 2U && server_conn_get(1).ended != 0; }, 1000U));
    rig_close(r);
    g_queued_rig = nullptr;
    rtl_device_test_tcp_set_discard_hook(nullptr, nullptr);
}

/* lost_connection_bytes_never_reach_ring: the server's I/Q piles up in the socket while the reader is held; a command
 * then fails, which takes that connection down; once the reader goes on (until it reconnects), none of what the lost
 * connection still held reaches the ring. */
std::atomic<int> g_read_hold{0};
std::atomic<int> g_read_held{0};

void
hold_reader(void* ctx) {
    (void)ctx;
    while (g_read_hold.load() != 0) {
        g_read_held.store(1);
        dsd_sleep_ms(1U);
    }
}

void
test_lost_connection_bytes_never_reach_ring(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 1);
    rtl_device_test_tcp_set_read_hook(hold_reader, nullptr);
    rig_start(r);
    assert(wait_until([&] { return r.floats.load() >= 16384U; }, kWaitMs));
    g_read_held.store(0);
    g_read_hold.store(1);
    assert(wait_until([] { return g_read_held.load() != 0; }, kWaitMs));
    /* The server streams on into the socket. */
    const uint64_t sent_at_hold = server_conn_get(0).sent;
    assert(wait_until([&] { return server_conn_get(0).sent >= sent_at_hold + 65536U; }, kWaitMs));
    g_srv.paused.store(1);
    rig_hold(r, 1);
    wait_drained(r);
    const uint64_t floats_at_loss = r.floats.load();
    rtl_device_test_tcp_fail_command(0x05);
    assert(rtl_device_set_ppm(r.dev, 7) == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_fail_command(-1);
    g_read_hold.store(0);
    /* The reader is done with the lost connection once its reconnect reaches the server. */
    assert(wait_until([] { return server_conn_count() >= 2U; }, kWaitMs));
    wait_drained(r);
    assert(r.floats.load() == floats_at_loss);
    g_srv.paused.store(0);
    rig_close(r);
    rtl_device_test_tcp_set_read_hook(nullptr, nullptr);
}

/* ---- Discard path ---- */

/* discard_release_keeps_pair_alignment: while the hand-off waits, the reconnected server sends odd-sized fragments
 * (4107 bytes in all) of I/Q from before its configuration, and the release lands while the reader is inside the
 * receive of the last one (one byte); the reader drops the odd byte that leaves (a Q byte), so the ring and the capture
 * hold whole pairs again, starting on an I byte, and none of the discarded I/Q. The server holds that last byte until
 * the reader took the rest, and its configured I/Q until that receive is done, so the receive takes exactly the one
 * byte whatever the timing or the segmentation of the stream. */
std::atomic<int> g_release_in_receive{0};
dev_rig* g_discard_rig = nullptr;
constexpr uint64_t kDiscardBytes = 4095U + 3U + 1U + 7U + 1U;

bool
handoff_released(const dev_rig& r) {
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    return st.handoff == RTL_TEST_TCP_HANDOFF_RELEASED;
}

void
release_during_receive(void* ctx) {
    (void)ctx;
    if (g_release_in_receive.load() != 1 || g_srv.pre_go.load() == 0) {
        return;
    }
    g_release_in_receive.store(2);
    /* The controller (the rig's thread) takes, publishes and releases while this receive is on its way. */
    rig_hold(*g_discard_rig, 0);
    assert(wait_until([] { return handoff_released(*g_discard_rig); }, kWaitMs));
}

void
test_discard_release_keeps_pair_alignment(void) {
    server_reset(default_script());
    conn_script odd;
    odd.pre_chunks = {4095U, 3U, 1U, 7U, 1U};
    odd.hold_last_pre = 1;
    odd.chunk_gap_ms = 20U;
    server_queue(conn_script{});
    server_queue(odd);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    g_discard_rig = &r;
    rig_open(r, 1, 1);
    configure(r.dev);
    rig_start(r);
    assert(wait_until([&] { return r.floats.load() >= 32768U; }, kWaitMs));
    const uint64_t drops_before = rtl_device_test_tcp_odd_drops();
    const uint64_t discarded_before = rtl_device_test_tcp_discard_bytes();
    rig_hold(r, 1);
    g_release_in_receive.store(1);
    rtl_device_test_tcp_set_discard_hook(release_during_receive, nullptr);
    lose_connection(r);
    const auto discarded = [&] { return rtl_device_test_tcp_discard_bytes() - discarded_before; };
    assert(wait_until([&] { return discarded() == kDiscardBytes - 1U; }, kWaitMs));
    /* No configured I/Q until the last byte was received: the replay's commands would start it. */
    g_srv.paused.store(1);
    g_srv.pre_go.store(1);
    assert(wait_until([&] { return discarded() == kDiscardBytes; }, kWaitMs));
    g_srv.paused.store(0);
    wait_generation(r, 2U);
    assert(g_release_in_receive.load() == 2);
    assert(discarded() == kDiscardBytes);
    assert(rtl_device_test_tcp_odd_drops() == drops_before + 1U);
    const uint64_t floats_at_release = r.floats.load();
    assert(wait_until([&] { return r.floats.load() >= floats_at_release + 65536U; }, kWaitMs));
    rig_close(r);
    g_discard_rig = nullptr;
    rtl_device_test_tcp_set_discard_hook(nullptr, nullptr);
    g_release_in_receive.store(0);
    assert(server_conn_get(1).pre_sent == kDiscardBytes);
    assert(r.misaligned.load() == 0U);
    for (const int phase : r.phases) {
        assert(phase != PHASE_PRE);
    }
    const std::vector<unsigned char> data = read_file(r.data_path);
    assert(data.size() > 65536U);
    for (size_t i = 0; i < data.size(); ++i) {
        assert(((i & 1U) == 0U) == (data[i] >= 0x80U));
        assert(byte_phase(data[i]) != PHASE_PRE);
    }
    rig_remove_capture(r);
}

/* retune_keeps_pair_alignment: frequency commands while odd-sized chunks flow on one connection. Each makes the reader
 * drop the bytes it buffered for the old frequency, which never leaves half a pair, so the ring and the capture keep
 * their I/Q pairing. */
void
test_retune_keeps_pair_alignment(void) {
    conn_script odd;
    odd.chunks = {4095U, 3U, 1001U, 7U, 2049U};
    odd.chunk_gap_ms = 1U;
    server_reset(odd);
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 1, 1);
    rig_start(r);
    assert(wait_until([&] { return r.floats.load() >= 16384U; }, kWaitMs));
    for (int i = 0; i < 60; ++i) {
        assert(rtl_device_set_frequency(r.dev, 851000000U + (uint32_t)i * 12500U) == 0);
        const uint64_t before = r.floats.load();
        assert(wait_until([&] { return r.floats.load() > before + 1000U; }, kWaitMs));
    }
    rig_close(r);
    assert(r.misaligned.load() == 0U);
    const std::vector<unsigned char> data = read_file(r.data_path);
    for (size_t i = 0; i < data.size(); ++i) {
        assert(((i & 1U) == 0U) == (data[i] >= 0x80U));
    }
    rig_remove_capture(r);
}

/* ---- Gain over rtl_tcp (B9, B16) ---- */

/* nearest_manual_gain_sends_agc_off_and_survives_reconnect: from automatic gain with the digital AGC on, the autogain
 * supervisor's nearest manual gain turns the digital AGC off with manual mode and the gain, the R820T's step nearest
 * the 20 dB asked (19.7 dB); the device and the published telemetry say manual at that step, and a reconnect restores
 * it with the digital AGC off. */
void
test_nearest_manual_gain_sends_agc_off_and_survives_reconnect(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    (void)wait_model(0, [](const server_model& m) { return m.gain_manual == 0 && m.reg19 == 0x25; });
    int published_rc = -1;
    int published_gain = 0;
    int published_auto = -1;
    assert(rtl_stream_test_apply_gain(r.dev, RTL_STREAM_TEST_GAIN_AUTOGAIN, 200, &published_rc, &published_gain,
                                      &published_auto)
           == 0);
    assert(published_rc == 0 && published_gain == 197 && published_auto == 0);
    assert(rtl_device_is_auto_gain(r.dev) == 0);
    int gain = 0;
    assert(rtl_device_get_tuner_gain(r.dev, &gain) == 0 && gain == 197);
    server_model m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 197 && m.reg19 == 0x05);
    lose_connection(r);
    wait_generation(r, 2U);
    m = sync_server(r.dev, 1);
    assert(m.gain_manual == 1 && m.gain == 197 && m.reg19 == 0x05);
    rig_close(r);
}

/* testmode_wins_over_gain_over_tcp: with test mode on, automatic and manual gain changes keep register 0x19 in test
 * mode, and a reconnect restores it; turned off, the digital AGC is back as the gain state wants it. */
void
test_testmode_wins_over_gain_over_tcp(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    assert(rtl_device_set_testmode(r.dev, 1) == 0);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    server_model m = sync_server(r.dev, 0);
    assert(m.gain_manual == 0 && m.reg19 == 0x03);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 280 && m.reg19 == 0x03);
    int selected = 0;
    assert(rtl_device_set_gain_nearest(r.dev, 197, &selected) == 0 && selected == 197);
    m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 197 && m.reg19 == 0x03);
    lose_connection(r);
    wait_generation(r, 2U);
    m = sync_server(r.dev, 1);
    assert(m.gain_manual == 1 && m.gain == 197 && m.reg19 == 0x03);
    assert(rtl_device_set_testmode(r.dev, 0) == 0);
    m = sync_server(r.dev, 1);
    assert(m.reg19 == 0x05);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    m = sync_server(r.dev, 1);
    assert(m.gain_manual == 0 && m.reg19 == 0x25);
    rig_close(r);
}

/* each_gain_command_failure_propagates: each command of a gain change failing (the connection breaking there) fails
 * the change for its caller (the autogain supervisor, a retune's automatic gain), records nothing (the device and the
 * published telemetry keep the gain state from before), and the reconnect restores that state on the server. */
void
gain_failure_case(const dev_rig& r, int from_auto, int fail_cmd, uint64_t* gen) {
    assert(rtl_device_set_gain(r.dev, from_auto ? kAutoGain : 197) == 0);
    rtl_device_test_tcp_fail_command(fail_cmd);
    int published_rc = -1;
    int published_gain = -1;
    int published_auto = -1;
    const int rc = from_auto != 0 ? rtl_stream_test_apply_gain(r.dev, RTL_STREAM_TEST_GAIN_AUTOGAIN, 280, &published_rc,
                                                               &published_gain, &published_auto)
                                  : rtl_stream_test_apply_gain(r.dev, RTL_STREAM_TEST_GAIN_RETUNE_AUTO, 0,
                                                               &published_rc, &published_gain, &published_auto);
    rtl_device_test_tcp_fail_command(-1);
    assert(rc != 0);
    assert(rtl_device_is_auto_gain(r.dev) == (from_auto ? 1 : 0));
    assert(published_rc == 0 && published_auto == (from_auto ? 1 : 0));
    if (from_auto == 0) {
        assert(published_gain == 197);
    }
    *gen += 1U;
    wait_generation(r, *gen);
    (void)wait_model((size_t)(*gen - 1U), [&](const server_model& m) {
        return from_auto ? (m.gain_manual == 0 && m.reg19 == 0x25)
                         : (m.gain_manual == 1 && m.gain == 197 && m.reg19 == 0x05);
    });
}

/* partial_gain_unit_reasserted_on_reconnect: no gain ever took, and a manual gain change breaks after the digital AGC
 * and manual mode went out; the record still holds the session's default (automatic, digital AGC as configured), and
 * the reconnect asserts it, so the server ends in automatic gain rather than where the broken change left it. */
void
test_partial_gain_unit_reasserted_on_reconnect(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    rtl_device_test_tcp_fail_command(0x04);
    assert(rtl_device_set_gain(r.dev, 280) == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_fail_command(-1);
    /* The server took the part before the break: digital AGC off, manual mode. */
    (void)wait_model(0, [](const server_model& m) { return m.gain_manual == 1 && m.reg19 == 0x05; });
    assert(server_params(0, 0x04).empty());
    assert(rtl_device_is_auto_gain(r.dev) == 1);
    wait_generation(r, 2U);
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    assert(st.gain_took == 0);
    const int reg19 = st.digital_agc != 0 ? 0x25 : 0x05;
    const server_model m = sync_server(r.dev, 1);
    assert(m.gain_manual == 0 && m.reg19 == reg19);
    rig_close(r);
}

void
test_each_gain_command_failure_propagates(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    uint64_t gen = 1U;
    gain_failure_case(r, 1, 0x08, &gen);
    gain_failure_case(r, 1, 0x03, &gen);
    gain_failure_case(r, 1, 0x04, &gen);
    gain_failure_case(r, 0, 0x03, &gen);
    gain_failure_case(r, 0, 0x08, &gen);

    /* A server that never reads its commands and goes on streaming: once a command failed there, the reader lets that
     * connection go too and reconnects. */
    conn_script deaf;
    deaf.read_commands = 0;
    server_queue(deaf);
    lose_connection(r);
    gen += 1U;
    wait_generation(r, gen);
    rtl_device_test_tcp_fail_command(0x03);
    assert(rtl_device_set_gain(r.dev, 280) == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_fail_command(-1);
    gen += 1U;
    wait_generation(r, gen);
    assert(rtl_device_is_auto_gain(r.dev) == 0);
    rig_close(r);
}

/* ---- The digital AGC flag a measured level carries (issue #963) ---- */

/* The runtime config's RTL digital AGC under automatic gain (main() sets 1 for the whole binary). */
void
set_digital_agc(int on) {
    assert(dsd_test_setenv("DSD_NEO_RTL_AGC", on ? "1" : "0", 1) == 0);
    dsd_neo_config_init();
}

/* The device publishes @p want once the server parsed every command sent so far on connection @p idx, and the next
 * block the reader measures carries it: one measured after the change's commit, by its measurement time (the real-time
 * clock the producer stamps with), never one from before. The server agrees: it received a register-0x19 command
 * (0x07 or 0x08) on that connection and holds @p reg19 (0x25 digital AGC, 0x03 test mode, 0x05 neither), or, with
 * @p reg19 -1, received none there. */
void
expect_level_digital_agc(rtl_device* dev, size_t idx, int want, int reg19) {
    const server_model model = sync_server(dev, idx);
    const size_t register_cmds = server_params(idx, 0x07).size() + server_params(idx, 0x08).size();
    if (reg19 < 0) {
        assert(register_cmds == 0U);
    } else {
        assert(register_cmds > 0U && model.reg19 == reg19);
    }
    assert(want == 0 || reg19 == 0x25);
    assert(rtl_device_test_level_digital_agc(dev) == want);
    const uint64_t committed_ms = dsd_realtime_mono_ms();
    dsd_input_level_snapshot level{};
    assert(wait_until(
        [&] {
            return rtl_stream_test_input_level_read(&level) == 1 && level.source == DSD_INPUT_LEVEL_SOURCE_RTL_TCP_CU8
                   && level.updated_ms > committed_ms;
        },
        kWaitMs));
    assert((int)level.digital_agc == want);
}

/* A unit failing on the published connection (the connection breaking there) retires it: 0 while the hand-off of the
 * replacement is held, then what the reconnect's replay wrote to register 0x19. */
void
level_digital_agc_failure(dev_rig& r, int fail_cmd, uint64_t* gen) {
    rig_hold(r, 1);
    rtl_device_test_tcp_fail_command(fail_cmd);
    int rc = 0;
    if (fail_cmd == 0x07) {
        rc = rtl_device_set_testmode(r.dev, 1);
    } else if (fail_cmd == 0x09) {
        rc = rtl_device_set_direct_sampling(r.dev, 1);
    } else {
        rc = rtl_device_set_gain(r.dev, 280);
    }
    rtl_device_test_tcp_fail_command(-1);
    assert(rc == RTL_DEVICE_ENOTCONN);
    assert(rtl_device_test_level_digital_agc(r.dev) == 0);
    /* The replacement is connected and waits for the held hand-off: still 0. */
    assert(wait_until(
        [&] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(r.dev, &st);
            return st.handoff == RTL_TEST_TCP_HANDOFF_QUEUED;
        },
        kWaitMs));
    assert(rtl_device_test_level_digital_agc(r.dev) == 0);
    rig_hold(r, 0);
    *gen += 1U;
    wait_generation(r, *gen);
    expect_level_digital_agc(r.dev, (size_t)(*gen - 1U), 1, 0x25);
}

/* level_digital_agc_follows_commands: what was sent on the current connection decides the published flag (the server
 * acknowledges nothing), and a reconnect's replay publishes it again from what the replay unit wrote. */
void
test_level_digital_agc_follows_commands(void) {
    set_digital_agc(1);
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    /* Nothing sent yet: the server's register is its own. */
    assert(rtl_device_test_level_digital_agc(r.dev) == 0);
    configure(r.dev);
    assert(rtl_device_test_level_digital_agc(r.dev) == 1);
    rig_start(r);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    assert(rtl_device_set_testmode(r.dev, 1) == 0);
    expect_level_digital_agc(r.dev, 0, 0, 0x03);
    assert(rtl_device_set_testmode(r.dev, 0) == 0);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    expect_level_digital_agc(r.dev, 0, 0, 0x05);
    /* The tuner's automatic gain alone (DSD_NEO_RTL_AGC=0) is not looked at. */
    set_digital_agc(0);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    expect_level_digital_agc(r.dev, 0, 0, 0x05);
    set_digital_agc(1);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    /* A direct-sampling command leaves the flag as it was, on and off. */
    assert(rtl_device_set_direct_sampling(r.dev, 2) == 0);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    /* Reconnected: the replay writes the register again. */
    lose_connection(r);
    wait_generation(r, 2U);
    expect_level_digital_agc(r.dev, 1, 1, 0x25);
    assert(rtl_device_set_direct_sampling(r.dev, 0) == 0);
    expect_level_digital_agc(r.dev, 1, 1, 0x25);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    assert(rtl_device_set_direct_sampling(r.dev, 2) == 0);
    expect_level_digital_agc(r.dev, 1, 0, 0x05);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    expect_level_digital_agc(r.dev, 1, 1, 0x25);
    uint64_t gen = 2U;
    level_digital_agc_failure(r, 0x04, &gen);
    level_digital_agc_failure(r, 0x07, &gen);
    level_digital_agc_failure(r, 0x09, &gen);
    rig_close(r);

    /* No register command ever went out: a reconnect sends none, and the new server's register is its own. Test mode
     * off then writes it, the digital AGC as wanted, with no gain ever sent. */
    server_reset(default_script());
    const auto fresh_owner = std::make_unique<dev_rig>();
    dev_rig& fresh = *fresh_owner;
    rig_open(fresh, 0, 0);
    rig_start(fresh);
    lose_connection(fresh);
    wait_generation(fresh, 2U);
    expect_level_digital_agc(fresh.dev, 1, 0, -1);
    assert(rtl_device_set_testmode(fresh.dev, 0) == 0);
    expect_level_digital_agc(fresh.dev, 1, 1, 0x25);
    /* A test-mode-only replay writes the register too. */
    lose_connection(fresh);
    wait_generation(fresh, 3U);
    expect_level_digital_agc(fresh.dev, 2, 1, 0x25);
    rig_close(fresh);
    set_digital_agc(1); /* back to the binary's setting */
}

/* level_digital_agc_under_testmode: while test mode holds register 0x19, an automatic gain request with the digital AGC
 * wanted sends test mode (0x07) in its unit, not the digital AGC: its blocks carry 0, and so do a reconnect's in that
 * state. */
void
test_level_digital_agc_under_testmode(void) {
    set_digital_agc(1);
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    assert(rtl_device_set_testmode(r.dev, 1) == 0);
    expect_level_digital_agc(r.dev, 0, 0, 0x03);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    expect_level_digital_agc(r.dev, 0, 0, 0x03);
    lose_connection(r);
    wait_generation(r, 2U);
    expect_level_digital_agc(r.dev, 1, 0, 0x03);
    rig_close(r);
}

/* level_digital_agc_retired_sender: a gain setter whose connection is replaced while it is in flight fails on it, and
 * leaves the replacement's flag (from its replay) alone. */
void
test_level_digital_agc_retired_sender(void) {
    set_digital_agc(1);
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    expect_level_digital_agc(r.dev, 0, 1, 0x25);
    g_old.rig = &r;
    g_old.held.store(0);
    g_old.armed.store(1);
    rtl_device_test_tcp_set_commit_hook(hold_first_generation, nullptr);
    const int rc = rtl_device_set_gain(r.dev, 280);
    rtl_device_test_tcp_set_commit_hook(nullptr, nullptr);
    assert(rc == RTL_DEVICE_ENOTCONN && g_old.held.load() == 1);
    assert(rig_generation(r) == 2U);
    g_old.rig = nullptr;
    expect_level_digital_agc(r.dev, 1, 1, 0x25);
    rig_close(r);
    set_digital_agc(1); /* back to the binary's setting */
}

/* The replay-snapshot case: the replacement's replay unit is built with no register command (none ever took), and a
 * gain setter still in flight on the retired connection fails while the unit is being sent, marking the gain for the
 * next replay. The flag comes from the unit that was sent: 0. */
struct replay_race {
    dev_rig* rig = nullptr;
    std::atomic<int> armed{0};
    std::atomic<int> replay_sending{0};
    std::atomic<int> old_done{0};
};

replay_race g_replay_race;

void
replay_race_old_commit(uint64_t generation, void* ctx) {
    (void)ctx;
    if (generation != 1U || g_replay_race.armed.load() != 1) {
        return;
    }
    lose_connection(*g_replay_race.rig);
    assert(wait_until([] { return g_replay_race.replay_sending.load() == 1; }, kWaitMs));
}

void
replay_race_replay_send(uint64_t generation, void* ctx) {
    (void)ctx;
    if (generation != 2U || g_replay_race.armed.load() != 1) {
        return;
    }
    g_replay_race.replay_sending.store(1);
    assert(wait_until([] { return g_replay_race.old_done.load() == 1; }, kWaitMs));
}

void
test_level_digital_agc_replay_snapshot(void) {
    set_digital_agc(1);
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    rig_start(r);
    g_replay_race.rig = &r;
    g_replay_race.armed.store(1);
    rtl_device_test_tcp_set_commit_hook(replay_race_old_commit, nullptr);
    rtl_device_test_tcp_set_send_hook(replay_race_replay_send, nullptr);
    const int rc = rtl_device_set_gain(r.dev, 280);
    g_replay_race.old_done.store(1);
    wait_generation(r, 2U);
    g_replay_race.armed.store(0);
    rtl_device_test_tcp_set_send_hook(nullptr, nullptr);
    rtl_device_test_tcp_set_commit_hook(nullptr, nullptr);
    g_replay_race.rig = nullptr;
    assert(rc == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    assert(st.gain_unknown == 1 && st.gain_took == 0);
    expect_level_digital_agc(r.dev, 1, 0, -1);
    rig_close(r);
    set_digital_agc(1); /* back to the binary's setting */
}

/* ---- Manual gain on the server tuner's steps (B6) ---- */

/* A server whose header names tuner @p type with @p count gains. */
conn_script
tuner_script(uint32_t type, uint32_t count) {
    conn_script sc = default_script();
    sc.tuner_type = type;
    sc.gain_count = count;
    return sc;
}

/* The device's recorded manual gain (tenths of a dB); it must be manual. */
int
recorded_manual_gain(rtl_device* dev) {
    assert(rtl_device_is_auto_gain(dev) == 0);
    int gain = -12345;
    assert(rtl_device_get_tuner_gain(dev, &gain) == 0);
    return gain;
}

/* Both setters' manual 30 dB on a server with header @p type / @p count: sent, recorded and reported as @p want. */
void
gain_step_case(uint32_t type, uint32_t count, int want) {
    server_reset(tuner_script(type, count));
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    assert(rtl_device_set_gain(r.dev, 300) == 0);
    assert(recorded_manual_gain(r.dev) == want);
    server_model m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == want && m.reg19 == 0x05);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    int selected = -12345;
    assert(rtl_device_set_gain_nearest(r.dev, 300, &selected) == 0 && selected == want);
    assert(recorded_manual_gain(r.dev) == want);
    m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == want && m.reg19 == 0x05);
    const std::vector<uint32_t> sent{(uint32_t)want, (uint32_t)want};
    assert(server_params(0, 0x04) == sent);
    rig_close(r);
}

/* tcp_gain_snapped_r820t: a manual gain goes out as the nearest step of the tuner the server's header names (its
 * librtlsdr table), from either setter, and that step is what the device records and reports: 30 dB is 29.7 dB on an
 * R820T or R828D (29 gains), 29.0 dB on an E4000 (14 gains). */
void
test_tcp_gain_snapped_r820t(void) {
    gain_step_case(5U, 29U, 297);
    gain_step_case(6U, 29U, 297);
    gain_step_case(1U, 14U, 290);
}

/* tcp_gain_raw_fallback: a tuner librtlsdr does not know, or a header whose gain count is not that tuner's table
 * size, leaves the request as it is, as before. */
void
test_tcp_gain_raw_fallback(void) {
    gain_step_case(0U, 29U, 300);
    gain_step_case(7U, 29U, 300);
    gain_step_case(5U, 28U, 300);
    gain_step_case(1U, 29U, 300);
}

/* A manual request whose step on the R820T is 0 dB (-5.0 dB asked), from either setter: a manual gain of 0 dB, not
 * automatic, which a reconnect keeps. */
void
zero_step_stays_manual(const dev_rig& r) {
    assert(rtl_device_set_gain(r.dev, -50) == 0);
    assert(recorded_manual_gain(r.dev) == 0);
    server_model m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 0 && m.reg19 == 0x05);
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    int selected = -12345;
    assert(rtl_device_set_gain_nearest(r.dev, -50, &selected) == 0 && selected == 0);
    assert(recorded_manual_gain(r.dev) == 0);
    m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 0 && m.reg19 == 0x05);
    lose_connection(r);
    wait_generation(r, 2U);
    m = sync_server(r.dev, 1);
    assert(m.gain_manual == 1 && m.gain == 0 && m.reg19 == 0x05);
    assert(recorded_manual_gain(r.dev) == 0);
}

/* tcp_gain_auto_manual_transitions: manual and automatic gain keep the rtl_tcp gain policy (0x08 off, 0x03 1, the step;
 * 0x03 0 and the digital AGC back), and a manual request whose step is 0 dB stays a manual gain of 0 dB. */
void
test_tcp_gain_auto_manual_transitions(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    const int auto_reg19 = st.digital_agc != 0 ? 0x25 : 0x05;
    (void)sync_server(r.dev, 0);
    size_t mark_n = server_conn_get(0).cmds.size();
    assert(rtl_device_set_gain(r.dev, 300) == 0);
    server_model m = sync_server(r.dev, 0);
    assert(m.gain_manual == 1 && m.gain == 297 && m.reg19 == 0x05);
    server_conn c = server_conn_get(0);
    assert(c.cmds[mark_n].id == 0x08 && c.cmds[mark_n].param == 0U);
    assert(c.cmds[mark_n + 1U].id == 0x03 && c.cmds[mark_n + 1U].param == 1U);
    assert(c.cmds[mark_n + 2U].id == 0x04 && c.cmds[mark_n + 2U].param == 297U);
    mark_n = c.cmds.size();
    assert(rtl_device_set_gain(r.dev, kAutoGain) == 0);
    assert(rtl_device_is_auto_gain(r.dev) == 1);
    m = sync_server(r.dev, 0);
    assert(m.gain_manual == 0 && m.reg19 == auto_reg19);
    c = server_conn_get(0);
    assert(c.cmds[mark_n].id == 0x03 && c.cmds[mark_n].param == 0U);
    assert(c.cmds[mark_n + 1U].id == 0x08);
    zero_step_stays_manual(r);
    rig_close(r);
}

/* tcp_gain_failed_send_keeps_record: a manual gain change whose 0x04 fails records nothing and leaves the caller's
 * selection alone; the reconnect replays the gain that took. */
void
test_tcp_gain_failed_send_keeps_record(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    rtl_device_test_tcp_fail_command(0x04);
    int selected = -12345;
    assert(rtl_device_set_gain_nearest(r.dev, 380, &selected) == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_fail_command(-1);
    assert(selected == -12345);
    assert(recorded_manual_gain(r.dev) == 280);
    wait_generation(r, 2U);
    server_model m = sync_server(r.dev, 1);
    assert(m.gain_manual == 1 && m.gain == 280 && m.reg19 == 0x05);
    rtl_device_test_tcp_fail_command(0x04);
    assert(rtl_device_set_gain(r.dev, 380) == RTL_DEVICE_ENOTCONN);
    rtl_device_test_tcp_fail_command(-1);
    assert(recorded_manual_gain(r.dev) == 280);
    wait_generation(r, 3U);
    m = sync_server(r.dev, 2);
    assert(m.gain_manual == 1 && m.gain == 280 && m.reg19 == 0x05);
    const std::vector<uint32_t> replayed{280U};
    assert(server_params(2, 0x04) == replayed);
    rig_close(r);
}

/* tcp_gain_stale_connection_records_nothing: a manual gain sent whole on a connection (an R820T) that was replaced (by
 * an E4000) before it could record records nothing and reports nothing. The replacement's replay publishes the gain
 * that took before it as the E4000's step, and the next reconnect (an R820T again) the same request as its own step. */
void
test_tcp_gain_stale_connection_records_nothing(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    assert(rtl_device_set_gain(r.dev, 280) == 0);
    (void)sync_server(r.dev, 0);
    server_queue(tuner_script(1U, 14U));
    g_old.rig = &r;
    g_old.held.store(0);
    g_old.armed.store(1);
    rtl_device_test_tcp_set_commit_hook(hold_first_generation, nullptr);
    int selected = -12345;
    const int rc = rtl_device_set_gain_nearest(r.dev, 380, &selected);
    rtl_device_test_tcp_set_commit_hook(nullptr, nullptr);
    assert(rc == RTL_DEVICE_ENOTCONN && g_old.held.load() == 1);
    assert(selected == -12345);
    assert(recorded_manual_gain(r.dev) == 290);
    /* The replacement got only its replay, the old request as the E4000's step. */
    const server_model replaced = sync_server(r.dev, 1);
    assert(replaced.gain_manual == 1 && replaced.gain == 290 && replaced.reg19 == 0x05);
    const std::vector<uint32_t> replayed{290U};
    assert(server_params(1, 0x04) == replayed);
    lose_connection(r);
    wait_generation(r, 3U);
    const server_model m = sync_server(r.dev, 2);
    assert(m.gain_manual == 1 && m.gain == 280 && m.reg19 == 0x05);
    assert(recorded_manual_gain(r.dev) == 280);
    rig_close(r);
}

/* tcp_gain_reconnect_changed_tuner: a reconnect to a server with another tuner replays the original request as that
 * tuner's nearest step, never the old tuner's step re-snapped: 30 dB is 29.7 dB on the R820T and 29.0 dB on the
 * E4000; 38 dB is 34.0 dB on the E4000 (a tie with 42.0, the lower kept) and 38.6 dB back on an R820T, where 34.0 dB
 * would be 33.8. A replay that fails commits no step: the record keeps the last one published. */
void
test_tcp_gain_reconnect_changed_tuner(void) {
    server_reset(default_script());
    const auto r_owner = std::make_unique<dev_rig>();
    dev_rig& r = *r_owner;
    rig_open(r, 0, 0);
    configure(r.dev);
    rig_start(r);
    assert(rtl_device_set_gain(r.dev, 300) == 0);
    assert(recorded_manual_gain(r.dev) == 297);
    (void)sync_server(r.dev, 0);

    server_queue(tuner_script(1U, 14U));
    lose_connection(r);
    wait_generation(r, 2U);
    server_model m = sync_server(r.dev, 1);
    assert(m.gain_manual == 1 && m.gain == 290 && m.reg19 == 0x05);
    assert(recorded_manual_gain(r.dev) == 290);

    int selected = -12345;
    assert(rtl_device_set_gain_nearest(r.dev, 380, &selected) == 0 && selected == 340);
    assert(recorded_manual_gain(r.dev) == 340);
    lose_connection(r);
    wait_generation(r, 3U);
    m = sync_server(r.dev, 2);
    assert(m.gain_manual == 1 && m.gain == 386 && m.reg19 == 0x05);
    assert(recorded_manual_gain(r.dev) == 386);

    /* The E4000 again, its replay failing at the gain: nothing published, the record keeps 38.6 dB. */
    server_queue(tuner_script(1U, 14U));
    rig_hold(r, 1);
    lose_connection(r);
    assert(wait_until([&] { return rtl_device_tcp_handoff_take(r.dev) != 0; }, kWaitMs));
    rtl_device_test_tcp_fail_command(0x04);
    assert(rtl_device_tcp_publish_handoff(r.dev, nullptr, 0U) != 0);
    rtl_device_test_tcp_fail_command(-1);
    assert(recorded_manual_gain(r.dev) == 386);
    assert(server_params(3, 0x04).empty());
    rig_hold(r, 0);
    wait_generation(r, 5U);
    m = sync_server(r.dev, 4);
    assert(m.gain_manual == 1 && m.gain == 386 && m.reg19 == 0x05);
    assert(recorded_manual_gain(r.dev) == 386);
    rig_close(r);
}

/* ---- Stream level ---- */

struct output_reader {
    RtlSdrContext* ctx = nullptr;
    std::atomic<uint64_t> samples{0U};
    std::atomic<int> yields{0};
    std::atomic<int> quit{0};
    std::atomic<int> done{0};
    std::atomic<int> last_rc{0};
    int started = 0;
    dsd_thread_t thread{};
};

std::atomic<int> g_command_queued{0};

int
command_queued(void) {
    return g_command_queued.load();
}

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
read_output(void* arg) {
    auto* reader = static_cast<output_reader*>(arg);
    std::vector<float> block(4096U);
    while (reader->quit.load() == 0) {
        int got = 0;
        const int rc = rtl_stream_read(reader->ctx, block.data(), block.size(), &got);
        if (rc == DSD_RTL_READ_YIELD) {
            /* The decoder applies the queued command here. */
            reader->yields.fetch_add(1);
            g_command_queued.store(0);
            continue;
        }
        if (rc != 0 || got < 0) {
            reader->last_rc.store(rc);
            break;
        }
        reader->samples.fetch_add((uint64_t)got);
    }
    reader->done.store(1);
    DSD_THREAD_RETURN;
}

struct stream_rig {
    std::unique_ptr<dsd_opts> opts;
    RtlSdrContext* ctx = nullptr;
    rtl_device* dev = nullptr;
    output_reader reader;
    char dir[DSD_TEST_PATH_MAX] = {};
    char data_path[DSD_TEST_PATH_MAX] = {};
    char meta_path[DSD_TEST_PATH_MAX] = {};
};

void
stream_opts(stream_rig& r, int capture) {
    r.opts = std::make_unique<dsd_opts>();
    dsd_opts* opts = r.opts.get();
    DSD_MEMSET(opts, 0, sizeof *opts);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtltcp");
    opts->rtltcp_enabled = 1;
    DSD_SNPRINTF(opts->rtltcp_hostname, sizeof opts->rtltcp_hostname, "%s", "127.0.0.1");
    opts->rtltcp_portno = g_srv.port;
    opts->rtlsdr_center_freq = 851012500U;
    opts->rtl_dsp_bw_khz = 48;
    opts->rtl_gain_value = 24;
    opts->frame_dmr = 1;
    if (capture != 0) {
        assert(dsd_test_mkdtemp(r.dir, sizeof r.dir, "dsdneo_rtl_tcp_stream") != nullptr);
        assert(dsd_test_path_join(r.data_path, sizeof r.data_path, r.dir, "capture.iq") == 0);
        assert(dsd_test_path_join(r.meta_path, sizeof r.meta_path, r.dir, "capture.iq.json") == 0);
        opts->iq_capture_requested = 1;
        opts->iq_capture_format = DSD_IQ_FORMAT_CU8;
        DSD_SNPRINTF(opts->iq_capture_path, sizeof opts->iq_capture_path, "%s", r.data_path);
    }
}

void
stream_open(stream_rig& r, int capture, int reader) {
    stream_opts(r, capture);
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
    assert(rtl_stream_create(r.opts.get(), &r.ctx) == 0 && r.ctx != nullptr);
    assert(rtl_stream_start(r.ctx) == 0);
    r.dev = rtl_stream_test_device();
    assert(r.dev != nullptr);
    if (reader != 0) {
        r.reader.ctx = r.ctx;
        start_thread(&r.reader.thread, read_output, &r.reader);
        r.reader.started = 1;
    }
}

void
stop_reader(stream_rig& r) {
    if (r.reader.started == 0) {
        return;
    }
    r.reader.quit.store(1);
    assert(wait_until([&] { return r.reader.done.load() != 0; }, kWaitMs));
    dsd_thread_join(r.reader.thread);
    r.reader.started = 0;
}

void
stream_close(stream_rig& r) {
    stop_reader(r);
    (void)rtl_stream_stop(r.ctx);
    (void)rtl_stream_destroy(r.ctx);
    r.ctx = nullptr;
    r.dev = nullptr;
}

/* The stream's device, lost and with no stream yet (its reader is reconnecting or its hand-off waits). */
void
stream_lose_connection(const stream_rig& r) {
    server_kill();
    assert(wait_until([&] { return rtl_device_has_stream(r.dev) == 0; }, kWaitMs));
}

/* One window of a connected stream that only pauses: the server stops sending, a command is queued 50 ms in, and the
 * decoder's read is watched until kPauseWindowMs after the pause began, on the realtime clock. The stall rule ends a
 * connection after kRcvTimeoMs times DSD_NEO_TCP_MAX_TIMEOUTS of silence counted from its last receive, which can
 * begin before the pause; a runner that overslept the window, or kept a thread off the CPU, can reach it, and then the
 * reader reconnects, has no stream and rightly yields. So the window says something only when the device kept the
 * connection it had throughout (the same published generation, no other accepted, a stream at every look); then the
 * command must still be waiting. Returns whether the window said something. */
constexpr uint64_t kPauseWindowMs = 250U;

int
paused_stream_keeps_command_waiting(const stream_rig& r) {
    rtl_device_test_tcp_state before{};
    rtl_device_test_tcp_state_get(r.dev, &before);
    const size_t conns = server_conn_count();
    const int yields = r.reader.yields.load();
    g_srv.paused.store(1);
    const uint64_t t0 = now_ms();
    (void)wait_until([&] { return now_ms() - t0 >= 50U; }, kWaitMs);
    g_command_queued.store(1);
    int kept_stream = 1;
    while (now_ms() - t0 < kPauseWindowMs) {
        kept_stream &= rtl_device_has_stream(r.dev);
        dsd_sleep_ms(5U);
    }
    /* The yield count first: a reconnect that let a yield through has moved the generation by the looks after it. */
    const int yielded = r.reader.yields.load() != yields;
    rtl_device_test_tcp_state after{};
    rtl_device_test_tcp_state_get(r.dev, &after);
    const int same_connection = kept_stream && rtl_device_has_stream(r.dev) && after.generation == before.generation
                                && server_conn_count() == conns;
    const uint64_t window_ms = now_ms() - t0;
    g_command_queued.store(0);
    g_srv.paused.store(0);
    if (!same_connection) {
        DSD_FPRINTF(stderr, "paused window of %llu ms reached the stall rule; repeating it\n",
                    (unsigned long long)window_ms);
        assert(wait_until([&] { return rtl_device_has_stream(r.dev) == 1; }, kWaitMs));
        const uint64_t samples = r.reader.samples.load();
        assert(wait_until([&] { return r.reader.samples.load() > samples + 4096U; }, kWaitMs));
        return 0;
    }
    assert(!yielded);
    return 1;
}

/* unavailable_server_command_applies (B3): while the server is gone the decoder's read gives way to a queued command
 * at once, and a connected stream that only pauses never does. */
void
test_unavailable_server_command_applies(void) {
    const conn_script sc;
    server_reset(sc);
    dsd_runtime_set_controls_pending(command_queued);
    stream_rig r;
    stream_open(r, 0, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    /* Connected but paused: a queued command waits. Repeated while a slow runner pushes the window into the stall
     * rule, as many times as it takes for one to hold, within a bound. */
    int held = 0;
    for (int attempt = 0; attempt < 5 && !held; ++attempt) {
        held = paused_stream_keeps_command_waiting(r);
    }
    assert(held);
    /* Gone: it applies at once (a read that waited for the stream would wait until the server is back). */
    const int yields_before = r.reader.yields.load();
    g_srv.up.store(0);
    stream_lose_connection(r);
    g_command_queued.store(1);
    assert(wait_until([&] { return r.reader.yields.load() > yields_before; }, kPromptMs));
    assert(g_command_queued.load() == 0);
    g_srv.up.store(1);
    const uint64_t before = r.reader.samples.load();
    assert(wait_until([&] { return r.reader.samples.load() > before + 4096U; }, kWaitMs));
    stream_close(r);
    dsd_runtime_set_controls_pending(nullptr);
}

/* tcp_gain_stream_copy_follows_reconnect: the stream opens at 30 dB on an R820T (29.7 dB on the device) and the server
 * comes back with an E4000, where the replay puts 29.0 dB: the stream's own copies of the gain (the dongle's, the auto
 * squelch's context) follow the new step with the device and the published gain. */
void
test_tcp_gain_stream_copy_follows_reconnect(void) {
    server_reset(default_script());
    stream_rig r;
    stream_opts(r, 0);
    r.opts->rtl_gain_value = 30;
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
    assert(rtl_stream_create(r.opts.get(), &r.ctx) == 0 && r.ctx != nullptr);
    assert(rtl_stream_start(r.ctx) == 0);
    r.dev = rtl_stream_test_device();
    assert(r.dev != nullptr);
    assert(recorded_manual_gain(r.dev) == 297);
    server_queue(tuner_script(1U, 14U));
    /* Down while the loss is seen, as the other losses here are: a server that answers at once lets the reader
     * reconnect before the poll sees it without a stream. */
    g_srv.up.store(0);
    stream_lose_connection(r);
    g_srv.up.store(1);
    wait_generation_of(r.dev, 2U);
    assert(recorded_manual_gain(r.dev) == 290);
    int published = 0;
    int is_auto = -1;
    assert(rtl_stream_get_gain(&published, &is_auto) == 0 && published == 290 && is_auto == 0);
    int dongle_gain = 0;
    int squelch_gain = 0;
    rtl_stream_test_tuner_gain_copies(&dongle_gain, &squelch_gain);
    assert(dongle_gain == 290 && squelch_gain == 290);
    stream_close(r);
}

/* preconfig_backlog_discarded: the controller is held behind a retune while the reconnected server streams far more
 * pre-configuration I/Q than the post-reset mute covers; none of it reaches the capture (which sees what reaches the
 * rings), and the capture after the gap holds whole pairs of the server's configured I/Q. */
std::atomic<int> g_hold_retune{0};
std::atomic<int> g_retune_held{0};

void
hold_retune(int kind, void* ctx) {
    (void)ctx;
    if (kind != RTL_STREAM_TEST_WORK_RETUNE || g_hold_retune.load() == 0) {
        return;
    }
    g_retune_held.store(1);
    while (g_hold_retune.load() != 0) {
        dsd_sleep_ms(1U);
    }
}

void
test_preconfig_backlog_discarded(void) {
    server_reset(default_script());
    conn_script pre;
    pre.pre_until_command = 1;
    /* Large chunks: the backlog below takes a few dozen sleeps, not hundreds a slow runner's timer stretches. */
    pre.chunks = {65536U};
    server_queue(conn_script{});
    server_queue(pre);
    rtl_stream_test_set_controller_work_hook(hold_retune, nullptr);
    stream_rig r;
    stream_open(r, 1, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    g_hold_retune.store(1);
    assert(dsd_rtl_stream_test_request_retune(852000000L, 0) == 0);
    assert(wait_until([] { return g_retune_held.load() != 0; }, kWaitMs));
    stream_lose_connection(r);
    /* The reconnected server streams pre-configuration I/Q while the hand-off waits behind the retune. */
    assert(wait_until([] { return server_conn_count() >= 2U && server_conn_get(1).pre_sent > 1500000U; }, kWaitMs));
    rtl_device_test_tcp_state st{};
    rtl_device_test_tcp_state_get(r.dev, &st);
    assert(st.handoff == RTL_TEST_TCP_HANDOFF_QUEUED);
    g_hold_retune.store(0);
    assert(wait_until([&] { return rtl_device_has_stream(r.dev) == 1; }, kWaitMs));
    const uint64_t before = r.reader.samples.load();
    assert(wait_until([&] { return r.reader.samples.load() > before + 65536U; }, kWaitMs));
    stream_close(r);
    rtl_stream_test_set_controller_work_hook(nullptr, nullptr);
    g_retune_held.store(0);

    dsd_iq_replay_config cfg{};
    char err[256] = {};
    assert(dsd_iq_replay_read_metadata(r.meta_path, &cfg, err, sizeof err) == 0);
    uint64_t gap_offset = 0U;
    for (uint32_t i = 0; i < cfg.event_count; ++i) {
        if (cfg.events[i].kind == DSD_IQ_EVENT_RESET
            && strcmp(cfg.events[i].reason, RTL_STREAM_GAP_REASON_TCP_RECONNECT) == 0) {
            gap_offset = cfg.events[i].byte_offset;
        }
    }
    dsd_iq_replay_config_clear(&cfg);
    assert(gap_offset > 0U);
    const std::vector<unsigned char> data = read_file(r.data_path);
    assert(data.size() > gap_offset + 65536U);
    for (size_t i = 0; i < data.size(); ++i) {
        assert(((i & 1U) == 0U) == (data[i] >= 0x80U));
        assert(byte_phase(data[i]) != PHASE_PRE);
    }
    assert(dsd_test_remove_temp_dir(r.dir, kCaptureFiles) == 0);
}

/* restart_without_capture_keeps_the_file (issue #743 B16, the stream's half): a stream that recorded to the capture
 * stops, and the stream after it starts with the capture off, as app-control restarts a recording stream
 * (svc_rtl_restart_locked()), the path still set. The second stream runs on samples and never opens the path: the file
 * the first one recorded and its sidecar keep every byte. */
void
test_restart_without_capture_keeps_the_file(void) {
    conn_script big;
    /* Large chunks: the second stream's samples below take a few dozen sleeps, not the thousand a slow runner's timer
       stretches past the wait (macOS). */
    big.chunks = {65536U};
    server_reset(big);
    stream_rig r;
    stream_open(r, 1, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    stream_close(r);
    const std::vector<unsigned char> data = read_file(r.data_path);
    const std::vector<unsigned char> meta = read_file(r.meta_path);
    assert(data.size() > 4096U && !meta.empty());

    stream_rig again;
    stream_opts(again, 0);
    DSD_SNPRINTF(again.opts->iq_capture_path, sizeof again.opts->iq_capture_path, "%s", r.data_path);
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
    assert(rtl_stream_create(again.opts.get(), &again.ctx) == 0 && again.ctx != nullptr);
    assert(rtl_stream_start(again.ctx) == 0);
    again.dev = rtl_stream_test_device();
    again.reader.ctx = again.ctx;
    start_thread(&again.reader.thread, read_output, &again.reader);
    again.reader.started = 1;
    assert(wait_until([&] { return again.reader.samples.load() > 65536U; }, kWaitMs));
    stream_close(again);

    assert(read_file(r.data_path) == data);
    assert(read_file(r.meta_path) == meta);
    assert(dsd_test_remove_temp_dir(r.dir, kCaptureFiles) == 0);
}

/* stop_with_handoff_queued_and_claimed: a stop with the hand-off queued behind a retune, and one with the hand-off
 * taken (the controller inside its stream boundary), joins; the reconnected connection is closed. */
std::atomic<int> g_stop_at_gate{0};
RtlSdrContext* g_stop_ctx = nullptr;
std::atomic<int> g_stop_done{0};

DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
__stdcall
#endif
stream_stopper(void* arg) {
    (void)arg;
    (void)rtl_stream_stop(g_stop_ctx);
    g_stop_done.store(1);
    DSD_THREAD_RETURN;
}

dsd_thread_t g_stream_stopper{};
std::atomic<int> g_stream_stopper_started{0}; /* set once g_stream_stopper holds the thread */

void
stop_at_gate(int step, void* ctx) {
    (void)ctx;
    if (step != RTL_STREAM_TEST_BOUNDARY_GATE || g_stop_at_gate.exchange(0) == 0) {
        return;
    }
    rtl_device* dev = rtl_stream_test_device();
    start_thread(&g_stream_stopper, stream_stopper, nullptr);
    g_stream_stopper_started.store(1);
    assert(wait_until(
        [&] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(dev, &st);
            return st.stop_requested != 0;
        },
        kWaitMs));
}

void
test_stop_with_handoff_queued_and_claimed(void) {
    /* Queued behind a held retune. */
    server_reset(default_script());
    rtl_stream_test_set_controller_work_hook(hold_retune, nullptr);
    stream_rig r;
    stream_open(r, 0, 0);
    g_hold_retune.store(1);
    assert(dsd_rtl_stream_test_request_retune(852000000L, 0) == 0);
    assert(wait_until([] { return g_retune_held.load() != 0; }, kWaitMs));
    stream_lose_connection(r);
    assert(wait_until(
        [&] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(r.dev, &st);
            return st.handoff == RTL_TEST_TCP_HANDOFF_QUEUED;
        },
        kWaitMs));
    g_stop_ctx = r.ctx;
    g_stop_done.store(0);
    start_thread(&g_stream_stopper, stream_stopper, nullptr);
    /* The device stop cancels the hand-off and joins the reader, which closes the connection; then the held controller
     * is let go and joined. */
    assert(wait_until([] { return server_conn_get(1).ended != 0; }, kWaitMs));
    g_hold_retune.store(0);
    assert(wait_until([] { return g_stop_done.load() != 0; }, kWaitMs));
    dsd_thread_join(g_stream_stopper);
    (void)rtl_stream_destroy(r.ctx);
    r.ctx = nullptr;
    rtl_stream_test_set_controller_work_hook(nullptr, nullptr);
    g_retune_held.store(0);
    assert(server_conn_count() == 2U);

    /* Taken: the stop comes at the boundary's gate. */
    server_reset(default_script());
    stream_rig r2;
    stream_open(r2, 0, 0);
    g_stop_ctx = r2.ctx;
    g_stop_done.store(0);
    g_stream_stopper_started.store(0);
    g_stop_at_gate.store(1);
    rtl_stream_test_set_stream_boundary_probe(stop_at_gate, nullptr);
    server_kill();
    assert(wait_until([] { return g_stop_done.load() != 0 && g_stream_stopper_started.load() != 0; }, kWaitMs));
    dsd_thread_join(g_stream_stopper);
    rtl_stream_test_set_stream_boundary_probe(nullptr, nullptr);
    assert(g_stop_at_gate.load() == 0);
    assert(wait_until([] { return server_conn_count() >= 2U && server_conn_get(1).ended != 0; }, kWaitMs));
    (void)rtl_stream_destroy(r2.ctx);
    r2.ctx = nullptr;
    assert(server_conn_count() == 2U);
}

/* stop_waits_for_demod_block_before_retune: a retune the controller took before a stop reaches its reconfigure gate
 * while the stop is under way and the demod thread is still inside a block. The gate's wait for an idle demod does not
 * end on the stop: the retune rewrites demod state only once the block has ended, and the stop still joins. */
std::atomic<int> g_hold_demod_block{0};    /* armed: the next block stops before its output write */
std::atomic<int> g_demod_block_held{0};    /* the demod thread is stopped inside its block */
std::atomic<int> g_release_demod_block{0}; /* let it go on */
std::atomic<int> g_idle_wait_begun{0};
std::atomic<int> g_idle_wait_end{
    0}; /* how the first wait for an idle demod ended (RTL_STREAM_TEST_DEMOD_IDLE_WAIT_*) */

void
hold_demod_block(int stage, size_t count, void* ctx) {
    (void)count;
    (void)ctx;
    if (stage != RTL_STREAM_TEST_REPLAY_DEMOD_BEFORE_OUTPUT_WRITE || g_hold_demod_block.exchange(0) == 0) {
        return;
    }
    g_demod_block_held.store(1);
    /* Bounded, so a wait that never ends fails the case rather than hanging it. */
    (void)wait_until([] { return g_release_demod_block.load() != 0; }, 3U * kWaitMs);
}

void
note_demod_idle_wait(int event, void* ctx) {
    (void)ctx;
    if (event == RTL_STREAM_TEST_DEMOD_IDLE_WAIT_BEGIN) {
        g_idle_wait_begun.fetch_add(1);
        return;
    }
    int none = 0;
    (void)g_idle_wait_end.compare_exchange_strong(none, event);
}

void
test_stop_waits_for_demod_block_before_retune(void) {
    server_reset(default_script());
    g_hold_demod_block.store(0);
    g_demod_block_held.store(0);
    g_release_demod_block.store(0);
    g_idle_wait_begun.store(0);
    g_idle_wait_end.store(0);
    rtl_stream_test_set_controller_work_hook(hold_retune, nullptr);
    rtl_stream_test_set_replay_stage_hook(hold_demod_block, nullptr);
    stream_rig r;
    stream_open(r, 0, 0);
    /* The demod thread stops inside a block, and the controller holds a retune it took. */
    g_hold_demod_block.store(1);
    assert(wait_until([] { return g_demod_block_held.load() != 0; }, kWaitMs));
    g_hold_retune.store(1);
    assert(dsd_rtl_stream_test_request_retune(852000000L, 0) == 0);
    assert(wait_until([] { return g_retune_held.load() != 0; }, kWaitMs));
    rtl_stream_test_set_demod_idle_wait_probe(note_demod_idle_wait, nullptr);
    /* A stop starts (the stream's exit flag is set before the device's stop latch), then the retune goes on into its
     * gate. */
    g_stop_ctx = r.ctx;
    g_stop_done.store(0);
    start_thread(&g_stream_stopper, stream_stopper, nullptr);
    assert(wait_until(
        [&] {
            rtl_device_test_tcp_state st{};
            rtl_device_test_tcp_state_get(r.dev, &st);
            return st.stop_requested != 0;
        },
        kWaitMs));
    g_hold_retune.store(0);
    assert(wait_until([] { return g_idle_wait_begun.load() != 0; }, kWaitMs));
    /* A wait that the stop ends returns at once, with the block still running. */
    (void)wait_until([] { return g_idle_wait_end.load() != 0; }, 250U);
    const int end_while_block_ran = g_idle_wait_end.load();
    g_release_demod_block.store(1);
    assert(wait_until([] { return g_stop_done.load() != 0; }, kWaitMs));
    dsd_thread_join(g_stream_stopper);
    (void)rtl_stream_destroy(r.ctx);
    r.ctx = nullptr;
    rtl_stream_test_set_demod_idle_wait_probe(nullptr, nullptr);
    rtl_stream_test_set_replay_stage_hook(nullptr, nullptr);
    rtl_stream_test_set_controller_work_hook(nullptr, nullptr);
    g_retune_held.store(0);
    assert(end_while_block_ran == 0);
    assert(g_idle_wait_end.load() == RTL_STREAM_TEST_DEMOD_IDLE_WAIT_END_IDLE);
}

/* stop_leaves_no_deemph_scale (issue #1183): a block that was under way as a stop began publishes its de-emphasis gain
 * and scale after the session's reset; the stop clears them again once the demod thread has joined. */
void
test_stop_leaves_no_deemph_scale(void) {
    server_reset(default_script());
    g_hold_demod_block.store(0);
    g_demod_block_held.store(0);
    g_release_demod_block.store(0);
    rtl_stream_test_set_replay_stage_hook(hold_demod_block, nullptr);
    stream_rig r;
    stream_opts(r, 0);
    r.opts->frame_dmr = 0;
    r.opts->analog_only = 1;
    r.opts->monitor_input_audio = 1;
    r.opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    dsd_input_failure_clear();
    dsd_exitflag_store(0);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_DEEMPH", "75") == 0);
    dsd_neo_config_init();
    assert(rtl_stream_create(r.opts.get(), &r.ctx) == 0 && r.ctx != nullptr);
    assert(rtl_stream_start(r.ctx) == 0);
    /* A block of the 75 us it opened on, then the change. */
    assert(wait_until([] { return rtl_stream_monitor_deemph_gain() > 1.01; }, kWaitMs));
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_DEEMPH", "nfm") == 0);
    dsd_neo_config_init();
    assert(wait_until([] { return rtl_stream_monitor_deemph_scale() > 2.0; }, kWaitMs));
    g_hold_demod_block.store(1);
    assert(wait_until([] { return g_demod_block_held.load() != 0; }, kWaitMs));
    const uint32_t session = rtl_stream_session_generation();
    g_stop_ctx = r.ctx;
    g_stop_done.store(0);
    start_thread(&g_stream_stopper, stream_stopper, nullptr);
    /* The session's own reset is through, both values of it, before the block goes on. */
    assert(wait_until(
        [&] {
            return rtl_stream_session_generation() != session && rtl_stream_monitor_deemph_gain() < 1.0 + 1e-6
                   && rtl_stream_monitor_deemph_scale() < 1.0 + 1e-6;
        },
        kWaitMs));
    g_release_demod_block.store(1);
    assert(wait_until([] { return g_stop_done.load() != 0; }, kWaitMs));
    dsd_thread_join(g_stream_stopper);
    assert(std::fabs(rtl_stream_monitor_deemph_scale() - 1.0) < 1e-6);
    assert(std::fabs(rtl_stream_monitor_deemph_gain() - 1.0) < 1e-6);
    (void)rtl_stream_destroy(r.ctx);
    r.ctx = nullptr;
    rtl_stream_test_set_replay_stage_hook(nullptr, nullptr);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* full_output_write_gives_up_on_stop: a stop wakes the demod's output write, and with no decoder left to read a full
 * ring the write gives up instead of waiting for room, so the stop's join of the demod thread returns. */
void
test_full_output_write_gives_up_on_stop(void) {
    rtl_stream_test_full_output_write w{};
    assert(rtl_stream_test_full_output_write_on_stop(&w) == 0);
    assert(w.exit_forced == 0);
    assert(w.written == 0U);
    assert(w.elapsed_ms < 500U);
}

/* controller_create_failure_fails_start (B17): a controller thread that cannot start fails the rtl_tcp stream's start
 * and leaves nothing behind. */
int g_create_calls = 0;

int
fail_first_create(dsd_thread_t* thread, dsd_thread_fn entry, void* ctx) {
    if (g_create_calls++ == 0) {
        return -1;
    }
    return dsd_thread_create(thread, entry, ctx);
}

void
test_controller_create_failure_fails_start(void) {
    server_reset(default_script());
    stream_rig r;
    stream_opts(r, 0);
    g_create_calls = 0;
    rtl_stream_test_set_thread_create(fail_first_create);
    assert(rtl_stream_create(r.opts.get(), &r.ctx) == 0 && r.ctx != nullptr);
    assert(rtl_stream_start(r.ctx) != 0);
    rtl_stream_test_set_thread_create(nullptr);
    assert(g_create_calls >= 1);
    assert(rtl_stream_test_has_resources() == 0);
    (void)rtl_stream_destroy(r.ctx);
    assert(wait_until([] { return server_conn_count() >= 1U && server_conn_get(0).ended != 0; }, kWaitMs));
}

/* quit_during_outage_exits: with the server gone for a while (the reconnect backing off), an exit request (QUIT
 * raises it at submit) ends the decoder's read and the stream's stop promptly. */
void
test_quit_during_outage_exits(void) {
    server_reset(default_script());
    stream_rig r;
    stream_open(r, 0, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    g_srv.up.store(0);
    stream_lose_connection(r);
    dsd_sleep_ms(2500U);
    const uint64_t t0 = now_ms();
    dsd_exitflag_store(1);
    assert(wait_until([&] { return r.reader.done.load() != 0; }, kPromptMs));
    dsd_thread_join(r.reader.thread);
    r.reader.started = 0;
    (void)rtl_stream_stop(r.ctx);
    assert(now_ms() - t0 < kPromptMs + kPromptMs / 2U);
    (void)rtl_stream_destroy(r.ctx);
    r.ctx = nullptr;
    dsd_exitflag_store(0);
    g_srv.up.store(1);
}

/* retune_keeps_pair_alignment, through the stream: controller retunes, with their mutes (armed while chunks are being
 * muted) and capture events, while odd-sized chunks flow; the capture keeps its I/Q pairing. */
void
test_stream_retune_keeps_pair_alignment(void) {
    conn_script odd;
    odd.chunks = {4095U, 3U, 1001U, 7U, 2049U};
    odd.chunk_gap_ms = 1U;
    server_reset(odd);
    stream_rig r;
    stream_open(r, 1, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    for (int i = 0; i < 8; ++i) {
        assert(dsd_rtl_stream_test_request_retune(851000000L + (long)i * 25000L, static_cast<int>(kWaitMs)) == 0);
        const uint64_t before = r.reader.samples.load();
        assert(wait_until([&] { return r.reader.samples.load() > before + 2048U; }, kWaitMs));
    }
    stream_close(r);
    const std::vector<unsigned char> data = read_file(r.data_path);
    assert(data.size() > 65536U);
    for (size_t i = 0; i < data.size(); ++i) {
        assert(((i & 1U) == 0U) == (data[i] >= 0x80U));
    }
    assert(dsd_test_remove_temp_dir(r.dir, kCaptureFiles) == 0);
}

/* fp_mode_applied_on_stream_threads (issue #672 B12): every thread a real rtl_tcp stream starts (the reader, the
 * controller, the demod) applies the run's FTZ/DAZ mode at its entry, though the thread that opens the stream holds the
 * opposite mode, so it is not inheritance; a reopen after an on-to-off restart applies the new run's mode. */
std::mutex g_fp_seen_lock;
std::vector<std::pair<std::string, unsigned int>> g_fp_seen;

void
fp_observe(const char* thread_tag, unsigned int csr) {
    const std::lock_guard<std::mutex> hold(g_fp_seen_lock);
    g_fp_seen.emplace_back(thread_tag, csr & DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
}

void
fp_set_caller_bits(unsigned int bits) {
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    _mm_setcsr((_mm_getcsr() & ~DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS) | bits);
#else
    (void)bits;
#endif
}

void
fp_stream_run(dsd_fp_mode mode, unsigned int caller_bits, unsigned int want_bits) {
    {
        const std::lock_guard<std::mutex> hold(g_fp_seen_lock);
        g_fp_seen.clear();
    }
    dsd_runtime_fp_mode_publish(mode);
    fp_set_caller_bits(caller_bits);
    stream_rig r;
    stream_open(r, 0, 1);
    assert(wait_until([&] { return r.reader.samples.load() > 4096U; }, kWaitMs));
    stream_close(r);
    const std::lock_guard<std::mutex> hold(g_fp_seen_lock);
    for (const char* tag : {"rtl_tcp", "rtl_controller", "rtl_demod"}) {
        int seen = 0;
        for (const auto& entry : g_fp_seen) {
            if (entry.first == tag) {
                seen++;
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
                assert(entry.second == want_bits);
#else
                (void)want_bits;
#endif
            }
        }
        if (seen == 0) {
            DSD_FPRINTF(stderr, "no FTZ/DAZ apply seen on %s\n", tag);
        }
        assert(seen > 0);
    }
}

void
test_fp_mode_applied_on_stream_threads(void) {
    server_reset(default_script());
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    const unsigned int original = _mm_getcsr();
#endif
    dsd_runtime_fp_mode_set_observer(fp_observe);
    fp_stream_run(DSD_FP_MODE_ON, 0U, DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
    fp_stream_run(DSD_FP_MODE_OFF, DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS, 0U);
    dsd_runtime_fp_mode_set_observer(nullptr);
    dsd_runtime_fp_mode_publish(DSD_FP_MODE_INHERIT);
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    _mm_setcsr(original);
#endif
}

/* commands_raise_no_sigpipe: a command to a connection that is gone fails, and never raises SIGPIPE (MSG_NOSIGNAL, or
 * SO_NOSIGPIPE where that is missing). The rest of this test ignores SIGPIPE, so a case that sends on a connection
 * taken down (old_sender_does_not_touch_replacement) runs again in a child process with SIGPIPE's default
 * disposition, which a raised SIGPIPE would kill. main() forks that child before this process starts any thread (a
 * case's threads do not survive fork()) and waits for it; this case checks how it ended. */
const char* const kSigpipeCase = "old_sender_does_not_touch_replacement";
int g_sigpipe_child_ran = 0;
int g_sigpipe_child_status = 0;

/* Fork the SIGPIPE child. Returns 1 in the child, which then runs kSigpipeCase alone with SIGPIPE's default
 * disposition; 0 in this process once the child ended, its status kept. */
int
fork_sigpipe_child(void) {
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        return 1;
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    g_sigpipe_child_status = status;
    g_sigpipe_child_ran = 1;
    return 0;
}

void
test_commands_raise_no_sigpipe(void) {
    assert(g_sigpipe_child_ran != 0);
    const int status = g_sigpipe_child_status;
    if (WIFSIGNALED(status)) {
        DSD_FPRINTF(stderr, "the child died of signal %d\n", WTERMSIG(status));
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* socket_failure_after_cancel (issue #1027): a first connect whose socket cannot be created (every descriptor in use)
 * after a stop or exit latched is a cancelled open: it reports nothing over an earlier failure. Not cancelled, the
 * same failure is an open's NETWORK failure with the socket's own error code. */
void
test_socket_failure_after_cancel(void) {
    const auto ring_owner = std::make_unique<input_ring_state>();
    input_ring_state& ring = *ring_owner;
    assert(input_ring_init(&ring, 4096U) == 0);
    int port = 0;
    const dsd_socket_t refusing = refusing_socket(&port);
    struct rlimit before{};
    assert(getrlimit(RLIMIT_NOFILE, &before) == 0);
    struct rlimit lowered = before;
    if (lowered.rlim_cur == RLIM_INFINITY || lowered.rlim_cur > 256U) {
        lowered.rlim_cur = 256U;
    }
    assert(setrlimit(RLIMIT_NOFILE, &lowered) == 0);
    std::vector<int> held;
    for (;;) {
        const int fd = dup(STDERR_FILENO);
        if (fd < 0) {
            break;
        }
        held.push_back(fd);
    }
    for (int exiting = 1; exiting >= 0; --exiting) {
        dsd_input_failure_clear();
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_REFUSED, 111);
        const dsd_input_failure_record seeded = latch();
        dsd_exitflag_store(exiting);
        struct rtl_device* dev = rtl_device_create_tcp("127.0.0.1", port, &ring, 0);
        dsd_exitflag_store(0);
        const dsd_input_failure_record now = latch();
        if (dev != nullptr) {
            rtl_device_destroy(dev);
        }
        if (exiting != 0 && (now.kind != seeded.kind || now.generation != seeded.generation)) {
            DSD_FPRINTF(stderr, "FAIL: a cancelled connect whose socket failed reported kind %d (want the held %d)\n",
                        (int)now.kind, (int)seeded.kind);
        }
        assert(dev == nullptr);
        if (exiting != 0) {
            assert(now.kind == seeded.kind && now.native_code == seeded.native_code
                   && now.generation == seeded.generation);
        } else {
            assert(now.kind == DSD_INPUT_FAILURE_NETWORK && now.open_failure == 1 && now.native_code == EMFILE);
        }
    }
    for (const int fd : held) {
        (void)close(fd);
    }
    assert(setrlimit(RLIMIT_NOFILE, &before) == 0);
    dsd_socket_close(refusing);
    dsd_input_failure_clear();
    input_ring_destroy(&ring);
}

/* socket_failure_after_cancel runs in a child process main() forks before any thread starts, alone: no server thread
 * or earlier case's connection can free a descriptor while every one is taken, which would let the socket open. This
 * case checks how the child ended. */
int g_descriptor_child_ran = 0;
int g_descriptor_child_status = 0;

/* Fork the descriptor child. Returns 1 in the child, 0 in this process once it ended, its status kept. */
int
fork_descriptor_child(void) {
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        return 1;
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    g_descriptor_child_status = status;
    g_descriptor_child_ran = 1;
    return 0;
}

void
test_socket_failure_after_cancel_in_its_child(void) {
    assert(g_descriptor_child_ran != 0);
    const int status = g_descriptor_child_status;
    if (WIFSIGNALED(status)) {
        DSD_FPRINTF(stderr, "the descriptor child died of signal %d\n", WTERMSIG(status));
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Issue #1072: a stream opens on its options' front-end settings, whatever is exported (the start has read that), and is
 * asked for others while its threads run. Stopped, it is neither locked nor training; the next session's stream opens
 * on that session's own. */
void
test_front_end_settings_are_the_opens(void) {
    static const char* const kExported[][2] = {{"DSD_NEO_TCP_AUTOTUNE", "1"},
                                               {"DSD_NEO_AUTO_PPM", "1"},
                                               {"DSD_NEO_IQ_DC_SHIFT", "7"},
                                               {"DSD_NEO_TED_GAIN", "0.3"}};
    for (int pass = 0; pass < 3; pass++) {
        /* The last pass opens with both switches on over exported zeros. */
        const int on = pass == 2 ? 1 : 0;
        for (const auto& e : kExported) {
            assert(dsd_test_setenv(e[0], on && e[1][1] == '\0' && e[1][0] == '1' ? "0" : e[1], 1) == 0);
        }
        dsd_neo_config_init();
        stream_rig r{};
        stream_opts(r, 0);
        r.opts->rtl_iq_dc_shift = 13 - pass;
        r.opts->rtl_ted_gain = 0.04f;
        r.opts->rtl_auto_ppm = on;
        r.opts->rtltcp_autotune = on;
        dsd_input_failure_clear();
        dsd_exitflag_store(0);
        assert(rtl_stream_create(r.opts.get(), &r.ctx) == 0 && r.ctx != nullptr);
        assert(rtl_stream_start(r.ctx) == 0);
        r.dev = rtl_stream_test_device();
        r.reader.ctx = r.ctx;
        start_thread(&r.reader.thread, read_output, &r.reader);
        r.reader.started = 1;
        int shift = 0;
        assert(rtl_stream_get_auto_ppm() == on); /* the pass before left it on */
        assert(rtl_stream_get_iq_balance() == 0 && rtl_stream_get_iq_dc(&shift) == 0);
        assert(shift == 13 - pass);
        assert(lroundf(rtl_stream_get_ted_gain() * 1000.0f) == 40);

        /* A block through the demod: the receive thread runs its loop, past where it once took the variable. */
        rtl_stream_toggle_iq_balance(1);
        assert(wait_until([] { return rtl_stream_test_front_end_waiting() == 0; }, kWaitMs));
        assert(rtl_device_test_tcp_autotune(r.dev) == on);
        assert(rtl_stream_set_rtltcp_autotune(on ? 0 : 1) == 0);
        rtl_stream_set_iq_dc(1, 9);
        rtl_stream_set_ted_gain(0.05f);
        assert(wait_until([] { return rtl_stream_test_front_end_waiting() == 0; }, kWaitMs));
        assert(rtl_device_test_tcp_autotune(r.dev) == (on ? 0 : 1));

        stop_reader(r); /* its reads run the auto-PPM controller */
        rtl_stream_set_auto_ppm(1);
        g_auto_ppm_enabled.store(1);
        g_auto_ppm_training.store(1);
        g_auto_ppm_locked.store(1);
        (void)rtl_stream_stop(r.ctx);
        assert(g_auto_ppm_enabled.load() == 0 && g_auto_ppm_training.load() == 0 && g_auto_ppm_locked.load() == 0);
        stream_close(r);
    }
    for (const auto& e : kExported) {
        assert(dsd_test_unsetenv(e[0]) == 0);
    }
    dsd_neo_config_init();
}

struct named_test {
    const char* name;
    void (*run)(void);
};

const named_test kTests[] = {
    {"front_end_settings_are_the_opens", test_front_end_settings_are_the_opens},
    {"read_buffer_failure_fails_start", test_read_buffer_failure_fails_start},
    {"connected_silent_server_is_ready", test_connected_silent_server_is_ready},
    {"gain_send_replaced_before_commit", test_gain_send_replaced_before_commit},
    {"concurrent_hook_replacement", test_concurrent_hook_replacement},
    {"header_has_no_gain_table", test_header_has_no_gain_table},
    {"header_fragmented_across_timeouts", test_header_fragmented_across_timeouts},
    {"open_failure_latch", test_open_failure_latch},
    {"socket_failure_after_cancel", test_socket_failure_after_cancel_in_its_child},
    {
        "initial_open_succeeds_and_cancelled_initial_open_stops",
        test_initial_open_succeeds_and_cancelled_initial_open_stops,
    },
    {"stop_before_successful_connect", test_stop_before_successful_connect},
    {"stop_during_silent_header", test_stop_during_silent_header},
    {"setting_change_while_disconnected_fails", test_setting_change_while_disconnected_fails},
    {"latest_effective_settings_replayed", test_latest_effective_settings_replayed},
    {"reconnect_looks_the_host_up_again", test_reconnect_looks_the_host_up_again},
    {"hops_write_every_setting", test_hops_write_every_setting},
    {"capture_records_automatic_gain", test_capture_records_automatic_gain},
    {"replay_failure_not_published", test_replay_failure_not_published},
    {"concurrent_partial_writes_never_interleave", test_concurrent_partial_writes_never_interleave},
    {"old_sender_does_not_touch_replacement", test_old_sender_does_not_touch_replacement},
    {"commands_raise_no_sigpipe", test_commands_raise_no_sigpipe},
    {"stop_during_replay", test_stop_during_replay},
    {"stop_during_backpressured_send", test_stop_during_backpressured_send},
    {"stop_cancels_queued_handoff", test_stop_cancels_queued_handoff},
    {"lost_connection_bytes_never_reach_ring", test_lost_connection_bytes_never_reach_ring},
    {"discard_release_keeps_pair_alignment", test_discard_release_keeps_pair_alignment},
    {"retune_keeps_pair_alignment", test_retune_keeps_pair_alignment},
    {"stream_retune_keeps_pair_alignment", test_stream_retune_keeps_pair_alignment},
    {
        "nearest_manual_gain_sends_agc_off_and_survives_reconnect",
        test_nearest_manual_gain_sends_agc_off_and_survives_reconnect,
    },
    {"testmode_wins_over_gain_over_tcp", test_testmode_wins_over_gain_over_tcp},
    {"each_gain_command_failure_propagates", test_each_gain_command_failure_propagates},
    {"level_digital_agc_follows_commands", test_level_digital_agc_follows_commands},
    {"level_digital_agc_under_testmode", test_level_digital_agc_under_testmode},
    {"level_digital_agc_retired_sender", test_level_digital_agc_retired_sender},
    {"level_digital_agc_replay_snapshot", test_level_digital_agc_replay_snapshot},
    {"partial_gain_unit_reasserted_on_reconnect", test_partial_gain_unit_reasserted_on_reconnect},
    {"tcp_gain_snapped_r820t", test_tcp_gain_snapped_r820t},
    {"tcp_gain_raw_fallback", test_tcp_gain_raw_fallback},
    {"tcp_gain_auto_manual_transitions", test_tcp_gain_auto_manual_transitions},
    {"tcp_gain_failed_send_keeps_record", test_tcp_gain_failed_send_keeps_record},
    {"tcp_gain_stale_connection_records_nothing", test_tcp_gain_stale_connection_records_nothing},
    {"tcp_gain_reconnect_changed_tuner", test_tcp_gain_reconnect_changed_tuner},
    {"unavailable_server_command_applies", test_unavailable_server_command_applies},
    {"tcp_gain_stream_copy_follows_reconnect", test_tcp_gain_stream_copy_follows_reconnect},
    {"preconfig_backlog_discarded", test_preconfig_backlog_discarded},
    {"restart_without_capture_keeps_the_file", test_restart_without_capture_keeps_the_file},
    {"stop_with_handoff_queued_and_claimed", test_stop_with_handoff_queued_and_claimed},
    {"stop_waits_for_demod_block_before_retune", test_stop_waits_for_demod_block_before_retune},
    {"stop_leaves_no_deemph_scale", test_stop_leaves_no_deemph_scale},
    {"full_output_write_gives_up_on_stop", test_full_output_write_gives_up_on_stop},
    {"controller_create_failure_fails_start", test_controller_create_failure_fails_start},
    {"quit_during_outage_exits", test_quit_during_outage_exits},
    {"fp_mode_applied_on_stream_threads", test_fp_mode_applied_on_stream_threads},
};

} // namespace

/* With no argument every case runs, in order; with one, only the case of that name. Either way, when
 * commands_raise_no_sigpipe is among them, its child runs first (fork_sigpipe_child()). */
int
main(int argc, char** argv) {
    const char* only = (argc > 1) ? argv[1] : nullptr;
    if ((only == nullptr || strcmp(only, "socket_failure_after_cancel") == 0) && fork_descriptor_child() != 0) {
        /* The descriptor child: that case alone, before any thread, then out. */
        assert(dsd_socket_init() == 0);
        dsd_neo_config_init();
        test_socket_failure_after_cancel();
        dsd_socket_cleanup();
        return 0;
    }
    int sigpipe_child = 0;
    if (only == nullptr || strcmp(only, "commands_raise_no_sigpipe") == 0) {
        sigpipe_child = fork_sigpipe_child();
    }
    if (sigpipe_child != 0) {
        only = kSigpipeCase;
    }
    /* The child sets the default itself: it may have inherited SIGPIPE ignored. */
    (void)signal(SIGPIPE, sigpipe_child != 0 ? SIG_DFL : SIG_IGN);
    assert(dsd_socket_init() == 0);
    assert(dsd_test_setenv("DSD_NEO_TCP_RCVTIMEO", "200", 1) == 0);
    assert(dsd_test_setenv("DSD_NEO_TCP_MAX_TIMEOUTS", "2", 1) == 0);
    assert(dsd_test_setenv("DSD_NEO_TCP_PREBUF_MS", "5", 1) == 0);
    /* The digital AGC under automatic gain, as configured by default, whatever the caller exported: the replayed
       register expectations (0x25) and the digital AGC flag cases assume it. */
    assert(dsd_test_setenv("DSD_NEO_RTL_AGC", "1", 1) == 0);
    dsd_neo_config_init();
    server_start();

    int ran = 0;
    for (const named_test& t : kTests) {
        if (only != nullptr && strcmp(only, t.name) != 0) {
            continue;
        }
        DSD_FPRINTF(stderr, "-- %s\n", t.name);
        t.run();
        ran++;
    }
    assert(ran > 0);

    server_shutdown();
    dsd_socket_cleanup();
    DSD_FPRINTF(stderr, "IO_RTL_TCP_RECONNECT: OK\n");
    return 0;
}

// NOLINTEND(cert-dcl03-c,misc-static-assert)
