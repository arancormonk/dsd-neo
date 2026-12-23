// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #1093: what a frontend sees, and can ask for, while -r plays its files. Each publication is read as the
   frontends read it, through the shared call view, with the number of frames played so far. */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <fcntl.h>
#include <unistd.h>
#endif
#include "core/file/mbe_file_internal.h"
#include "core/file/mbe_playlist_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "test_support.h"

#define K_AMBE_FRAME  "3ABF032D9ADEE4CB50"
#define K_P25P1_FRAME "000000000000000000000000000000000000"
#define K_START_NS    (1800000000ULL * 1000000000ULL)
#define K_FRAME_NS    20000000ULL

enum { MAX_SEEN = 512, MAX_FILES = 12 };

/* One publication, as a frontend reads it. */
typedef struct {
    int frames; /* played when it went out */
    int state;  /* the slot line's DSD_APP_CALL_LINE_* */
    uint64_t tg;
    uint64_t src;
    int kid; /* the shown key ID, -1 for none */
    char name[64];
    char src_label[64];
    int identityless;
} seen;

static seen g_seen[MAX_SEEN];
static int g_seen_n;
static int g_pumps;           /* control pump calls */
static int g_command_at;      /* the pump call whose command publishes on its own; 0: none */
static int g_stop_at;         /* the pump call that raises Stop; 0: none */
static int g_attach_at;       /* the pump call in which a frontend attaches; 0: none */
static int g_stop_in_sleep;   /* the sleep that raises Stop; 0: none */
static int g_sleeps;          /* the pacer's sleeps */
static int g_sleep_short;     /* a sleep wakes after 1 ms, as an interrupted one can */
static uint64_t g_slept_max;  /* the longest */
static uint64_t g_now_ns;     /* the playlist's clock */
static uint64_t g_frame_ns;   /* what a played frame itself takes */
static int g_blocks;          /* blocks of audio written out */
static int g_unwritten;       /* pump calls before which no audio was written since the one before */
static int g_blocks_at_first; /* those written when the first frame had played */

static int g_stop_in_audio; /* the first audio written raises Stop */

/* The run's audio, on the UDP output (no socket behind it). */
static void
on_udp_audio(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)nsam;
    (void)data;
    g_blocks++;
    if (g_stop_in_audio) {
        dsd_exitflag_store(1);
    }
}

static int
expect_ll(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_true(const char* tag, int condition) {
    return expect_ll(tag, condition != 0, 1);
}

static int
expect_text(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got \"%s\" want \"%s\"\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
advance(uint64_t ns) {
    g_now_ns += ns;
    dsd_decode_clock_test_set_ns(g_now_ns);
}

static uint64_t
test_now_ns(void) {
    return g_now_ns;
}

/* A sound device that buffers 125 ms: it takes the frames from g_heard_from on, each write waiting only for room. */
static int g_device_drops;         /* it takes frames at once and plays none, as Android's does while it reopens */
static int g_heard_from;           /* the first pump call whose frame is heard; 0: none is */
static uint64_t g_device_frames;   /* what it has been given */
static uint64_t g_device_empty_ns; /* when it runs dry */
static uint64_t g_device_cushion;  /* the most it has held */

static uint64_t
test_device_frames(void) {
    return g_device_frames;
}

static void
device_take_frame(void) {
    if (g_device_empty_ns < g_now_ns) {
        g_device_empty_ns = g_now_ns;
    }
    g_device_empty_ns += K_FRAME_NS;
    if (g_device_empty_ns - g_now_ns > 125000000U) {
        advance(g_device_empty_ns - g_now_ns - 125000000U);
    }
    if (g_device_empty_ns - g_now_ns > g_device_cushion) {
        g_device_cushion = g_device_empty_ns - g_now_ns;
    }
    g_device_frames += 160U;
}

static void
test_sleep_ns(uint64_t ns) {
    g_sleeps++;
    if (ns > g_slept_max) {
        g_slept_max = ns;
    }
    if (g_stop_in_sleep != 0 && g_sleeps == g_stop_in_sleep) {
        dsd_exitflag_store(1);
    }
    advance(g_sleep_short ? 1000000U : ns);
}

static void
on_publish(const dsd_state* state) {
    if (g_seen_n >= MAX_SEEN) {
        return;
    }
    dsd_app_slot_call line;
    dsd_app_slot_call_view(state, 0U, dsd_decode_now_mono_s(), &line);
    seen* s = &g_seen[g_seen_n++];
    s->frames = g_pumps;
    s->state = line.state;
    s->tg = line.tg_id;
    s->src = line.src_id;
    s->kid = line.kid_known ? (int)line.shown_kid : -1;
    s->identityless = line.identityless;
    DSD_SNPRINTF(s->name, sizeof s->name, "%.63s", line.name);
    DSD_SNPRINTF(s->src_label, sizeof s->src_label, "%.63s", line.src_label);
}

static void
on_pump(dsd_opts* opts, dsd_state* state) {
    static int blocks_before;
    if (g_pumps++ == 0) {
        g_blocks_at_first = g_blocks;
        blocks_before = 0;
    }
    g_unwritten += g_blocks == blocks_before;
    blocks_before = g_blocks;
    advance(g_frame_ns);
    if (g_device_drops) {
        g_device_frames += 160U;
    } else if (g_heard_from != 0 && g_pumps >= g_heard_from) {
        device_take_frame();
    }
    if (g_pumps == g_attach_at) {
        dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish});
    }
    if (g_pumps == g_command_at) {
        dsd_telemetry_publish_both_and_redraw(opts, state);
    }
    if (g_pumps == g_stop_at) {
        dsd_exitflag_store(1);
    }
}

