// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * openAudioInput() is the one place a Pulse input stream opens: at startup, on a config switch to another device, when
 * a playback stops or a file runs out. Every open that succeeds is a new stream, so it moves
 * dsd_opts::pcm_input_generation, which the PCM noise squelch keys its references on (issue #628): it forgets what it
 * learned on the stream before, whichever path reopened it. An open that fails moves nothing.
 *
 * The device layer is replaced at link time with a recording backend.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/wav_replay_fit.h>
#include <errno.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "test_support.h"

/* Two device streams, handed out in turn, so a switch's order of open and close can be told apart. */
static uintptr_t g_streams[2];
static int g_open_count;
static int g_close_count;
static int g_fail_opens;
static int g_opened_rate;
static char g_device_log[128];
static char g_opened_device[DSD_AUDIO_DEVICE_NAME_MAX + 64];

static int
stream_index(const dsd_audio_stream* stream) {
    return stream == (const dsd_audio_stream*)&g_streams[1] ? 1 : 0;
}

static void
device_log(const char* what, int index) {
    const size_t used = strlen(g_device_log);
    DSD_SNPRINTF(g_device_log + used, sizeof g_device_log - used, "%s%s:%d", used ? " " : "", what, index);
}

// GNU ld --wrap requires these exact external symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
/* Opens of a file by its name (issue #947): libsndfile's, and the checked regular-file open's. */
SNDFILE* __real_sf_open(const char* path, int mode, SF_INFO* info);
SNDFILE* __wrap_sf_open(const char* path, int mode, SF_INFO* info);
FILE* __real_dsd_fopen_existing_regular_file(const char* path, const char* mode);
FILE* __wrap_dsd_fopen_existing_regular_file(const char* path, const char* mode);

static int g_sf_opens_by_name;
static int g_checked_opens_by_name;

SNDFILE*
__wrap_sf_open(const char* path, int mode, SF_INFO* info) {
    g_sf_opens_by_name++;
    return __real_sf_open(path, mode, info);
}

FILE*
__wrap_dsd_fopen_existing_regular_file(const char* path, const char* mode) {
    g_checked_opens_by_name++;
    return __real_dsd_fopen_existing_regular_file(path, mode);
}

/* Issue #947: a name the lookups report as a FIFO, whatever is there (g_fifo_name): what a FIFO replaced by another
   file between the lookup and the open looks like to the open. */
int __real_dsd_path_type_nofollow(const char* path, dsd_path_type* out_type);
int __wrap_dsd_path_type_nofollow(const char* path, dsd_path_type* out_type);
int __real_dsd_stat_path(const char* path, dsd_stat_t* st);
int __wrap_dsd_stat_path(const char* path, dsd_stat_t* st);

static const char* g_fifo_name;

int
__wrap_dsd_path_type_nofollow(const char* path, dsd_path_type* out_type) {
    if (g_fifo_name != NULL && path != NULL && out_type != NULL && strcmp(path, g_fifo_name) == 0) {
        *out_type = DSD_PATH_TYPE_OTHER;
        return 1;
    }
    return __real_dsd_path_type_nofollow(path, out_type);
}

int
__wrap_dsd_stat_path(const char* path, dsd_stat_t* st) {
    const int rc = __real_dsd_stat_path(path, st);
    if (rc == 0 && g_fifo_name != NULL && path != NULL && strcmp(path, g_fifo_name) == 0) {
        st->st_mode = (st->st_mode & ~(mode_t)S_IFMT) | S_IFIFO;
    }
    return rc;
}

/* Issue #947: a duplicate descriptor that cannot be made (g_dup_fails: EMFILE, as when the process is out of them). */
int __real_dsd_dup(int oldfd);
int __wrap_dsd_dup(int oldfd);

static int g_dup_fails;

int
__wrap_dsd_dup(int oldfd) {
    if (g_dup_fails) {
        errno = EMFILE;
        return -1;
    }
    return __real_dsd_dup(oldfd);
}

/* A C library whose seek inside its read buffer moves only the buffer's cursor (BSD stdio's fast path): with
   g_buffered_seek_fast_path set, a seek back into data the stream read ahead leaves the descriptor where the read-ahead
   left it. glibc always moves the descriptor, so the case is played here. An unbuffered stream has read nothing ahead,
   and its seek moves the descriptor on every C library. */
int __real_dsd_fseek64(FILE* fp, int64_t offset, int whence);
int __wrap_dsd_fseek64(FILE* fp, int64_t offset, int whence);

static int g_buffered_seek_fast_path;

int
__wrap_dsd_fseek64(FILE* fp, int64_t offset, int whence) {
    if (!g_buffered_seek_fast_path || whence != SEEK_SET || fp == NULL) {
        return __real_dsd_fseek64(fp, offset, whence);
    }
    const int fd = fileno(fp);
    const off_t descriptor_at = lseek(fd, 0, SEEK_CUR);
    const off_t stream_at = ftello(fp);
    const int rc = __real_dsd_fseek64(fp, offset, whence);
    if (rc == 0 && descriptor_at > stream_at && offset < (int64_t)descriptor_at) {
        (void)lseek(fd, descriptor_at, SEEK_SET);
    }
    return rc;
}

dsd_audio_stream* __wrap_dsd_audio_open_input(const dsd_audio_params* params);
dsd_audio_stream* __wrap_dsd_audio_open_output(const dsd_audio_params* params);
void __wrap_dsd_audio_close(dsd_audio_stream* stream);

dsd_audio_stream*
__wrap_dsd_audio_open_input(const dsd_audio_params* params) {
    g_open_count++;
    if (g_fail_opens) {
        return NULL;
    }
    g_opened_rate = params ? params->sample_rate : 0;
    DSD_SNPRINTF(g_opened_device, sizeof g_opened_device, "%s", (params && params->device) ? params->device : "");
    const int index = g_open_count % 2;
    device_log("open", index);
    return (dsd_audio_stream*)&g_streams[index];
}

/* The device the last output open asked for (issue #947): the digital voice stream's, opened last. */
static char g_opened_output[DSD_AUDIO_DEVICE_NAME_MAX + 64];
static uintptr_t g_output_stream;

dsd_audio_stream*
__wrap_dsd_audio_open_output(const dsd_audio_params* params) {
    DSD_SNPRINTF(g_opened_output, sizeof g_opened_output, "%s", (params && params->device) ? params->device : "");
    return (dsd_audio_stream*)&g_output_stream;
}

void
__wrap_dsd_audio_close(dsd_audio_stream* stream) {
    if (stream == (dsd_audio_stream*)&g_output_stream) {
        return;
    }
    g_close_count++;
    device_log("close", stream_index(stream));
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

static int g_failures;
/* The last error message, as written. */
static char g_last_error[1024];

static void
note_error(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text) {
        DSD_SNPRINTF(g_last_error, sizeof g_last_error, "%s", text);
    }
}

static void
expect_int(const char* label, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got %lld want %lld\n", label, got, want);
        g_failures++;
    }
}