/* A playback run on its own folder. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    short* own_buf;
    short* own_buf_p;
    char dir[DSD_TEST_PATH_MAX];
    char path[MAX_FILES][DSD_TEST_PATH_MAX * 2];
    int files;
} rig;

/* Opens @p r; a rig that cannot be set up ends the test, which has nothing to run on. */
static void
rig_open(rig* r) {
    static short out_buf[100 + (160 * 512)];
    DSD_MEMSET(r, 0, sizeof *r);
    DSD_MEMSET(g_seen, 0, sizeof g_seen);
    g_seen_n = g_pumps = g_command_at = g_stop_at = g_attach_at = g_stop_in_sleep = g_sleeps = g_sleep_short =
        g_blocks = 0;
    g_blocks_at_first = g_unwritten = 0;
    g_slept_max = 0U;
    g_heard_from = g_device_drops = 0;
    g_device_empty_ns = g_device_cushion = g_device_frames = 0U;
    g_now_ns = K_START_NS;
    g_frame_ns = K_FRAME_NS;
    dsd_exitflag_store(0);
    r->opts = (dsd_opts*)calloc(1, sizeof(*r->opts));
    r->state = (dsd_state*)calloc(1, sizeof(*r->state));
    if (r->opts == NULL || r->state == NULL || dsd_test_mkdtemp(r->dir, sizeof r->dir, "dsdneo_mbe_playlist") == NULL) {
        DSD_FPRINTF(stderr, "the playback rig could not be set up\n");
        exit(1);
    }
    dsd_decode_clock_use_test(g_now_ns);
    initOpts(r->opts);
    initState(r->state);
    InitAllFecFunction();
    r->opts->playfiles = 1;
    r->opts->audio_out = 0;
    r->opts->audio_out_type = 9; /* -o null: unpaced, unless a test says otherwise */
    r->own_buf = r->state->audio_out_buf;
    r->own_buf_p = r->state->audio_out_buf_p;
    r->state->audio_out_buf = out_buf;
    r->state->audio_out_buf_p = out_buf + 100;
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish});
    dsd_runtime_set_control_pump(on_pump);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = on_udp_audio});
    dsd_mbe_playlist_test_set_clock((dsd_mbe_playlist_test_clock){test_now_ns, test_sleep_ns, test_device_frames});
}

static void
rig_close(rig* r) {
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    dsd_runtime_set_control_pump(NULL);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_mbe_playlist_test_set_clock((dsd_mbe_playlist_test_clock){NULL, NULL, NULL});
    if (r->state != NULL) {
        r->state->audio_out_buf = r->own_buf;
        r->state->audio_out_buf_p = r->own_buf_p;
        freeState(r->state);
    }
    free(r->state);
    free(r->opts);
    for (int i = 0; i < r->files; i++) {
        (void)remove(r->path[i]);
    }
    (void)dsd_test_rmdir(r->dir);
    dsd_exitflag_store(0);
    dsd_decode_clock_use_system();
}

static int
add_file(rig* r, const char* leaf, const void* bytes, size_t len) {
    char* const path = r->path[r->files];
    if (r->files >= MAX_FILES || dsd_test_path_join(path, sizeof r->path[0], r->dir, leaf) != 0) {
        return 1;
    }
    FILE* f = dsd_fopen_private(path, "wb");
    if (f == NULL) {
        return 1;
    }
    r->files++;
    int rc = fwrite(bytes, 1U, len, f) != len;
    rc |= fclose(f) != 0;
    return rc;
}

/* An export in SDRTrunk's shape: @p head the record's members before "frames", @p n frames of @p hex, each with the
   members @p extra before it. */
static int
add_export(rig* r, const char* leaf, const char* head, const char* extra, const char* hex, int n) {
    static char json[262144];
    size_t at = 0U;
    at += (size_t)DSD_SNPRINTF(json, sizeof json, "{%s,\"frames\":[", head);
    for (int i = 0; i < n; i++) {
        at += (size_t)DSD_SNPRINTF(json + at, sizeof json - at, "%s{%s\"time\":%lld,\"hex\":\"%s\"}", i ? "," : "",
                                   extra, 1700000100000LL + 20LL * i, hex);
    }
    at += (size_t)DSD_SNPRINTF(json + at, sizeof json - at, "]}");
    return add_file(r, leaf, json, at);
}

#define K_DMR(FROM, TO, ENC)                                                                                           \
    "\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"" FROM "\",\"to\":\"" TO                    \
    "\",\"encrypted\":" ENC

/* A raw file of @p n records of @p record_len zero bytes behind @p cookie. */
static int
add_raw(rig* r, const char* leaf, const char* cookie, size_t record_len, int n) {
    unsigned char bytes[4 + 13 * 64] = {0};
    DSD_MEMCPY(bytes, cookie, 4U);
    return add_file(r, leaf, bytes, 4U + record_len * (size_t)n);
}

static int
play(rig* r) {
    char* argv[MAX_FILES + 1];
    argv[0] = "dsd-neo";
    for (int i = 0; i < r->files; i++) {
        argv[i + 1] = r->path[i];
    }
    r->state->optind = 1;
    return dsd_mbe_play_files(r->opts, r->state, r->files + 1, argv);
}

/* The publications that show an active call of @p tg from @p src. */
static int
count_active(uint64_t tg, uint64_t src) {
    int n = 0;
    for (int i = 0; i < g_seen_n; i++) {
        n += g_seen[i].state == DSD_APP_CALL_LINE_ACTIVE && g_seen[i].tg == tg && g_seen[i].src == src;
    }
    return n;
}

/* A file publishes with its first frame, then every 50 ms of its playing, then at its end; each names the call. */
static int
test_status_while_a_file_plays(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 10);
    rc |= expect_ll("live: plays", play(&r), 0);
    rc |= expect_ll("live: every frame takes commands", g_pumps, 10);
    /* Frames 1, 4, 7 and 10 at 20 ms a frame, then the end of the file. */
    static const int k_frames[] = {1, 4, 7, 10, 10};
    rc |= expect_ll("live: publications", g_seen_n, 5);
    for (int i = 0; i < 5 && i < g_seen_n; i++) {
        rc |= expect_ll("live: after frame", g_seen[i].frames, k_frames[i]);
    }
    rc |= expect_ll("live: each shows the active call", count_active(55U, 66U), g_seen_n);
    rig_close(&r);
    return rc;
}

/* The issue's file: encrypted under key 7, which is not held. */
static int
test_status_of_an_encrypted_file(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_export(&r, "a.mbe", K_DMR("66", "55", "true"), "\"encryption_key_id\":7,", K_AMBE_FRAME, 10);
    rc |= expect_ll("encrypted: plays", play(&r), 0);
    rc |= expect_true("encrypted: published", g_seen_n > 1);
    rc |= expect_ll("encrypted: each shows the active call", count_active(55U, 66U), g_seen_n);
    for (int i = 0; i < g_seen_n; i++) {
        rc |= expect_ll("encrypted: key ID shown", g_seen[i].kid, 7);
    }
    rig_close(&r);
    return rc;
}

/* The start alert on, and an export encrypted under a key that is not held: none of its frames is heard, so all the
   audio written is the alert's. */
static int
add_alerting_export(rig* r) {
    r->opts->audio_out_type = 8;
    r->opts->audio_out = 1;
    r->opts->call_alert = 1;
    r->opts->call_alert_events = DSD_CALL_ALERT_EVENT_VOICE_START;
    return add_export(r, "a.mbe", K_DMR("66", "55", "true"), "\"encryption_key_id\":7,", K_AMBE_FRAME, 10);
}

/* Imported names are in the first publication, and the start alert has sounded by then, not after the audio. */
static int
test_names_and_alert_come_first(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    dsd_tg_policy_entry row;
    rc |= dsd_tg_policy_make_exact_entry(55U, "A", "TALKGROUP A", DSD_TG_POLICY_SOURCE_IMPORTED, &row);
    rc |= dsd_tg_policy_append_exact(r.state, &row);
    rc |= add_alerting_export(&r);
    rc |= expect_ll("names: plays", play(&r), 0);
    for (int i = 0; i < g_seen_n; i++) {
        rc |= expect_text("names: talkgroup", g_seen[i].name, "TALKGROUP A");
    }
    rc |= expect_true("names: alert by the first frame", g_blocks_at_first > 0);
    rc |= expect_ll("names: one alert", g_blocks, g_blocks_at_first);
    rig_close(&r);
    return rc;
}

/* A Stop while the start alert sounds, before the first frame: the call nothing played of is not shown. */
static int
test_stop_in_the_start_alert(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_alerting_export(&r);
    g_stop_in_audio = 1;
    rc |= expect_ll("alert stop: no failure", play(&r), 0);
    g_stop_in_audio = 0;
    rc |= expect_true("alert stop: the alert sounded", g_blocks > 0);
    rc |= expect_ll("alert stop: no frame", g_pumps, 0);
    rc |= expect_ll("alert stop: nothing published", g_seen_n, 0);
    rig_close(&r);
    return rc;
}