static void
write_wav(const char* path, int rate_hz) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = rate_hz;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* f = sf_open(path, SFM_WRITE, &info);
    short zeros[16] = {0};
    expect_int("wav fixture written", f != NULL && sf_write_short(f, zeros, 16) == 16, 1);
    if (f) {
        sf_close(f);
    }
}

static int
switch_to_pulse(dsd_opts* opts, dsd_state* state, const char* device) {
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = DSD_AUDIO_INPUT_PULSE;
    req.path = device;
    req.tcp_sockfd = DSD_INVALID_SOCKET;
    return dsd_audio_switch_input(opts, state, &req);
}

/*
 * Issue #634: an input switch to Pulse opens the new stream before it closes what ran, and one whose stream does not
 * open changes nothing. Leaving a WAV whose header set 96 kHz, Pulse runs at its own 48 kHz and the raw rate comes
 * back.
 */
static void
test_switches_to_pulse(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_test_temp_cwd cwd;
    expect_int("temp working directory", dsd_test_temp_cwd_enter(&cwd, "dsdneo_open_input_switch"), 0);
    write_wav("hi.wav", 96000);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "pulse");
    opts.pulse_digi_rate_in = 48000;
    opts.pulse_digi_in_channels = 1;
    opts.wav_sample_rate = 48000;
    opts.wav_decimator = 48000;
    opts.wav_interpolator = 1;
    opts.tcp_sockfd = DSD_INVALID_SOCKET;
    state.samplesPerSymbol = 10;
    state.symbolCenter = 4;

    dsd_audio_input_request wav;
    DSD_MEMSET(&wav, 0, sizeof wav);
    wav.kind = DSD_AUDIO_INPUT_PCM_FILE;
    wav.path = "hi.wav";
    wav.tcp_sockfd = DSD_INVALID_SOCKET;
    expect_int("to the 96 kHz wav", dsd_audio_switch_input(&opts, &state, &wav), DSD_AUDIO_INPUT_SWITCHED);
    expect_int("wav timing", state.samplesPerSymbol, 20);
    SNDFILE* const file = opts.audio_in_file;

    /* A device that does not open: the WAV plays on, the configured device stays. */
    DSD_SNPRINTF(opts.pa_input_idx, sizeof opts.pa_input_idx, "%s", "mic");
    g_fail_opens = 1;
    const uint32_t before = opts.pcm_input_generation;
    expect_int("a pulse device that does not open", switch_to_pulse(&opts, &state, "usb"), DSD_AUDIO_INPUT_KEPT);
    expect_int("the wav plays on", opts.audio_in_type == AUDIO_IN_WAV && opts.audio_in_file == file, 1);
    expect_int("the configured device stays", strcmp(opts.pa_input_idx, "mic") == 0, 1);
    expect_int("no new stream", opts.pcm_input_generation == before, 1);
    g_fail_opens = 0;

    /* The configured device: a new stream at Pulse's rate; the raw rate comes back for the next PCM input. */
    g_device_log[0] = '\0';
    expect_int("to the configured pulse device", switch_to_pulse(&opts, &state, NULL), DSD_AUDIO_INPUT_SWITCHED);
    expect_int("pulse type", opts.audio_in_type, AUDIO_IN_PULSE);
    expect_int("the wav closed", opts.audio_in_file == NULL && opts.audio_in_file_info == NULL, 1);
    expect_int("the configured device opened", strcmp(g_opened_device, "mic") == 0, 1);
    expect_int("named for the device", strcmp(opts.audio_in_dev, "pulse:mic") == 0, 1);
    expect_int("the raw rate back", opts.wav_sample_rate, 48000);
    expect_int("pulse timing", state.samplesPerSymbol, 10);
    expect_int("a new stream", opts.pcm_input_generation != before, 1);

    /* Another device: its stream opens before the running one closes. */
    dsd_audio_stream* const running = opts.audio_in_stream;
    char expected[64];
    DSD_SNPRINTF(expected, sizeof expected, "open:%d close:%d", 1 - stream_index(running), stream_index(running));
    g_device_log[0] = '\0';
    expect_int("to another pulse device", switch_to_pulse(&opts, &state, "usb"), DSD_AUDIO_INPUT_SWITCHED);
    if (strcmp(g_device_log, expected) != 0) {
        DSD_FPRINTF(stderr, "FAIL: open before close: got \"%s\" want \"%s\"\n", g_device_log, expected);
        g_failures++;
    }
    expect_int("the new stream runs", opts.audio_in_stream != running && opts.audio_in_stream != NULL, 1);
    expect_int("named for the new device", strcmp(opts.audio_in_dev, "pulse:usb") == 0, 1);
    /* The default device: an empty name. */
    expect_int("to the default device", switch_to_pulse(&opts, &state, ""), DSD_AUDIO_INPUT_SWITCHED);
    expect_int("named plain pulse", strcmp(opts.audio_in_dev, "pulse") == 0, 1);

    closeAudioInDevice(&opts);
    (void)remove("hi.wav");
    expect_int("temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* A WAV of @p channels channels at @p rate_hz, 16 frames of 16-bit PCM (@p frames of them when > 0): the file created
   private (dsd_fopen_private()), then written by libsndfile by its name (a descriptor handed to libsndfile is the
   CRT's on Windows, which its Win32 backend does not release). 1 when written. */
static int
write_private_wav(const char* path, int channels, int rate_hz, int frames) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = rate_hz;
    info.channels = channels;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    FILE* created = dsd_fopen_private(path, "wb");
    if (!created || fclose(created) != 0) {
        return 0;
    }
    SNDFILE* f = sf_open(path, SFM_WRITE, &info);
    static short zeros[4 * 256];
    const sf_count_t n = frames > 0 ? frames : 16;
    const int ok = f != NULL && sf_writef_short(f, zeros, n) == n;
    if (f) {
        sf_close(f);
    }
    return ok;
}

/* Issue #947: a WAV `-i` refuses is opened by its name once, through the checked regular-file open, and the reason
   comes from that open: the refusal reopened the name (libsndfile and the header check again), so a path replaced
   after the regular-file check was diagnosed as another file. A headerless file opens raw on that same descriptor:
   it was closed and its name opened again by libsndfile, which could read a file put in its place, header and all. */
static void
test_a_refusal_never_reopens_the_name(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_refusal_reopen") != 0) {
        expect_int("refusal temp working directory", 0, 1);
        return;
    }
    expect_int("stereo fixture written", write_private_wav("st.wav", 2, 48000, 0), 1);
    /* The replay suggestions ask the replay's own reader, which opens the file by name as --iq-replay would: those
       opens are not the refusal's. */
    g_checked_opens_by_name = 0;
    (void)dsd_wav_replay_fit("st.wav");
    const int replay_opens = g_checked_opens_by_name;
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    SNDFILE* file = NULL;
    SF_INFO* file_info = NULL;
    g_sf_opens_by_name = 0;
    g_checked_opens_by_name = 0;
    expect_int(
        "the stereo WAV is refused",
        why != NULL && dsd_audio_open_mono_file_input_ex("st.wav", 48000, &file, &file_info, NULL, NULL, why) != 0, 1);
    expect_int("with its reason", why != NULL && strstr(why->reason, "has 2 channels") != NULL, 1);
    expect_int("libsndfile never opened the name", g_sf_opens_by_name, 0);
    expect_int("the name was opened once, checked", g_checked_opens_by_name, 1 + replay_opens);
    free(why);

    /* Headerless audio: opened once, checked, and read on that descriptor. */
    static const short k_raw[8] = {100, -200, 300, -400, 500, -600, 700, -800};
    FILE* raw = dsd_fopen_private("raw.pcm", "wb");
    expect_int("raw fixture written", raw != NULL && fwrite(k_raw, sizeof k_raw[0], 8, raw) == 8, 1);
    if (raw) {
        fclose(raw);
    }
    g_sf_opens_by_name = 0;
    g_checked_opens_by_name = 0;
    int container = -1;
    expect_int("the headerless file opens",
               dsd_audio_open_mono_file_input("raw.pcm", 8000, &file, &file_info, NULL, &container), 0);
    expect_int("as headerless audio", container, 0);
    expect_int("headerless: libsndfile never opened the name", g_sf_opens_by_name, 0);
    expect_int("headerless: the name was opened once, checked", g_checked_opens_by_name, 1);
    short got[8] = {0};
    expect_int("its samples, from the start", file != NULL && sf_read_short(file, got, 8) == 8, 1);
    expect_int("the first sample", got[0], k_raw[0]);
    expect_int("the last sample", got[7], k_raw[7]);
    if (file) {
        sf_close(file);
    }
    free(file_info);
    (void)remove("raw.pcm");
    (void)remove("st.wav");
    expect_int("refusal temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* Issue #947: a pipe or character device named with no extension opens headless, and the open checks what it opened
   on the descriptor it hands libsndfile. Here the lookups say FIFO for a name that is a stereo WAV, as for a FIFO
   replaced by a regular file between the lookup and the open: the open refuses it, never reading the WAV as
   headerless audio, header and all. libsndfile opened the name again, and read whatever was there. */
static void
test_a_stream_is_checked_on_its_descriptor(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_stream_descriptor") != 0) {
        expect_int("stream temp working directory", 0, 1);
        return;
    }
    expect_int("stereo stream fixture written", write_private_wav("stream", 2, 48000, 0), 1);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (opts && state) {
        opts->wav_sample_rate = 48000;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "stream");
        g_fifo_name = "stream";
        g_sf_opens_by_name = 0;
        g_last_error[0] = '\0';
        expect_int("a stream that is a regular file is refused", openAudioInDevice(opts, state), -1);
        g_fifo_name = NULL;
        expect_int("nothing of it is read", opts->audio_in_file == NULL, 1);
        expect_int("libsndfile never opened the name", g_sf_opens_by_name, 0);
        expect_int("the refusal says what it is not", strstr(g_last_error, "not a pipe or character device") != NULL,
                   1);
        closeAudioInDevice(opts);
    }
    free(state);
    free(opts);
    (void)remove("stream");
    expect_int("stream temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* Issue #947: an open that fails says why. A duplicate descriptor that cannot be made (EMFILE) is that failure, never a
   WAV refusal read from the file it never handed libsndfile: it was told as a stereo WAV's channel count. An open
   handed no path says so too: the reason and the error were both empty. */
static void
test_early_open_failures_say_why(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_open_failures") != 0) {
        expect_int("open failures temp working directory", 0, 1);
        return;
    }
    expect_int("stereo fixture for a descriptor failure", write_private_wav("st.wav", 2, 48000, 0), 1);
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    SNDFILE* file = NULL;
    SF_INFO* file_info = NULL;
    if (why) {
        g_dup_fails = 1;
        errno = 0;
        const int rc = dsd_audio_open_mono_file_input_ex("st.wav", 48000, &file, &file_info, NULL, NULL, why);
        const int err = errno;
        g_dup_fails = 0;
        expect_int("a descriptor failure fails the open", rc, -1);
        expect_int("no WAV refusal is inferred", why->reason[0] == '\0', 1);
        expect_int("the descriptor's error is said", strcmp(why->error, strerror(EMFILE)) == 0, 1);
        expect_int("and kept in errno", err, EMFILE);
        errno = 0;
        expect_int("no path fails the open",
                   dsd_audio_open_mono_file_input_ex("", 48000, &file, &file_info, NULL, NULL, why), -1);
        expect_int("no path is said", strcmp(why->error, strerror(EINVAL)) == 0 && errno == EINVAL, 1);
        expect_int("a raw open with no path is said",
                   dsd_audio_open_raw_file_input_ex(NULL, 48000, &file, &file_info, why) == -1
                       && strcmp(why->error, strerror(EINVAL)) == 0,
                   1);
    }
    free(why);
    (void)remove("st.wav");
    expect_int("open failures temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* Issue #947: libsndfile reads the checked descriptor from its offset, so the probe must leave it at the start of the
   file on any C library. Under a stdio whose seek back into its read-ahead never moves the descriptor, a mono WAV
   read through a buffered probe was handed over past its header and refused. */
static void
test_a_mono_wav_opens_under_a_buffered_seek_fast_path(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_buffered_seek") != 0) {
        expect_int("buffered seek temp working directory", 0, 1);
        return;
    }
    expect_int("mono fixture written", write_private_wav("m.wav", 1, 8000, 256), 1);
    SNDFILE* file = NULL;
    SF_INFO* file_info = NULL;
    int container = -1;
    g_buffered_seek_fast_path = 1;
    expect_int("the mono WAV opens",
               dsd_audio_open_mono_file_input("m.wav", 48000, &file, &file_info, NULL, &container), 0);
    g_buffered_seek_fast_path = 0;
    expect_int("as a container", container, 1);
    expect_int("at its own rate", file_info != NULL && file_info->samplerate == 8000, 1);
    if (file) {
        sf_close(file);
    }
    free(file_info);
    (void)remove("m.wav");
    expect_int("buffered seek temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* Issue #947: the replay reads a path named `.json` as a metadata sidecar, whole; a WAV of that name gets no replay
   suggestion, and the check reads nothing of it. */
static void
test_a_json_name_is_not_read_for_a_suggestion(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_refusal_json") != 0) {
        expect_int("json temp working directory", 0, 1);
        return;
    }
    expect_int("json-named fixture written", write_private_wav("cap.JSON", 2, 48000, 0), 1);
    g_checked_opens_by_name = 0;
    const dsd_wav_replay_fit_result fit = dsd_wav_replay_fit("cap.JSON");
    expect_int("no suggestion for a .json name", fit.as_iq || fit.as_if, 0);
    expect_int("the check opened nothing", g_checked_opens_by_name, 0);
    (void)remove("cap.JSON");
    expect_int("json temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
}

/* A device name @p len bytes long, its bytes counting up from @p seed through printable ASCII. */
static void
make_name(char* out, size_t len, int seed) {
    for (size_t i = 0; i < len; i++) {
        out[i] = (char)('A' + (int)((i + (size_t)seed) % 26U));
    }
    out[len] = '\0';
}

/* `-i pulse:NAME` as startup reads it (parse_audio_input_string() on what follows `pulse`) opens the device by that
   name, whole: issue #947 B1 cut it at 99 bytes and at its first ':'. */
static void
expect_startup_opens(dsd_opts* opts, const char* label, const char* name) {
    char spec[DSD_AUDIO_DEVICE_NAME_MAX + 64];
    DSD_SNPRINTF(spec, sizeof spec, "pulse:%s", name);
    char before[sizeof spec];
    DSD_SNPRINTF(before, sizeof before, "%s", spec);
    opts->pa_input_idx[0] = '\0';
    g_opened_device[0] = '\0';
    if (parse_audio_input_string(opts, spec + 5) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: the name was refused\n", label);
        g_failures++;
        return;
    }
    expect_int("the spec is left as it was", strcmp(spec, before) == 0, 1);
    expect_int("the startup open succeeds", openAudioInput(opts), 0);
    if (strcmp(g_opened_device, name) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: opened \"%s\"\n", label, g_opened_device);
        g_failures++;
    }
    closeAudioInput(opts);
}

/* Issue #947 B1: a device name of up to DSD_AUDIO_DEVICE_NAME_MAX bytes reaches the backend whole, from startup (`-i
   pulse:NAME`) and from an input switch; one byte more is refused, naming the limit, and opens nothing. */
static void
test_device_names_reach_the_backend_whole(void) {
    dsd_opts* const opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* const state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        g_failures++;
        return;
    }
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    opts->pulse_digi_in_channels = 1;
    opts->wav_sample_rate = 48000;
    opts->tcp_sockfd = DSD_INVALID_SOCKET;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");

    static const size_t lengths[] = {99U, 100U, 255U, DSD_AUDIO_DEVICE_NAME_MAX};
    char name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    char label[64];
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        make_name(name, lengths[i], (int)i);
        DSD_SNPRINTF(label, sizeof label, "a %zu-byte name at startup", lengths[i]);
        expect_startup_opens(opts, label, name);
        DSD_SNPRINTF(label, sizeof label, "a %zu-byte name through a switch", lengths[i]);
        g_opened_device[0] = '\0';
        expect_int(label, switch_to_pulse(opts, state, name), DSD_AUDIO_INPUT_SWITCHED);
        expect_int("the switch opened the whole name", strcmp(g_opened_device, name), 0);
        expect_int("the switch kept the whole name", strcmp(opts->pa_input_idx, name), 0);
    }
    expect_startup_opens(opts, "a name holding ':'", "Receiver:USB Audio:00");
    expect_startup_opens(opts, "a UTF-8 name",
                         "R\xc3\xa9"
                         "cepteur \xe2\x80\x94 \xe6\x97\xa0\xe7\xba\xbf");
    g_opened_device[0] = '\0';
    expect_int("a ':' name through a switch", switch_to_pulse(opts, state, "Receiver:USB"), DSD_AUDIO_INPUT_SWITCHED);
    expect_int("the switch opened the ':' name", strcmp(g_opened_device, "Receiver:USB"), 0);
    expect_int("named for the ':' device", strcmp(opts->audio_in_dev, "pulse:Receiver:USB"), 0);

    make_name(name, DSD_AUDIO_DEVICE_NAME_MAX + 1U, 7);
    DSD_SNPRINTF(opts->pa_input_idx, sizeof opts->pa_input_idx, "%s", "mic");
    g_last_error[0] = '\0';
    expect_int("a 512-byte name is refused at startup", parse_audio_input_string(opts, name), -1);
    expect_int("the refusal names the limit", strstr(g_last_error, "511 bytes") != NULL, 1);
    expect_int("the refusal keeps the device", strcmp(opts->pa_input_idx, "mic"), 0);
    const int opens = g_open_count;
    expect_int("a 512-byte name is refused by a switch", switch_to_pulse(opts, state, name), DSD_AUDIO_INPUT_KEPT);
    expect_int("the refused switch opened nothing", g_open_count, opens);
    expect_int("the refused switch keeps the device", strcmp(opts->pa_input_idx, "mic"), 0);

    /* The switch says the device limit in bytes, whatever the request's length: a name of 2,048 bytes met the path's
       limit first ("longer than 2047 characters"), and a UTF-8 name is counted in bytes, not characters. */
    static char longest[2049];
    DSD_MEMSET(longest, 'L', 2048);
    longest[2048] = '\0';
    g_last_error[0] = '\0';
    expect_int("a 2,048-byte name is refused by a switch", switch_to_pulse(opts, state, longest), DSD_AUDIO_INPUT_KEPT);
    expect_int("naming the device limit in bytes",
               strstr(g_last_error, "Pulse device name is longer than 511 bytes") != NULL, 1);
    static char wide[DSD_AUDIO_DEVICE_NAME_MAX + 8];
    for (size_t i = 0; i + 2U <= DSD_AUDIO_DEVICE_NAME_MAX + 1U; i += 2U) {
        wide[i] = (char)0xC3;
        wide[i + 1U] = (char)0xA9;
        wide[i + 2U] = '\0';
    }
    g_last_error[0] = '\0';
    expect_int("a 512-byte name of 256 characters is refused", switch_to_pulse(opts, state, wide),
               DSD_AUDIO_INPUT_KEPT);
    expect_int("its limit in bytes", strstr(g_last_error, "longer than 511 bytes") != NULL, 1);
    expect_int("the refused switches opened nothing", g_open_count, opens);
    closeAudioInDevice(opts);
    free(opts);
    free(state);
}

/* `-o pulse:NAME` as startup reads it (parse_audio_output_string() on what follows `pulse`) opens the output by that
   name, whole: issue #947 cut it at 99 bytes and at its first ':'. */
static void
expect_output_opens(dsd_opts* opts, const char* label, const char* name) {
    char spec[DSD_AUDIO_DEVICE_NAME_MAX + 64];
    DSD_SNPRINTF(spec, sizeof spec, "pulse:%s", name);
    char before[sizeof spec];
    DSD_SNPRINTF(before, sizeof before, "%s", spec);
    opts->pa_output_idx[0] = '\0';
    g_opened_output[0] = '\0';
    if (parse_audio_output_string(opts, spec + 5) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: the name was refused\n", label);
        g_failures++;
        return;
    }
    expect_int("the output spec is left as it was", strcmp(spec, before) == 0, 1);
    dsd_state* const state = (dsd_state*)calloc(1, sizeof(dsd_state));
    expect_int("the output open succeeds", state != NULL && openAudioOutput(opts, state) == 0, 1);
    free(state);
    if (strcmp(g_opened_output, name) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: opened \"%s\"\n", label, g_opened_output);
        g_failures++;
    }
    closeAudioOutput(opts);
}