/* Playback runs the same with no frontend: the alert still sounds first and once, and the row is staged with its
   parties before the first frame. */
static int
test_no_frontend(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    rc |= add_alerting_export(&r);
    rc |= expect_ll("headless: plays", play(&r), 0);
    rc |= expect_ll("headless: publishes nothing", g_seen_n, 0);
    rc |= expect_true("headless: alert by the first frame", g_blocks_at_first > 0);
    rc |= expect_ll("headless: one alert", g_blocks, g_blocks_at_first);
    rig_close(&r);
    return rc;
}

/* A DMR recording that names no party shows as an active call while its voice plays, and is gone once the next file
   starts. */
static int
test_partyless_dmr_shows(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_export(&r, "a.mbe", "\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"encrypted\":false", "",
                     K_AMBE_FRAME, 10);
    rc |= add_raw(&r, "b.amb", ".amb", 8U, 5);
    rc |= expect_ll("partyless: plays", play(&r), 0);
    int shown = 0;
    int after = 0;
    for (int i = 0; i < g_seen_n; i++) {
        const int active = g_seen[i].state == DSD_APP_CALL_LINE_ACTIVE;
        shown += g_seen[i].frames <= 10 && active && g_seen[i].identityless;
        after += g_seen[i].frames > 10 && active;
    }
    rc |= expect_ll("partyless: shown throughout", shown, 5);
    rc |= expect_ll("partyless: not after its file", after, 0);
    rig_close(&r);
    return rc;
}

/* A call the receive filter withholds is in no publication, a command's own included, though each of two calls of a
   file outside SDRTrunk's shape opens an epoch of its own. */
static int
test_filtered_call_is_never_published(void) {
    static const char k_two[] =
        "[{" K_DMR("66", "55", "false") ",\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"},{\"hex\":\"" K_AMBE_FRAME
                                        "\"}]},{" K_DMR("77", "56", "false") ",\"frames\":[{\"hex\":\"" K_AMBE_FRAME
                                                                             "\"},{\"hex\":\"" K_AMBE_FRAME "\"}]}]";
    int rc = 0;
    for (int command_at = 1; command_at <= 4; command_at++) {
        for (int filtered = 0; filtered <= 1; filtered++) {
            rig r;
            rig_open(&r);
            g_command_at = command_at;
            if (filtered) {
                rc |= expect_ll("filtered: filter set",
                                dsd_receive_edit_parse(&r.opts->receive, DSD_RECEIVE_DCC, 1, "5", "", "", NULL, 0), 0);
            }
            rc |= add_file(&r, "two.mbe", k_two, strlen(k_two));
            rc |= expect_ll("filtered: plays", play(&r), 0);
            rc |= expect_ll("filtered: frames", g_pumps, 4);
            rc |= expect_true("filtered: published", g_seen_n >= 3);
            const int named = count_active(55U, 66U) + count_active(56U, 77U);
            rc |= expect_ll("filtered: calls shown", named, filtered ? 0 : g_seen_n);
            for (int i = 0; filtered && i < g_seen_n; i++) {
                rc |= expect_ll("filtered: no target", (long long)g_seen[i].tg, 0);
                rc |= expect_ll("filtered: no source", (long long)g_seen[i].src, 0);
            }
            rig_close(&r);
        }
    }
    return rc;
}

/* A frontend that attaches in the pump is shown the call judged, its own first publication included. */
static int
test_filtered_call_and_a_late_frontend(void) {
    static const char k_one[] = "[{" K_DMR("66", "55", "false") ",\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"}]}]";
    rig r;
    int rc = 0;
    rig_open(&r);
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){0});
    g_attach_at = 1;
    rc |= expect_ll("late frontend: filter set",
                    dsd_receive_edit_parse(&r.opts->receive, DSD_RECEIVE_DCC, 1, "5", "", "", NULL, 0), 0);
    rc |= add_file(&r, "one.mbe", k_one, strlen(k_one));
    rc |= expect_ll("late frontend: plays", play(&r), 0);
    rc |= expect_ll("late frontend: published", g_seen_n, 1);
    rc |= expect_ll("late frontend: no call shown", count_active(55U, 66U), 0);
    rig_close(&r);
    return rc;
}

#define K_PLAYED "{" K_DMR("66", "55", "false") ",\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"}]}"

/* A file not in SDRTrunk's shape publishes nothing at its end: what follows its last frame may be a record of which
   nothing plays, and that one is never shown as the call being heard, whether it names another talkgroup, a radio the
   played one left out, or holds nothing but malformed frames. */
static int
test_unplayed_trailing_record_is_not_shown(void) {
    static const struct {
        const char* tag;
        const char* json;
        uint64_t src; /* the played record's */
    } k_cases[] = {
        {"another call", "[" K_PLAYED ",{" K_DMR("77", "56", "false") ",\"frames\":[]}]", 66U},
        {"another radio", "[" K_PLAYED ",{\"protocol\":\"DMR\",\"from\":\"77\",\"frames\":[]}]", 66U},
        {"a radio where none was named",
         "[{\"protocol\":\"DMR\",\"to\":\"55\",\"frames\":[{\"hex\":\"" K_AMBE_FRAME
         "\"}]},{\"protocol\":\"DMR\",\"from\":\"77\",\"frames\":[]}]",
         0U},
        {"malformed", "[" K_PLAYED ",{" K_DMR("77", "56", "false") ",\"frames\":[{\"hex\":\"00zz\"}]}]", 66U},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        rig r;
        rig_open(&r);
        rc |= add_file(&r, "tail.mbe", k_cases[i].json, strlen(k_cases[i].json));
        rc |= expect_ll(k_cases[i].tag, play(&r), 0);
        rc |= expect_ll(k_cases[i].tag, g_pumps, 1);
        rc |= expect_ll(k_cases[i].tag, g_seen_n, 1);
        rc |= expect_ll(k_cases[i].tag, (long long)g_seen[0].tg, 55);
        rc |= expect_ll(k_cases[i].tag, (long long)g_seen[0].src, (long long)k_cases[i].src);
        rig_close(&r);
    }
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE
static const dsd_opts* g_fault_opts; /* the run whose file's reads fail once its first frame has played */

/* The run's file turned into a folder behind its stream, whose next read then fails. */
static void
on_pump_break_file(dsd_opts* opts, dsd_state* state) {
    (void)state;
    if (g_pumps++ == 0) {
        const int folder = open("/", O_RDONLY);
        if (folder >= 0) {
            (void)dup2(folder, dsd_fileno(opts->mbe_in_f));
            (void)close(folder);
        }
    }
}

/* A Stop while the end of the file is published. */
static void
on_publish_stop_at_the_error(const dsd_state* state) {
    (void)state;
    if (g_fault_opts->mbe_in_f != NULL && ferror(g_fault_opts->mbe_in_f)) {
        dsd_exitflag_store(1);
    }
}

/* A raw file whose read failed counts as failed, though Stop comes as its end is published. */
static int
test_read_error_is_not_excused_by_a_later_stop(void) {
    static unsigned char bytes[4 + 8 * 8192]; /* more than a stream buffers, so a read follows the first frame */
    rig r;
    int rc = 0;
    rig_open(&r);
    DSD_MEMCPY(bytes, ".amb", 4U);
    rc |= add_file(&r, "a.amb", bytes, sizeof bytes);
    g_fault_opts = r.opts;
    dsd_runtime_set_control_pump(on_pump_break_file);
    dsd_telemetry_hooks_set((dsd_telemetry_hooks){.publish_snapshot = on_publish_stop_at_the_error});
    rc |= expect_ll("read error: the file failed", play(&r), 1);
    rc |= expect_true("read error: part of it played", g_pumps > 0 && g_pumps < 8192);
    rc |= expect_ll("read error: stopped at its end", dsd_exitflag_load(), 1);
    g_fault_opts = NULL;
    rig_close(&r);
    return rc;
}
#endif

/* A malformed frame plays nothing: it publishes nothing and takes no command. */
static int
test_malformed_frames_do_not_tick(void) {
    static const char k_json[] = "{" K_DMR("66", "55", "false") ",\"frames\":[{\"hex\":\"00\"},{\"hex\":\"" K_AMBE_FRAME
                                                                "\"},{\"hex\":\"00\"},{\"hex\":\"00\"}]}";
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_file(&r, "bad.mbe", k_json, strlen(k_json));
    rc |= expect_ll("malformed: plays", play(&r), 0);
    rc |= expect_ll("malformed: one frame", g_pumps, 1);
    rc |= expect_ll("malformed: its publication and the end's", g_seen_n, 2);
    rig_close(&r);
    return rc;
}

/* Each raw format publishes with its first frame and at its end, shows no call (the file before it included), and a
   refused file between two publishes nothing. */
static int
test_raw_files(void) {
    static const struct {
        const char* leaf;
        const char* cookie;
        size_t record_len;
    } k_raw[] = {{"r.amb", ".amb", 8U}, {"r.dmb", ".dmb", 8U}, {"r.imb", ".imb", 12U}, {"r.imc", ".imc", 13U}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_raw / sizeof k_raw[0]; i++) {
        rig r;
        rig_open(&r);
        rc |= add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 2);
        rc |= add_file(&r, "refused.amb", "junkjunk", 8U);
        rc |= add_raw(&r, k_raw[i].leaf, k_raw[i].cookie, k_raw[i].record_len, 4);
        rc |= expect_ll(k_raw[i].leaf, play(&r), 1);
        rc |= expect_ll(k_raw[i].leaf, g_pumps, 6);
        /* The export's first frame and end; the raw file's first frame, its fourth and its end. */
        static const int k_frames[] = {1, 2, 3, 6, 6};
        rc |= expect_ll(k_raw[i].leaf, g_seen_n, 5);
        for (int s = 0; s < 5 && s < g_seen_n; s++) {
            rc |= expect_ll(k_raw[i].leaf, g_seen[s].frames, k_frames[s]);
            rc |= expect_ll(k_raw[i].leaf, g_seen[s].state == DSD_APP_CALL_LINE_ACTIVE, s < 2);
        }
        rig_close(&r);
    }
    return rc;
}