/* Issue #947: an output device name of up to DSD_AUDIO_DEVICE_NAME_MAX bytes reaches the backend whole; one byte more
   is refused, naming the limit, and changes nothing. */
static void
test_output_device_names_reach_the_backend_whole(void) {
    dsd_opts* const opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        g_failures++;
        return;
    }
    opts->pulse_digi_rate_out = 8000;
    opts->pulse_digi_out_channels = 2;
    opts->pulse_raw_out_channels = 1;
    opts->audio_out = 1;
    static const size_t lengths[] = {99U, 100U, 255U, DSD_AUDIO_DEVICE_NAME_MAX};
    char name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    char label[64];
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        make_name(name, lengths[i], (int)i + 3);
        DSD_SNPRINTF(label, sizeof label, "a %zu-byte output name", lengths[i]);
        expect_output_opens(opts, label, name);
    }
    expect_output_opens(opts, "an output name holding ':'", "Speaker:USB Audio:00");
    expect_output_opens(opts, "a UTF-8 output name",
                        "Haut-parleur \xc3\xa9"
                        "cran \xe2\x80\x94 \xe6\x89\xac\xe5\xa3\xb0\xe5\x99\xa8");

    make_name(name, DSD_AUDIO_DEVICE_NAME_MAX + 1U, 9);
    DSD_SNPRINTF(opts->pa_output_idx, sizeof opts->pa_output_idx, "%s", "speaker");
    g_last_error[0] = '\0';
    expect_int("a 512-byte output name is refused", parse_audio_output_string(opts, name), -1);
    expect_int("the output refusal names the limit", strstr(g_last_error, "511 bytes") != NULL, 1);
    expect_int("the output refusal keeps the device", strcmp(opts->pa_output_idx, "speaker"), 0);
    free(opts);
}