/* A Stop a command raises ends either reader's file after the frame it came with. */
static int
test_stop_ends_the_file(void) {
    int rc = 0;
    for (int raw = 0; raw <= 1; raw++) {
        rig r;
        rig_open(&r);
        g_stop_at = 3;
        rc |= raw ? add_raw(&r, "a.amb", ".amb", 8U, 10)
                  : add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 10);
        rc |= add_raw(&r, "b.amb", ".amb", 8U, 10);
        rc |= expect_ll("stop: no failure", play(&r), 0);
        rc |= expect_ll("stop: frames", g_pumps, 3);
        rig_close(&r);
    }
    return rc;
}

/* Only a playback run takes commands here, and a reader called directly neither publishes nor takes any. */
static int
test_who_takes_commands(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    r.opts->playfiles = 0;
    rc |= add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 4);
    rc |= expect_ll("commands: plays", play(&r), 0);
    rc |= expect_ll("commands: none outside a playback run", g_pumps, 0);
    rc |= expect_ll("commands: still published", g_seen_n, 2);

    r.opts->playfiles = 1;
    g_seen_n = 0;
    r.opts->mbe_in_f = dsd_fopen_existing_regular_file(r.path[0], "rb");
    rc |= expect_true("commands: direct file opened", r.opts->mbe_in_f != NULL);
    if (r.opts->mbe_in_f != NULL) {
        read_sdrtrunk_json_format(r.opts, r.state);
        (void)fclose(r.opts->mbe_in_f);
        r.opts->mbe_in_f = NULL;
    }
    rc |= expect_ll("commands: none for a direct read", g_pumps, 0);
    rc |= expect_ll("commands: nothing published by a direct read", g_seen_n, 0);
    rig_close(&r);
    return rc;
}

static int
test_publish_due(void) {
    dsd_mbe_playlist list = {0};
    int rc = expect_ll("due: at once, the clock at 0", dsd_mbe_playlist_publish_due(&list, 0U), 1);
    list.published = 1U;
    list.published_ms = 0U;
    rc |= expect_ll("due: not at 0 ms", dsd_mbe_playlist_publish_due(&list, 0U), 0);
    rc |= expect_ll("due: not at 49 ms", dsd_mbe_playlist_publish_due(&list, 49U), 0);
    rc |= expect_ll("due: at 50 ms", dsd_mbe_playlist_publish_due(&list, 50U), 1);
    dsd_mbe_playlist_begin_file(&list);
    rc |= expect_ll("due: at a new file", dsd_mbe_playlist_publish_due(&list, 1U), 1);
    return rc;
}

/* The pacer's clock: 75 ms ahead at most, however the frames are spread over files, and never a debt after a stall. */
static int
test_pace_arithmetic(void) {
    dsd_mbe_playlist list = {0};
    uint64_t now = 5000U;
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        dsd_mbe_playlist_pace_add(&list, now, 0);
        dsd_mbe_playlist_begin_file(&list);
        rc |= expect_ll("pace: the lead is free", (long long)dsd_mbe_playlist_pace_wait_ns(&list, now, 0), 0);
    }
    dsd_mbe_playlist_pace_add(&list, now, 0);
    rc |= expect_ll("pace: the fourth frame waits", (long long)dsd_mbe_playlist_pace_wait_ns(&list, now, 0), 5000000);
    rc |= expect_ll("pace: no wait once it has passed",
                    (long long)dsd_mbe_playlist_pace_wait_ns(&list, now + 5000000U, 0), 0);
    now += 10000000000ULL;
    dsd_mbe_playlist_pace_add(&list, now, 0);
    rc |= expect_ll("pace: a stall is not caught up", (long long)(list.pace_due_ns - now), (long long)K_FRAME_NS);
    return rc;
}

/* Two hours heard on a device whose clock runs 0.02 % fast leave no debt that the first frame not heard would wait out,
   and no heard frame on it ever waits. */
static int
test_pace_keeps_no_debt_of_a_fast_device(void) {
    dsd_mbe_playlist list = {0};
    const uint64_t start = 1000000000U;
    int waits = 0;
    uint64_t now = start;
    for (uint64_t i = 0; i < 360000U; i++) {
        /* Each write returns once the device has room: 125 ms before its frame plays. */
        now = start + i * 19996000U;
        dsd_mbe_playlist_pace_add(&list, now, 1);
        waits += dsd_mbe_playlist_pace_wait_ns(&list, now, 1) != 0U;
    }
    int rc = expect_ll("drift: no heard frame waits", waits, 0);
    dsd_mbe_playlist_pace_add(&list, now, 0);
    rc |= expect_ll("drift: nor the first that is not", (long long)dsd_mbe_playlist_pace_wait_ns(&list, now, 0), 0);
    return rc;
}

/* A sound device's playlist takes its real length when no frame is written to it, over either reader and any number of
   files, and so does one muted on stdout or a socket; those unmuted, -o null, and a build with no device play as fast as
   they decode. */
static int
test_unheard_frames_take_their_time(void) {
    const int has_device = strcmp(dsd_audio_backend_name(), "null") != 0;

    static const struct {
        int type;
        int on;
        int paced;
    } k_outputs[] = {{0, 0, 1}, {0, 1, 1}, {1, 0, 2}, {1, 1, 0}, {8, 0, 2}, {8, 1, 0}, {9, 0, 0}};

    int rc = 0;
    for (size_t t = 0; t < sizeof k_outputs / sizeof k_outputs[0]; t++) {
        for (int raw = 0; raw <= 1; raw++) {
            rig r;
            rig_open(&r);
            r.opts->audio_out_type = k_outputs[t].type;
            r.opts->audio_out = k_outputs[t].on;
            g_frame_ns = 0U;
            for (int f = 0; f < 10; f++) {
                char leaf[32];
                DSD_SNPRINTF(leaf, sizeof leaf, "%d.%s", f, raw ? "amb" : "mbe");
                rc |=
                    raw ? add_raw(&r, leaf, ".amb", 8U, 5)
                        : add_export(&r, leaf, K_DMR("66", "55", "true"), "\"encryption_key_id\":7,", K_AMBE_FRAME, 5);
            }
            rc |= expect_ll("paced: plays", play(&r), 0);
            rc |= expect_ll("paced: frames", g_pumps, 50);
            const uint64_t took_ms = (g_now_ns - K_START_NS) / 1000000U;
            if (k_outputs[t].paced == 2 || (k_outputs[t].paced == 1 && has_device)) {
                rc |= expect_true("paced: 1 s of frames less the lead", took_ms == 925U);
                rc |= expect_true("paced: no sleep past a frame", g_slept_max <= K_FRAME_NS);
            } else {
                rc |= expect_ll("paced: not on this output", (long long)took_ms, 0);
            }
            rig_close(&r);
        }
    }
    return rc;
}

/* A Stop during a wait, here one of several short sleeps, ends it: no further sleep, no further frame. */
static int
test_stop_during_a_wait(void) {
    if (strcmp(dsd_audio_backend_name(), "null") == 0) {
        return 0;
    }
    int rc = 0;
    for (int raw = 0; raw <= 1; raw++) {
        rig r;
        rig_open(&r);
        r.opts->audio_out_type = 0;
        g_frame_ns = 0U;
        g_sleep_short = 1;
        g_stop_in_sleep = 3;
        rc |= raw ? add_raw(&r, "a.amb", ".amb", 8U, 40)
                  : add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 40);
        rc |= expect_ll("wait: no failure", play(&r), 0);
        rc |= expect_ll("wait: no sleep after it", g_sleeps, 3);
        rc |= expect_ll("wait: no frame after it", g_pumps, 4);
        rig_close(&r);
    }
    return rc;
}

/* What is heard is paced by the device alone: no frame it takes waits, so a file played after a silent one fills the
   device's buffer again as a file played alone does, and the list stays within 200 ms of real time. */
static int
test_device_paces_what_is_heard(void) {
    if (strcmp(dsd_audio_backend_name(), "null") == 0) {
        return 0;
    }
    int rc = 0;
    for (int silent = 0; silent <= 50; silent += 50) {
        rig r;
        rig_open(&r);
        r.opts->audio_out_type = 0;
        g_frame_ns = 0U;
        g_heard_from = silent + 1;
        if (silent > 0) {
            rc |= add_export(&r, "silent.mbe", K_DMR("66", "55", "true"), "\"encryption_key_id\":7,", K_AMBE_FRAME,
                             silent);
        }
        rc |= add_export(&r, "heard.mbe", K_DMR("77", "56", "false"), "", K_AMBE_FRAME, 50);
        rc |= expect_ll("device: plays", play(&r), 0);
        /* The silent second less its lead, slept a frame at a time; none for the frames heard. */
        rc |= expect_ll("device: only silent frames wait", g_sleeps, silent > 0 ? 47 : 0);
        rc |= expect_ll("device: its buffer fills", (long long)g_device_cushion, 125000000);
        const long long ahead_ms = (long long)(silent + 50) * 20 - (long long)((g_now_ns - K_START_NS) / 1000000U);
        rc |= expect_true("device: at most 200 ms ahead", ahead_ms > 0 && ahead_ms <= 200);
        rig_close(&r);
    }
    return rc;
}