int
main(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: out of memory\n");
        return 1;
    }
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    opts->pulse_digi_in_channels = 1;
    const uint32_t start = opts->pcm_input_generation;

    dsd_neo_log_set_tap(note_error, NULL);
    g_fail_opens = 1;
    expect_int("a failed open reports it", openAudioInput(opts), -1);
    /* Issue #743 B4: the error ends its line; it ran on into the Pulse fallback's message after a TCP input ended. */
    const size_t error_len = strlen(g_last_error);
    expect_int("a failed open says so in a line of its own",
               strstr(g_last_error, "Failed to open audio input: ") != NULL && error_len > 0
                   && g_last_error[error_len - 1] == '\n',
               1);
    expect_int("a failed open leaves no stream", opts->audio_in_stream == NULL, 1);
    expect_int("a failed open is no new stream", opts->pcm_input_generation, start);

    g_fail_opens = 0;
    expect_int("an open succeeds", openAudioInput(opts), 0);
    expect_int("the open asked for the input rate", g_opened_rate, 48000);
    expect_int("the open holds the stream", opts->audio_in_stream != NULL, 1);
    expect_int("an open is a new stream", opts->pcm_input_generation, (long long)start + 1);

    closeAudioInput(opts);
    expect_int("the close releases the stream", g_close_count, 1);
    expect_int("a close alone is no new stream", opts->pcm_input_generation, (long long)start + 1);
    expect_int("a reopen succeeds", openAudioInput(opts), 0);
    expect_int("a reopen is another new stream", opts->pcm_input_generation, (long long)start + 2);
    expect_int("the device was opened three times", g_open_count, 3);
    test_a_refusal_never_reopens_the_name();
    test_a_mono_wav_opens_under_a_buffered_seek_fast_path();
    test_a_json_name_is_not_read_for_a_suggestion();
    test_a_stream_is_checked_on_its_descriptor();
    test_early_open_failures_say_why();

    closeAudioInput(opts);
    free(opts);
    test_switches_to_pulse();
    test_device_names_reach_the_backend_whole();
    test_output_device_names_reach_the_backend_whole();
    if (g_failures) {
        return 1;
    }
    DSD_FPRINTF(stderr, "CORE_AUDIO_OPEN_INPUT: OK\n");
    return 0;
}