/* A device that takes what it is given and drops it does not let the list race: it stays 500 ms ahead at most. */
static int
test_dropping_device_keeps_the_pace(void) {
    if (strcmp(dsd_audio_backend_name(), "null") == 0) {
        return 0;
    }
    rig r;
    int rc = 0;
    rig_open(&r);
    r.opts->audio_out_type = 0;
    g_frame_ns = 0U;
    g_device_drops = 1;
    rc |= add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 100);
    rc |= expect_ll("dropping: plays", play(&r), 0);
    const long long took_ms = (long long)((g_now_ns - K_START_NS) / 1000000U);
    rc |= expect_true("dropping: 2 s of frames less half a second", took_ms >= 1490 && took_ms <= 1500);
    rig_close(&r);
    return rc;
}

/* Each frame that is heard has been written by the time the playlist looks, which is how it tells one that is not. */
static int
test_heard_frames_are_written_one_by_one(void) {
    static const char* const k_protocols[] = {"DMR", "APCO25-PHASE2", "NXDN"};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_protocols / sizeof k_protocols[0]; i++) {
        char head[160];
        rig r;
        rig_open(&r);
        r.opts->audio_out_type = 8;
        r.opts->audio_out = 1;
        DSD_SNPRINTF(head, sizeof head,
                     "\"protocol\":\"%s\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
                     "\"encrypted\":false",
                     k_protocols[i]);
        rc |= add_export(&r, "a.mbe", head, "", K_AMBE_FRAME, 30);
        rc |= expect_ll(k_protocols[i], play(&r), 0);
        rc |= expect_ll(k_protocols[i], g_pumps, 30);
        rc |= expect_ll(k_protocols[i], g_unwritten, 0);
        rig_close(&r);
    }
    return rc;
}

/* P25 Phase 1, whose frames go through the IMBE decoder, publishes as DMR does. */
static int
test_p25_file(void) {
    rig r;
    int rc = 0;
    rig_open(&r);
    rc |= add_export(&r, "a.mbe",
                     "\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\","
                     "\"to\":\"55\",\"encrypted\":false",
                     "", K_P25P1_FRAME, 4);
    rc |= expect_ll("p25: plays", play(&r), 0);
    rc |= expect_ll("p25: published", g_seen_n, 3);
    rc |= expect_ll("p25: each shows the call", count_active(55U, 66U), 3);
    rig_close(&r);
    return rc;
}

/* The frontends' own queue, pumped by both readers: a mute sent before a file is in force once its first frame has
   played, and a command that would change what the reader decodes changes nothing and says so. */
static int
test_real_command_queue(void) {
    int rc = 0;
    for (int raw = 0; raw <= 1; raw++) {
        rig r;
        rig_open(&r);
        r.opts->audio_out_type = 8;
        r.opts->audio_out = 1;
        const int trunking = r.opts->trunk_enable;
        dsd_app_frontend_runtime_start(r.opts, r.state);
        (void)dsd_app_command_submit(DSD_APP_CMD_TOGGLE_MUTE, NULL, 0);
        (void)dsd_app_command_submit(DSD_APP_CMD_TRUNK_TOGGLE, NULL, 0);
        rc |= raw ? add_raw(&r, "a.amb", ".amb", 8U, 2)
                  : add_export(&r, "a.mbe", K_DMR("66", "55", "false"), "", K_AMBE_FRAME, 2);
        rc |= expect_ll("queue: plays", play(&r), 0);
        rc |= expect_ll("queue: muted", r.opts->audio_out, 0);
        rc |= expect_ll("queue: trunking left alone", r.opts->trunk_enable, trunking);
        rc |= expect_text("queue: the refusal is said", r.state->ui_msg, "Not available while files play");
        dsd_app_frontend_runtime_stop();
        rig_close(&r);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_status_while_a_file_plays();
    rc |= test_status_of_an_encrypted_file();
    rc |= test_names_and_alert_come_first();
    rc |= test_stop_in_the_start_alert();
    rc |= test_no_frontend();
    rc |= test_partyless_dmr_shows();
    rc |= test_filtered_call_is_never_published();
    rc |= test_filtered_call_and_a_late_frontend();
    rc |= test_unplayed_trailing_record_is_not_shown();
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= test_read_error_is_not_excused_by_a_later_stop();
#endif
    rc |= test_malformed_frames_do_not_tick();
    rc |= test_raw_files();
    rc |= test_stop_ends_the_file();
    rc |= test_who_takes_commands();
    rc |= test_publish_due();
    rc |= test_pace_arithmetic();
    rc |= test_unheard_frames_take_their_time();
    rc |= test_stop_during_a_wait();
    rc |= test_device_paces_what_is_heard();
    rc |= test_dropping_device_keeps_the_pace();
    rc |= test_pace_keeps_no_debt_of_a_fast_device();
    rc |= test_heard_frames_are_written_one_by_one();
    rc |= test_p25_file();
    rc |= test_real_command_queue();
    return rc;
}
