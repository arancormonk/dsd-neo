// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Copyright (C) 2010 DSD Author
 * GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/audio_filters.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/dsp/resampler.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/pcm_stream.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <dsd-neo/runtime/wav_replay_fit.h>
#include <errno.h>
#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif
#include "dsd-neo/dsp/unflushed_retune.h"
#include "dsd_audio_internal.h"
#include "voice_chain_internal.h"

/* The WAV-family container a file's first 12 bytes name (RIFF, RIFX, RF64 or BW64, then WAVE). */
typedef enum {
    DSD_AUDIO_WAV_NONE = 0,
    DSD_AUDIO_WAV_RIFF,
    DSD_AUDIO_WAV_RIFX,
    DSD_AUDIO_WAV_RF64,
    DSD_AUDIO_WAV_BW64,
} dsd_audio_wav_family;

/* The family @p header (the file's first 12 bytes) names. BW64 (ITU-R BS.2088) is laid out as RF64: a WAV, not
   headerless audio, whether libsndfile reads it or not. */
static dsd_audio_wav_family
dsd_audio_wav_family_of(const unsigned char* header) {
    if (memcmp(header + 8, "WAVE", 4) != 0) {
        return DSD_AUDIO_WAV_NONE;
    }
    if (memcmp(header, "RIFF", 4) == 0) {
        return DSD_AUDIO_WAV_RIFF;
    }
    if (memcmp(header, "RIFX", 4) == 0) {
        return DSD_AUDIO_WAV_RIFX;
    }
    if (memcmp(header, "RF64", 4) == 0) {
        return DSD_AUDIO_WAV_RF64;
    }
    if (memcmp(header, "BW64", 4) == 0) {
        return DSD_AUDIO_WAV_BW64;
    }
    return DSD_AUDIO_WAV_NONE;
}

static const char*
dsd_audio_wav_family_name(dsd_audio_wav_family family) {
    switch (family) {
        case DSD_AUDIO_WAV_RIFX: return "RIFX";
        case DSD_AUDIO_WAV_RF64: return "RF64";
        case DSD_AUDIO_WAV_BW64: return "BW64";
        case DSD_AUDIO_WAV_RIFF:
        default: return "RIFF";
    }
}

static void
dsd_audio_init_raw_pcm16_info(SF_INFO* info, int sample_rate_hz) {
    if (!info) {
        return;
    }

    if (sample_rate_hz <= 0) {
        sample_rate_hz = 48000;
    }

    DSD_MEMSET(info, 0, sizeof(*info));
    info->samplerate = sample_rate_hz;
    info->channels = 1;
    info->seekable = 0;
    info->format = SF_FORMAT_RAW | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE;
}

static int
dsd_audio_default_sample_rate_hz(int configured_sample_rate_hz) {
    return (configured_sample_rate_hz > 0) ? configured_sample_rate_hz : 48000;
}

void
dsd_audio_write_wav_short_block(SNDFILE* file, const short* samples, sf_count_t sample_count, const char* context) {
    if (sample_count <= 0) {
        return;
    }
    dsd_wav_segment_write(file, samples, (size_t)sample_count, context);
}

/* Most chunks the fmt walk reads before it gives up on a file, as the I/Q replay's WAV parser (DSD_IQ_WAV_MAX_CHUNKS). */
#define DSD_AUDIO_WAV_MAX_CHUNKS 4096U

static uint32_t
dsd_audio_wav_u32(const unsigned char* p, int big_endian) {
    return big_endian ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]
                      : (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Whether a chunk header can start at @p at in the WAV open as @p fp (@p file_size bytes): a printable id, and a body
   inside the file (a data chunk may run past it: a truncated recording), as the I/Q replay's walk asks. */
static int
dsd_audio_wav_header_at(FILE* fp, int64_t at, int64_t file_size, int big_endian) {
    unsigned char hdr[8];
    if (at < 0 || at > file_size - 8 || dsd_fseek64(fp, at, SEEK_SET) != 0
        || fread(hdr, 1, sizeof hdr, fp) != sizeof hdr) {
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        if (hdr[i] < 0x20U || hdr[i] > 0x7EU) {
            return 0;
        }
    }
    if (memcmp(hdr, "data", 4) == 0) {
        return 1;
    }
    return (int64_t)dsd_audio_wav_u32(hdr + 4, big_endian) <= file_size - at - 8;
}

/* Where the walk goes after a chunk of @p size bytes whose body ends at @p next: the padded position when the size is
   odd, unless no chunk header can start there and one can at @p next (a writer that left the pad byte out), as the
   I/Q replay's walk goes (wav_next_chunk()), so both find the same fmt chunk. */
static int64_t
dsd_audio_wav_next_chunk(FILE* fp, int64_t next, uint32_t size, int64_t file_size, int big_endian) {
    if ((size & 1U) == 0U) {
        return next;
    }
    if (!dsd_audio_wav_header_at(fp, next + 1, file_size, big_endian)
        && dsd_audio_wav_header_at(fp, next, file_size, big_endian)) {
        return next;
    }
    return next + 1;
}

/* The data size the ds64 chunk of the RF64 or BW64 file open as @p fp records (it must come first, at byte 12, 24
   bytes or more), as the replay reads it (wav_read_ds64()): -1 when there is none, or it does not fit an int64_t. */
static int64_t
dsd_audio_wav_ds64_data_size(FILE* fp) {
    unsigned char ds64[24];
    if (dsd_fseek64(fp, 12, SEEK_SET) != 0 || fread(ds64, 1, sizeof ds64, fp) != sizeof ds64
        || memcmp(ds64, "ds64", 4) != 0 || dsd_audio_wav_u32(ds64 + 4, 0) < 24U) {
        return -1;
    }
    const uint64_t data_size =
        (uint64_t)dsd_audio_wav_u32(ds64 + 16, 0) | ((uint64_t)dsd_audio_wav_u32(ds64 + 20, 0) << 32);
    return data_size <= (uint64_t)INT64_MAX ? (int64_t)data_size : -1;
}

/* How far the walk steps over the data chunk at @p at (its header size @p size) in the WAV open as @p fp, as the I/Q
   replay's walk steps (wav_take_data()): the ds64 chunk's data size for an RF64 or BW64 file whose data size is
   0xFFFFFFFF; for a RIFF or RIFX whose size is 0, 0xFFFFFFFF or past the file (one never finalized), a data size of
   0 with a chunk header right after it is an empty chunk, and any other 0 or 0xFFFFFFFF runs to the end; else the size.
   -1 when the walk cannot go past it. */
static int64_t
dsd_audio_wav_data_step(FILE* fp, int64_t at, uint32_t size, int64_t file_size, dsd_audio_wav_family family) {
    const int big_endian = family == DSD_AUDIO_WAV_RIFX;
    if (family == DSD_AUDIO_WAV_RF64 || family == DSD_AUDIO_WAV_BW64) {
        if (size != 0xFFFFFFFFU) {
            return (int64_t)size;
        }
        return dsd_audio_wav_ds64_data_size(fp);
    }
    if (size != 0U && size != 0xFFFFFFFFU) {
        return (int64_t)size;
    }
    unsigned char riff_size[4];
    if (dsd_fseek64(fp, 4, SEEK_SET) != 0 || fread(riff_size, 1, sizeof riff_size, fp) != sizeof riff_size) {
        return -1;
    }
    const uint32_t declared = dsd_audio_wav_u32(riff_size, big_endian);
    const int open = declared == 0U || declared == 0xFFFFFFFFU || 8 + (int64_t)declared > file_size;
    if (!open) {
        return (int64_t)size;
    }
    return size == 0U && dsd_audio_wav_header_at(fp, at + 8, file_size, big_endian) ? 0 : -1;
}

/* The channel count in the fmt chunk of the WAV open as @p fp (its family @p family), read from the chunk list after
   the 12-byte header with 64-bit offsets, bounded by the file's size and DSD_AUDIO_WAV_MAX_CHUNKS chunks, in RIFX's
   byte order for RIFX, past an odd-sized chunk with or without its pad byte (dsd_audio_wav_next_chunk()) and past a
   data chunk the replay's walk steps over (dsd_audio_wav_data_step(): a fmt chunk after the data is found, as the
   replay finds it): 0 when the walk does not find it. For a WAV libsndfile does not read, whose channel count the
   refusal names. */
static unsigned
dsd_audio_wav_fmt_channels(FILE* fp, dsd_audio_wav_family family) {
    const int big_endian = family == DSD_AUDIO_WAV_RIFX;
    if (dsd_fseek64(fp, 0, SEEK_END) != 0) {
        return 0U;
    }
    const int64_t file_size = dsd_ftell64(fp);
    int64_t at = 12;
    unsigned char chunk[8];
    for (unsigned i = 0; i < DSD_AUDIO_WAV_MAX_CHUNKS && file_size >= 0 && at + 8 <= file_size; i++) {
        if (dsd_fseek64(fp, at, SEEK_SET) != 0 || fread(chunk, 1, sizeof chunk, fp) != sizeof chunk) {
            return 0U;
        }
        const uint32_t size = dsd_audio_wav_u32(chunk + 4, big_endian);
        int64_t step = (int64_t)size;
        if (memcmp(chunk, "data", 4) == 0) {
            step = dsd_audio_wav_data_step(fp, at, size, file_size, family);
            if (step < 0 || step > file_size) {
                return 0U;
            }
        } else if (memcmp(chunk, "fmt ", 4) == 0) {
            unsigned char fmt[4];
            if (size < 4U || fread(fmt, 1, sizeof fmt, fp) != sizeof fmt) {
                return 0U;
            }
            return big_endian ? ((unsigned)fmt[2] << 8) | (unsigned)fmt[3] : (unsigned)fmt[2] | ((unsigned)fmt[3] << 8);
        }
        at = dsd_audio_wav_next_chunk(fp, at + 8 + step, (uint32_t)(step & 1), file_size, big_endian);
    }
    return 0U;
}

/* What the open found, for its refusal: the WAV's family, its channel count (libsndfile's, else the fmt chunk's) and
   whether libsndfile read it; whether the name is a symbolic link, which the checked open refuses; and, for a failure
   with no refusal, the error of the step that failed (the system's, with its errno, or libsndfile's). */
typedef struct {
    int raw_only; /* set by the caller: read the file as headerless audio whatever its first bytes (an M17 .rrc) */
    dsd_audio_wav_family family;
    unsigned channels;
    int readable;
    int link;
    int err;
    char error[sizeof(((dsd_audio_file_refusal*)0)->error)];
} dsd_audio_wav_probe;

/* The system error @p err as the failure *@p probe records. */
static void
dsd_audio_probe_errno(dsd_audio_wav_probe* probe, int err) {
    probe->err = err != 0 ? err : EIO;
    (void)DSD_SNPRINTF(probe->error, sizeof probe->error, "%s", strerror(probe->err));
}

/* libsndfile's handle on the descriptor of @p fp (a duplicate, which it closes), the descriptor rewound first: @p fp is
   unbuffered (dsd_audio_open_checked()), so its seek moves the descriptor itself, whose offset libsndfile reads as the
   start of the file. On native Windows the checked file is opened by its name @p path instead: libsndfile's Win32
   backend closes the handle behind a descriptor it is given, never the CRT descriptor, which would stay allocated on
   every open, and the checks before it (a regular file, no link) are made by name there anyway. NULL when it does not
   open, *@p probe given the error of the step that failed. */
static SNDFILE*
dsd_audio_sf_open_checked(FILE* fp, const char* path, SF_INFO* info, dsd_audio_wav_probe* probe) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)fp;
    SNDFILE* file = sf_open(path, SFM_READ, info);
#else
    (void)path;
    const int fd = dsd_fseek64(fp, 0, SEEK_SET) == 0 ? dsd_dup(dsd_fileno(fp)) : -1;
    if (fd < 0) {
        dsd_audio_probe_errno(probe, errno);
        return NULL;
    }
    SNDFILE* file = sf_open_fd(fd, SFM_READ, info, SF_TRUE);
#endif
    if (!file) {
        (void)DSD_SNPRINTF(probe->error, sizeof probe->error, "%s", sf_strerror(NULL));
    }
    return file;
}

/* The WAV open as @p fp (its family in @p probe) read with libsndfile (dsd_audio_sf_open_checked()), *@p probe given
   its channel count and whether libsndfile read it. 1 when it opened as one channel, else -1 with nothing open. */
static int
dsd_audio_open_checked_wav(FILE* fp, const char* path, SF_INFO* info, SNDFILE** out_file, int* out_sample_rate_hz,
                           dsd_audio_wav_probe* probe) {
    *out_file = dsd_audio_sf_open_checked(fp, path, info, probe);
    if (!*out_file && probe->err != 0) {
        return -1; /* a step before libsndfile failed (the seek, the duplicate descriptor): nothing of the file read */
    }
    probe->readable = *out_file != NULL;
    probe->channels = probe->readable && info->channels > 0 ? (unsigned)info->channels
                                                            : dsd_audio_wav_fmt_channels(fp, probe->family);
    if (!*out_file) {
        return -1;
    }
    if (info->channels != 1) {
        sf_close(*out_file);
        *out_file = NULL;
        return -1;
    }
    if (out_sample_rate_hz && info->samplerate > 0) {
        *out_sample_rate_hz = info->samplerate;
    }
    return 1;
}

/* Open the file at @p path once, through the checked regular-file open, and read it through that descriptor alone:
   the name is never opened again, so a path replaced after the check cannot be read in its place, and a name the
   checked open refuses (a symbolic link, *@p probe's link) is refused, never opened another way. The stream is
   unbuffered before its first read: a buffered read reads ahead, and a C library may then satisfy the seek back to the
   start inside its buffer, leaving the descriptor libsndfile is handed past the header. A file whose header is a WAV
   family's is read with libsndfile; one with no such header (headerless audio, whatever its name, a file shorter than
   a header included) opens as mono 16-bit little-endian PCM at @p configured_sample_rate_hz on the same descriptor.
   With *@p probe's raw_only, any file opens as such headerless audio, its first bytes unread for a header.
   *@p probe says what was found. 1 when it opened as a one-channel WAV, 0 when it opened as headerless audio, -1 when
   it did not open: a WAV that cannot be read as one channel (more channels, or one libsndfile does not read, such as
   BW64 here: never read as headerless audio, header and all), a name the checked open refuses, or a read error. */
static int
dsd_audio_open_checked(const char* path, int configured_sample_rate_hz, SF_INFO* info, SNDFILE** out_file,
                       int* out_sample_rate_hz, dsd_audio_wav_probe* probe) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        dsd_audio_probe_errno(probe, errno);
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        probe->link = dsd_path_type_nofollow(path, &type) == 1 && type == DSD_PATH_TYPE_LINK;
        return -1;
    }
    if (setvbuf(fp, NULL, _IONBF, 0) != 0) {
        dsd_audio_probe_errno(probe, errno);
        fclose(fp);
        return -1;
    }
    unsigned char header[12] = {0};
    const size_t got = fread(header, 1, sizeof header, fp);
    if (got != sizeof header && ferror(fp)) {
        dsd_audio_probe_errno(probe, errno);
        fclose(fp);
        return -1;
    }
    probe->family = (!probe->raw_only && got == sizeof header) ? dsd_audio_wav_family_of(header) : DSD_AUDIO_WAV_NONE;
    if (probe->family == DSD_AUDIO_WAV_NONE) {
        dsd_audio_init_raw_pcm16_info(info, configured_sample_rate_hz);
        *out_file = dsd_audio_sf_open_checked(fp, path, info, probe);
        fclose(fp);
        return *out_file ? 0 : -1;
    }
    const int rc = dsd_audio_open_checked_wav(fp, path, info, out_file, out_sample_rate_hz, probe);
    fclose(fp);
    return rc;
}

/* The replay suggestions for the refused WAV at @p path: each when its own reader takes the file (none in a build
   without radio support), as a command with the placeholder FILE where the path goes, the same on every platform: the
   refusal's first line names the file, and no quoting of a path holds for every shell. The check reads the path as it
   is when the refusal is made. */
static void
dsd_audio_suggest_replays(const char* path, dsd_audio_file_refusal* why) {
    const dsd_wav_replay_fit_result fit = dsd_wav_replay_fit(path);
    if (fit.as_iq) {
        (void)DSD_SNPRINTF(why->as_iq, sizeof why->as_iq, "%s", "As I/Q: --iq-replay FILE");
    }
    if (fit.as_if) {
        (void)DSD_SNPRINTF(why->as_if, sizeof why->as_if, "%s", "As a receiver's IF: --iq-replay FILE --iq-replay-if");
    }
}

/* The refusal of the file at @p path the open found (@p probe), into @p why; 0 when there is none to give (no WAV, one
   channel that opened, or a failure libsndfile or the system gives the reason for). A system error of a step before
   libsndfile read the file (the seek, the duplicate descriptor) is that failure, never a format the file was taken
   to have. */
static int
dsd_audio_format_refusal(const char* path, const dsd_audio_wav_probe* probe, dsd_audio_file_refusal* why) {
    if (probe->link) {
        (void)DSD_SNPRINTF(why->reason, sizeof why->reason,
                           "'%s' is a symbolic link: audio input opens regular files only; give the file it links to.",
                           path);
        return 1;
    }
    if (probe->err != 0) {
        return 0;
    }
    if (probe->channels > 1U) {
        (void)DSD_SNPRINTF(why->reason, sizeof why->reason, "WAV '%s' has %u channels: -i reads one-channel audio.",
                           path, probe->channels);
        dsd_audio_suggest_replays(path, why);
        return 1;
    }
    if (probe->readable || probe->family != DSD_AUDIO_WAV_BW64) {
        return 0;
    }
    (void)DSD_SNPRINTF(why->reason, sizeof why->reason,
                       "WAV '%s' is a %s file, which this build's libsndfile cannot "
                       "read.",
                       path, dsd_audio_wav_family_name(probe->family));
    return 1;
}

/* A failed open of @p path (@p probe), told: the refusal into @p why (may be NULL), or for a failure that is none the
   error of the step that failed; errno the system's error of that step (EINVAL for libsndfile's). */
static void
dsd_audio_report_open_failure(const char* path, const dsd_audio_wav_probe* probe, dsd_audio_file_refusal* why) {
    if (why && !dsd_audio_format_refusal(path, probe, why)) {
        (void)DSD_SNPRINTF(why->error, sizeof why->error, "%s", probe->error[0] ? probe->error : "unknown error");
    }
    errno = probe->err != 0 ? probe->err : EINVAL;
}

/* An open that failed before the file was looked at (@p err: EINVAL for a missing argument, ENOMEM): said in @p why
   (may be NULL), as every failed open says its error, and in errno. */
static void
dsd_audio_open_failed_early(int err, dsd_audio_file_refusal* why) {
    if (why) {
        (void)DSD_SNPRINTF(why->error, sizeof why->error, "%s", strerror(err));
    }
    errno = err;
}

/* dsd_audio_open_mono_file_input_ex(), or with @p raw_only, dsd_audio_open_raw_file_input_ex(). */
static int
dsd_audio_open_file_input(const char* path, int configured_sample_rate_hz, int raw_only, SNDFILE** out_file,
                          SF_INFO** out_info, int* out_sample_rate_hz, int* out_opened_as_container,
                          dsd_audio_file_refusal* why) {
    int default_sample_rate_hz = dsd_audio_default_sample_rate_hz(configured_sample_rate_hz);

    if (why) {
        DSD_MEMSET(why, 0, sizeof *why);
    }
    if (!path || path[0] == '\0' || !out_file || !out_info) {
        dsd_audio_open_failed_early(EINVAL, why);
        return -1;
    }

    *out_file = NULL;
    *out_info = NULL;
    if (out_sample_rate_hz) {
        *out_sample_rate_hz = default_sample_rate_hz;
    }
    if (out_opened_as_container) {
        *out_opened_as_container = 0;
    }

    SF_INFO* info = (SF_INFO*)calloc(1, sizeof(*info));
    if (!info) {
        dsd_audio_open_failed_early(ENOMEM, why);
        return -1;
    }

    SNDFILE* file = NULL;
    int active_sample_rate_hz = default_sample_rate_hz;
    dsd_audio_wav_probe probe;
    DSD_MEMSET(&probe, 0, sizeof probe);
    probe.raw_only = raw_only;
    const int open_status =
        dsd_audio_open_checked(path, configured_sample_rate_hz, info, &file, &active_sample_rate_hz, &probe);

    if (open_status < 0) {
        dsd_audio_report_open_failure(path, &probe, why);
        free(info);
        return -1;
    }

    *out_file = file;
    *out_info = info;
    if (out_sample_rate_hz) {
        *out_sample_rate_hz = active_sample_rate_hz;
    }
    if (out_opened_as_container) {
        *out_opened_as_container = open_status > 0;
    }
    return 0;
}

int
dsd_audio_open_mono_file_input_ex(const char* path, int configured_sample_rate_hz, SNDFILE** out_file,
                                  SF_INFO** out_info, int* out_sample_rate_hz, int* out_opened_as_container,
                                  dsd_audio_file_refusal* why) {
    return dsd_audio_open_file_input(path, configured_sample_rate_hz, 0, out_file, out_info, out_sample_rate_hz,
                                     out_opened_as_container, why);
}

int
dsd_audio_open_raw_file_input_ex(const char* path, int sample_rate_hz, SNDFILE** out_file, SF_INFO** out_info,
                                 dsd_audio_file_refusal* why) {
    return dsd_audio_open_file_input(path, sample_rate_hz, 1, out_file, out_info, NULL, NULL, why);
}

int
dsd_audio_path_is_rrc(const char* path) {
    const char* extension = path ? strrchr(path, '.') : NULL;
    return extension != NULL && strncmp(extension, ".rrc", 4) == 0;
}

int
dsd_audio_open_mono_file_input(const char* path, int configured_sample_rate_hz, SNDFILE** out_file, SF_INFO** out_info,
                               int* out_sample_rate_hz, int* out_opened_as_container) {
    return dsd_audio_open_mono_file_input_ex(path, configured_sample_rate_hz, out_file, out_info, out_sample_rate_hz,
                                             out_opened_as_container, NULL);
}

void
dsd_audio_log_file_refusal(const dsd_audio_file_refusal* why, const char* reason_prefix, const char* prefix) {
    if (!why || why->reason[0] == '\0') {
        return;
    }
    /* One log record a line: each fits a record (dsd_neo_log_write()), whatever the path's length. */
    LOG_ERROR("%s%s\n", reason_prefix ? reason_prefix : "", why->reason);
    if (why->as_iq[0] != '\0') {
        LOG_ERROR("%s%s\n", prefix ? prefix : "", why->as_iq);
    }
    if (why->as_if[0] != '\0') {
        LOG_ERROR("%s%s\n", prefix ? prefix : "", why->as_if);
    }
}

void
dsd_audio_rescale_symbol_timing(dsd_state* state, int old_rate_hz, int new_rate_hz) {
    if (!state) {
        return;
    }

    if (old_rate_hz <= 0) {
        old_rate_hz = 48000;
    }
    if (new_rate_hz <= 0) {
        new_rate_hz = old_rate_hz;
    }

    init_audio_filters(state, new_rate_hz);
    dsd_state_rescale_symbol_timing(state, old_rate_hz, new_rate_hz);
}

void
dsd_audio_apply_input_sample_rate(dsd_opts* opts, dsd_state* state, int old_effective_rate_hz, int sample_rate_hz) {
    if (!opts) {
        return;
    }

    if (old_effective_rate_hz <= 0) {
        old_effective_rate_hz = dsd_opts_effective_input_rate(opts);
    }
    if (sample_rate_hz <= 0) {
        sample_rate_hz = 48000;
    }

    dsd_opts_apply_input_sample_rate(opts, sample_rate_hz);
    /* Keep dsd_opts_* inline helpers link-safe for runtime-only targets. */
    dsd_resampler_reset(&opts->input_resampler);

    dsd_audio_rescale_symbol_timing(state, old_effective_rate_hz, dsd_opts_effective_input_rate(opts));
}

void
closeAudioOutput(dsd_opts* opts) {
    /* The streams below go; what was reported about them goes with them. */
    dsd_audio_sink_device_reset();
    /* Close primary audio output stream */
    if (opts->audio_out_stream) {
        dsd_audio_close(opts->audio_out_stream);
        opts->audio_out_stream = NULL;
    }
    /* Close secondary output stream (slot 2/right) */
    if (opts->audio_out_streamR) {
        dsd_audio_close(opts->audio_out_streamR);
        opts->audio_out_streamR = NULL;
    }
    /* Close raw/analog audio output stream */
    if (opts->audio_raw_out) {
        dsd_audio_close(opts->audio_raw_out);
        opts->audio_raw_out = NULL;
    }
}

void
closeAudioInput(dsd_opts* opts) {
    if (opts->audio_in_stream) {
        dsd_audio_close(opts->audio_in_stream);
        opts->audio_in_stream = NULL;
    }
}

static int
dsd_audio_should_use_async_output(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return dsd_audio_input_type_uses_async_output(opts->audio_in_type, opts->playfiles, opts->audio_in_dev,
                                                  opts->m17decoderip);
}

/* Device, application name and async policy shared by every local output stream. */
static void
dsd_audio_output_params_init(const dsd_opts* opts, dsd_audio_params* params) {
    DSD_MEMSET(params, 0, sizeof(*params));
    params->device = (opts->pa_output_idx[0] != '\0') ? opts->pa_output_idx : NULL;
    params->app_name = "DSD-neo";
    params->async_output = dsd_audio_should_use_async_output(opts);
    /* A file with a frame or two of voice is heard then, not after the silent file that follows it (issue #1093). */
    params->start_at_once = opts->playfiles == 1;
    params->bits_per_sample = 16;
}

/* Raw/analog stream: analog monitor, an EDACS session and the -8 source monitor write here. */
static dsd_audio_stream*
dsd_audio_open_raw_output_stream(const dsd_opts* opts, dsd_audio_params* params) {
    params->sample_rate = dsd_opts_analog_sink_rate_hz(opts);
    params->channels = opts->pulse_raw_out_channels;
    return dsd_audio_open_output(params);
}

/* Main digital voice stream. */
static dsd_audio_stream*
dsd_audio_open_digital_output_stream(const dsd_opts* opts, dsd_audio_params* params) {
    params->sample_rate = opts->pulse_digi_rate_out;
    params->channels = opts->pulse_digi_out_channels;
    return dsd_audio_open_output(params);
}

/* Whether the raw/analog stream has a writer: the analog monitor (-8, or the analog family's), or an EDACS session's
   analog voice. Auto merely enabling ProVoice, with no EDACS addressing selected, writes none. */
static int
dsd_audio_raw_writer(const dsd_opts* opts, const dsd_state* state) {
    return (opts->monitor_input_audio == 1 || dsd_edacs_session(opts, state)) ? 1 : 0;
}

/* Whether the mode writes the digital stream: every decode mode but the analog-only ones, as openAudioOutput() has
   always opened it. (An M17 receiver or encoder run under an analog preset finds its digital stream only when one was
   open: a documented limit.) */
static int
dsd_audio_digital_writer(const dsd_opts* opts) {
    return opts->analog_only == 0 ? 1 : 0;
}

/* How an open treats a stream: not at all; as one the mode writes, whose failure fails the open; or as one kept only
   because it was open (a stream a scan row or a device switch left for the mode the session returns to), opened after
   the ones the mode writes, its failure logged while they play on. */
enum { STREAM_SKIP = 0, STREAM_NEEDED = 1, STREAM_KEPT = 2 };

/* The role of a stream in a reopen: needed when the mode writes it, kept when it was open. */
static int
dsd_audio_reopen_role(int writer, int was_open) {
    if (writer) {
        return STREAM_NEEDED;
    }
    return was_open ? STREAM_KEPT : STREAM_SKIP;
}

/* Open one local stream: the raw one or the digital one. */
static dsd_audio_stream*
dsd_audio_open_output_stream(const dsd_opts* opts, dsd_audio_params* params, int raw) {
    return raw ? dsd_audio_open_raw_output_stream(opts, params) : dsd_audio_open_digital_output_stream(opts, params);
}

/* Open the local streams as @p raw and @p digital say (STREAM_*): the needed ones first, then the kept ones. A needed
   stream that does not open closes what this opened and fails; a kept one that does not open is logged. */
static int
dsd_audio_open_output_streams(dsd_opts* opts, int raw, int digital) {
    dsd_audio_params params;
    dsd_audio_output_params_init(opts, &params);
    dsd_audio_stream** const slot[2] = {&opts->audio_raw_out, &opts->audio_out_stream};
    const int role[2] = {raw, digital};
    const char* const name[2] = {"raw audio output", "audio output"};
    for (int pass = STREAM_NEEDED; pass <= STREAM_KEPT; pass++) {
        for (int i = 0; i < 2; i++) {
            if (role[i] != pass) {
                continue;
            }
            *slot[i] = dsd_audio_open_output_stream(opts, &params, i == 0);
            if (*slot[i]) {
                continue;
            }
            if (pass == STREAM_KEPT) {
                LOG_WARN("Audio output: the idle %s audio output did not reopen (%s); the mode's output plays on\n",
                         i == 0 ? "raw" : "digital", dsd_audio_get_error());
                continue;
            }
            LOG_ERROR("Failed to open %s: %s\n", name[i], dsd_audio_get_error());
            if (i == 1 && opts->audio_raw_out) {
                dsd_audio_close(opts->audio_raw_out);
                opts->audio_raw_out = NULL;
            }
            return -1;
        }
    }
    opts->audio_output_async_policy = params.async_output ? 1 : 0;
    return 0;
}

int
openAudioOutput(dsd_opts* opts, const dsd_state* state) {
    return dsd_audio_open_output_streams(opts, dsd_audio_raw_writer(opts, state) ? STREAM_NEEDED : STREAM_SKIP,
                                         dsd_audio_digital_writer(opts) ? STREAM_NEEDED : STREAM_SKIP);
}

/* Open the streams @p want names (raw, digital) into @p got, all or none: one that does not open closes the one this
   opened, and -1 is returned. */
static int
dsd_audio_open_candidates(const dsd_opts* opts, dsd_audio_params* params, const int want[2], dsd_audio_stream* got[2]) {
    got[0] = NULL;
    got[1] = NULL;
    for (int i = 0; i < 2; i++) {
        if (!want[i]) {
            continue;
        }
        got[i] = dsd_audio_open_output_stream(opts, params, i == 0);
        if (!got[i]) {
            LOG_ERROR("Failed to open %s: %s\n", i == 0 ? "raw audio output" : "audio output", dsd_audio_get_error());
            if (got[0]) {
                dsd_audio_close(got[0]);
                got[0] = NULL;
            }
            return -1;
        }
    }
    return 0;
}

int
dsd_audio_open_missing_output(dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return -1;
    }
    const int want[2] = {dsd_audio_raw_writer(opts, state) && !opts->audio_raw_out,
                         dsd_audio_digital_writer(opts) && !opts->audio_out_stream};
    if (!want[0] && !want[1]) {
        return 0;
    }
    dsd_audio_params params;
    dsd_audio_output_params_init(opts, &params);
    /* A stream that plays sets the policy: the new one joins it, and an input-policy reconfigure moves them together. */
    if (opts->audio_out_stream || opts->audio_raw_out) {
        params.async_output = opts->audio_output_async_policy;
    }
    /* Both open before either is installed: one that does not open leaves the output as it was. */
    dsd_audio_stream* got[2];
    if (dsd_audio_open_candidates(opts, &params, want, got) != 0) {
        return -1;
    }
    if (got[0]) {
        opts->audio_raw_out = got[0];
    }
    if (got[1]) {
        opts->audio_out_stream = got[1];
    }
    opts->audio_output_async_policy = params.async_output ? 1 : 0;
    return 0;
}

int
dsd_audio_reopen_output(dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return -1;
    }
    /* The streams the mode writes, plus each one that was open (a stream a scan row, a family switch or a device switch
       opened), so the mode a scan goes back to keeps its sink; a kept one that does not reopen is logged. */
    const int raw = dsd_audio_reopen_role(dsd_audio_raw_writer(opts, state), opts->audio_raw_out != NULL);
    const int digital = dsd_audio_reopen_role(dsd_audio_digital_writer(opts), opts->audio_out_stream != NULL);
    closeAudioOutput(opts);
    return dsd_audio_open_output_streams(opts, raw, digital);
}

int
dsd_audio_switch_output_device(dsd_opts* opts, const char* name) {
    if (!opts || !name) {
        return -1;
    }
    /* A name too long for the output is refused before anything changes, never cut. It is copied first: the caller may
       pass the options' own device name. */
    const size_t len = strlen(name);
    if (len > DSD_AUDIO_DEVICE_NAME_MAX) {
        LOG_ERROR("Audio output device name is longer than %d bytes; the output is unchanged\n",
                  DSD_AUDIO_DEVICE_NAME_MAX);
        return -1;
    }
    char device[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    DSD_MEMCPY(device, name, len + 1U);

    /* Both streams, whatever the mode writes now: the mode a scan row displaced, the M17 receiver or encoder monitor
       under an analog preset, an EDACS session or the -8 monitor each find their sink. They open before the old ones
       close, so a device that does not open changes nothing. */
    dsd_audio_params params;
    dsd_audio_output_params_init(opts, &params);
    params.device = device[0] != '\0' ? device : NULL;
    dsd_audio_stream* raw = dsd_audio_open_raw_output_stream(opts, &params);
    dsd_audio_stream* digital = raw ? dsd_audio_open_digital_output_stream(opts, &params) : NULL;
    if (!raw || !digital) {
        char why[256];
        /* The error store is shared: read before the close below can write it. */
        DSD_SNPRINTF(why, sizeof why, "%s", dsd_audio_get_error());
        if (raw) {
            dsd_audio_close(raw);
        }
        LOG_ERROR("Audio output: %s did not open: %s; the output is unchanged\n",
                  device[0] != '\0' ? device : "the default device", why[0] != '\0' ? why : "no reason given");
        return -1;
    }
    closeAudioOutput(opts);
    opts->audio_raw_out = raw;
    opts->audio_out_stream = digital;
    opts->audio_output_async_policy = params.async_output ? 1 : 0;
    DSD_SNPRINTF(opts->pa_output_idx, sizeof opts->pa_output_idx, "%s", device);
    if (device[0] != '\0') {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "pulse:%s", device);
    } else {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
    }
    opts->audio_out_type = 0;
    return 0;
}

/* A runtime family switch that cannot open its sink leaves that family silent; say so once, not on every switch. */
static int g_ensure_raw_failure_logged;
static int g_ensure_digital_failure_logged;
static int g_ensure_udp_analog_failure_logged;

/* A muted local-device session opens no stream here: unmuting closes and reopens every device sink the current mode
 * needs (openAudioOutput()). */
static int
dsd_audio_ensure_is_device_output(const dsd_opts* opts) {
    return (opts->audio_out == 1 && opts->audio_out_type == 0) ? 1 : 0;
}

/* UDP output opens its sockets muted or not. Unmuting reopens local devices only, so a socket skipped while muted would
 * stay closed for the rest of the session; opening one makes no sound, and the writers send nothing while muted. */
static int
dsd_audio_ensure_is_udp_output(const dsd_opts* opts) {
    return opts->audio_out_type == 8 ? 1 : 0;
}

static int
dsd_audio_ensure_raw_output(dsd_opts* opts) {
    if (opts->audio_raw_out) {
        return 0;
    }
    dsd_audio_params params;
    dsd_audio_output_params_init(opts, &params);
    opts->audio_raw_out = dsd_audio_open_raw_output_stream(opts, &params);
    if (!opts->audio_raw_out) {
        if (!g_ensure_raw_failure_logged) {
            LOG_ERROR("Failed to open raw audio output: %s\n", dsd_audio_get_error());
            g_ensure_raw_failure_logged = 1;
        }
        return -1;
    }
    g_ensure_raw_failure_logged = 0;
    opts->audio_output_async_policy = params.async_output ? 1 : 0;
    return 0;
}

/* With UDP output the analog monitor, an EDACS session and the -8 source monitor go to port + 2. Session start opens
 * that socket only when one of them is on at start. */
static int
dsd_audio_ensure_udp_analog_output(dsd_opts* opts) {
    if (opts->udp_sockfdA != DSD_INVALID_SOCKET) {
        return 0;
    }
    if (dsd_udp_audio_hook_connect_analog(opts) != 0) {
        if (!g_ensure_udp_analog_failure_logged) {
            LOG_ERROR("Failed to open the UDP analog audio output on %s:%d\n", opts->udp_hostname,
                      opts->udp_portno + 2);
            g_ensure_udp_analog_failure_logged = 1;
        }
        return -1;
    }
    g_ensure_udp_analog_failure_logged = 0;
    return 0;
}

/* The sink the raw/analog stream writes to for this output type, if it has one. */
static int
dsd_audio_ensure_raw_sink(dsd_opts* opts) {
    if (dsd_audio_ensure_is_device_output(opts)) {
        return dsd_audio_ensure_raw_output(opts);
    }
    if (dsd_audio_ensure_is_udp_output(opts)) {
        return dsd_audio_ensure_udp_analog_output(opts);
    }
    return 0;
}

int
dsd_audio_ensure_analog_output(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    return dsd_audio_ensure_raw_sink(opts);
}

static int
dsd_audio_ensure_digital_stream(dsd_opts* opts) {
    if (opts->audio_out_stream) {
        return 0;
    }
    dsd_audio_params params;
    dsd_audio_output_params_init(opts, &params);
    opts->audio_out_stream = dsd_audio_open_digital_output_stream(opts, &params);
    if (!opts->audio_out_stream) {
        if (!g_ensure_digital_failure_logged) {
            LOG_ERROR("Failed to open audio output: %s\n", dsd_audio_get_error());
            g_ensure_digital_failure_logged = 1;
        }
        return -1;
    }
    g_ensure_digital_failure_logged = 0;
    opts->audio_output_async_policy = params.async_output ? 1 : 0;
    return 0;
}

int
dsd_audio_ensure_digital_output(dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return -1;
    }
    int rc = 0;
    /* UDP output opened the digital socket at session start whatever the mode; only a local device may lack it. */
    if (dsd_audio_ensure_is_device_output(opts) && dsd_audio_ensure_digital_stream(opts) != 0) {
        rc = -1;
    }
    /* openAudioOutput() and the UDP setup also open the raw sink for an EDACS session and the -8 source monitor. */
    if (dsd_audio_raw_writer(opts, state) && dsd_audio_ensure_raw_sink(opts) != 0) {
        rc = -1;
    }
    return rc;
}

int
dsd_audio_reconfigure_output_for_input_policy(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    if (opts->audio_out != 1 || opts->audio_out_type != 0) {
        return 0;
    }
    if (!opts->audio_out_stream && !opts->audio_out_streamR && !opts->audio_raw_out) {
        return 0;
    }

    int async_policy = dsd_audio_should_use_async_output(opts);
    if (opts->audio_output_async_policy == async_policy) {
        return 0;
    }

    if (opts->audio_output_async_policy == 0) {
        dsd_drain_audio_output(opts);
    }
    /* The same streams again under the new policy. The raw one, when it was open or the monitor writes it, is needed:
       this reads no state to tell an EDACS session's analog voice from an idle stream, so it fails the reopen as it
       always did. The digital one is needed when the mode writes it, and kept when it was only open (a stream an analog
       scan row left): its failure leaves the needed ones playing. */
    const int raw = (opts->audio_raw_out != NULL || opts->monitor_input_audio == 1) ? STREAM_NEEDED : STREAM_SKIP;
    const int digital = dsd_audio_reopen_role(dsd_audio_digital_writer(opts), opts->audio_out_stream != NULL);
    closeAudioOutput(opts);
    if (dsd_audio_open_output_streams(opts, raw, digital) != 0) {
        LOG_ERROR("Failed to reconfigure audio output for input policy\n");
        return -1;
    }
    return 0;
}

int
openAudioInput(dsd_opts* opts) {
    const char* dev = NULL;
    if (opts->pa_input_idx[0] != '\0') {
        dev = opts->pa_input_idx;
    }

    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = opts->pulse_digi_rate_in;
    params.channels = opts->pulse_digi_in_channels;
    params.bits_per_sample = 16;
    params.device = dev;
    params.app_name = (opts->m17encoder == 1) ? "DSD-neo M17" : "DSD-neo";

    opts->audio_in_stream = dsd_audio_open_input(&params);
    if (!opts->audio_in_stream) {
        LOG_ERROR("Failed to open audio input: %s\n", dsd_audio_get_error());
        return -1;
    }
    /* Every Pulse open is a new stream, whatever asked for it (a config switch, the end of a playback, a file that
       ran out): the PCM noise squelch forgets the old stream's references (issue #628), and a watchdog retune posted
       before it drops nothing of it (issue #834). */
    dsd_opts_note_pcm_stream(opts);
    dsd_frame_sync_forget_unflushed_retunes();
    return 0;
}

void
dsd_drain_audio_output(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    /* Only act if audio output is enabled */
    if (opts->audio_out != 1) {
        return;
    }
    /* Audio stream: drain any queued samples */
    if (opts->audio_out_type == 0) {
        if (opts->audio_out_stream) {
            (void)dsd_audio_drain(opts->audio_out_stream);
        }
        if (opts->audio_out_streamR) {
            (void)dsd_audio_drain(opts->audio_out_streamR);
        }
        if (opts->audio_raw_out) {
            (void)dsd_audio_drain(opts->audio_raw_out);
        }
        return;
    }
    /* UDP/STDOUT: nothing meaningful to drain; attempt fsync for file descriptors */
    if (opts->audio_out_type == 1 || opts->audio_out_type == 8) {
        if (opts->audio_out_fd >= 0) {
            (void)dsd_fsync(opts->audio_out_fd);
        }
        return;
    }
}

void
dsd_drain_digital_output(dsd_opts* opts) {
    if (opts && opts->audio_out == 1 && opts->audio_out_type == 0 && opts->audio_out_stream) {
        (void)dsd_audio_drain(opts->audio_out_stream);
    }
}

int
parse_audio_input_string(dsd_opts* opts, const char* input) {
    if (!opts || !input) {
        return -1;
    }
    /* Everything after the one ':' is the device's name, whole: a Pulse source name may itself hold ':'. */
    const char* name = input[0] == ':' ? input + 1 : input;
    if (name[0] == '\0') {
        return 0;
    }
    if (strlen(name) > DSD_AUDIO_DEVICE_NAME_MAX) {
        LOG_ERROR("Audio input device name is longer than %d bytes: %.40s...\n", DSD_AUDIO_DEVICE_NAME_MAX, name);
        return -1;
    }
    DSD_SNPRINTF(opts->pa_input_idx, sizeof opts->pa_input_idx, "%s", name);
    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, "Audio Input Device: %s; ", opts->pa_input_idx);
    DSD_FPRINTF(stderr, "\n");
    return 0;
}

int
parse_audio_output_string(dsd_opts* opts, const char* input) {
    if (!opts || !input) {
        return -1;
    }
    /* Everything after the one ':' is the device's name, whole: a Pulse sink name may itself hold ':'. */
    const char* name = input[0] == ':' ? input + 1 : input;
    if (name[0] == '\0') {
        return 0;
    }
    if (strlen(name) > DSD_AUDIO_DEVICE_NAME_MAX) {
        LOG_ERROR("Audio output device name is longer than %d bytes: %.40s...\n", DSD_AUDIO_DEVICE_NAME_MAX, name);
        return -1;
    }
    DSD_SNPRINTF(opts->pa_output_idx, sizeof opts->pa_output_idx, "%s", name);
    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, "Audio Output Device: %s; ", opts->pa_output_idx);
    DSD_FPRINTF(stderr, "\n");
    return 0;
}

static float
dsd_audio_clamp_pcm16_f32(float sample) {
    if (sample > 32767.0F) {
        return 32767.0F;
    }
    if (sample < -32768.0F) {
        return -32768.0F;
    }
    return sample;
}

/* A voice sample on the int16 scale to 16-bit PCM, rounded to nearest after the clamp. mbelib-neo's own int16 output
   rounds for D-STAR and AMBE+2 as DVSI's decoders do (issue #861); a truncating cast would also turn the sub-step mute
   noise of those codecs into digital silence. */
static short
dsd_audio_pcm16_from_f32(float sample) {
    return (short)lrintf(dsd_audio_clamp_pcm16_f32(sample));
}

/* The reception the slot's frame belongs to: its active call's transmission, which a fade the call state heals keeps
   (a new raw epoch does not cut it), the radio the call comes from, and the protocol family. With no active call, the
   frame names no transmission and no radio. */
static dsd_voice_reception
dsd_voice_reception_of(const dsd_state* state, int slot) {
    dsd_voice_reception r = {0U, 0U, 0};
    dsd_call_snapshot call;
    // The protocol the frame was dispatched under, as dsd_mbe_out_frame_protocol() reads it: YSF and scrambled dPMR
    // decode under a borrowed synctype but stay their own.
    int protocol = state->frame_dispatch_active ? state->frame_dispatch_synctype : state->synctype;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
        r.transmission = dsd_call_snapshot_transmission(&call);
        r.source = call.ota_source_id;
        protocol = call.protocol;
    }
    r.family = dsd_call_state_protocol_family(protocol);
    return r;
}

/* The slot's filter state starts over at a reception boundary: a new transmission on the slot (one nonzero value to
   another) or a frame of another protocol family. Frames before a call is known, and a call's first frames after them,
   keep it, so no step is cut into a running stream. */
static void
dsd_voice_hpf_follow_reception(dsd_state* state, int slot, const dsd_voice_reception* r) {
    dsd_voice_hpf_state* f = &state->voice_hpf[slot];
    const int new_transmission = r->transmission != 0U && f->transmission != 0U && r->transmission != f->transmission;
    const int new_family = r->family != 0 && f->protocol_family != 0 && r->family != f->protocol_family;
    if (new_transmission || new_family) {
        dsd_voice_hpf_reset(state, slot);
    }
    if (r->transmission != 0U) {
        f->transmission = r->transmission;
    }
    if (r->family != 0) {
        f->protocol_family = r->family;
    }
}

dsd_voice_media
dsd_voice_media_of_mbe(int ret, unsigned int flags) {
    if (ret < 0) {
        return DSD_VOICE_MEDIA_NONE;
    }
    if ((flags & MBE_PROCESS_FLAG_TONE) != 0U) {
        return DSD_VOICE_MEDIA_TONE;
    }
    const unsigned int concealed = MBE_PROCESS_FLAG_ERASURE | MBE_PROCESS_FLAG_REPEAT | MBE_PROCESS_FLAG_MUTE
                                   | MBE_PROCESS_FLAG_SILENCE | MBE_PROCESS_FLAG_C0_UNCORRECTABLE
                                   | MBE_PROCESS_FLAG_SOFT_REJECTED;
    return (flags & concealed) != 0U ? DSD_VOICE_MEDIA_CONCEALED : DSD_VOICE_MEDIA_SPEECH;
}

int
dsd_voice_frame_may_learn(const dsd_voice_frame_info* info) {
    return info != NULL && info->media == (uint8_t)DSD_VOICE_MEDIA_SPEECH && info->decodable != 0U
           && info->admitted != 0U;
}

/* The test seam (voice_chain_internal.h): unset in a decoder. */
static dsd_voice_chain_observer_fn g_voice_chain_observer = NULL;
static void* g_voice_chain_observer_ctx = NULL;

void
dsd_voice_chain_set_observer_for_test(dsd_voice_chain_observer_fn fn, void* ctx) {
    g_voice_chain_observer = fn;
    g_voice_chain_observer_ctx = ctx;
}

void
dsd_voice_chain_run(const dsd_opts* opts, dsd_state* state, int slot, float* frame, const dsd_voice_frame_info* info) {
    if (!opts || !state || !frame || slot < 0 || slot > 1) {
        return;
    }
    if (g_voice_chain_observer != NULL) {
        g_voice_chain_observer(g_voice_chain_observer_ctx, slot, frame, info);
    }
    const dsd_voice_reception reception = dsd_voice_reception_of(state, slot);
    dsd_voice_hpf_follow_reception(state, slot, &reception);
    if (opts->use_hpf_d == 1) {
        dsd_voice_hpf_process(state, slot, frame, DSD_VOICE_FRAME_SAMPLES);
    } else {
        dsd_voice_hpf_reset(state, slot);
    }
    dsd_voice_level_run(opts, state, slot, frame, info, &reception);
    for (int n = 0; n < DSD_VOICE_FRAME_SAMPLES; n++) {
        frame[n] = dsd_audio_clamp_pcm16_f32(frame[n]);
    }
}

static void
dsd_audio_emit_upsampled_left(const dsd_opts* opts, dsd_state* state) {
    int n;

    state->audio_out_temp_buf_p = state->audio_out_temp_buf;
    for (n = 0; n < 160; n++) {
        upsample(state, *state->audio_out_temp_buf_p);
        state->audio_out_temp_buf_p++;
        state->audio_out_float_buf_p += 6;
        state->audio_out_idx += 6;
        state->audio_out_idx2 += 6;
    }

    state->audio_out_float_buf_p -= (960 + opts->playoffset);
    for (n = 0; n < 960; n++) {
        const short pcm = dsd_audio_pcm16_from_f32(*state->audio_out_float_buf_p);
        *state->audio_out_float_buf_p = dsd_audio_clamp_pcm16_f32(*state->audio_out_float_buf_p);
        *state->audio_out_buf_p = pcm;
        state->s_lu[n] = pcm;
        state->audio_out_buf_p++;
        state->audio_out_float_buf_p++;
    }
    state->audio_out_float_buf_p += opts->playoffset;
}

static void
dsd_audio_emit_native_left(dsd_state* state) {
    int n;

    state->audio_out_temp_buf_p = state->audio_out_temp_buf;
    for (n = 0; n < 160; n++) {
        const short pcm = dsd_audio_pcm16_from_f32(*state->audio_out_temp_buf_p);
        *state->audio_out_temp_buf_p = dsd_audio_clamp_pcm16_f32(*state->audio_out_temp_buf_p);
        *state->audio_out_buf_p = pcm;
        state->s_l[n] = pcm;
        state->audio_out_buf_p++;
        state->audio_out_temp_buf_p++;
        state->audio_out_idx++;
        state->audio_out_idx2++;
    }
}

void
dsd_voice_stage_short_left(const dsd_opts* opts, dsd_state* state) {
    // This count describes only this frame, even when its predecessor reached no mixer (issue #654).
    state->audio_out_idx = 0;
    if (opts->pulse_digi_rate_out > 8000) {
        dsd_audio_emit_upsampled_left(opts, state);
        return;
    }
    dsd_audio_emit_native_left(state);
}

static void
dsd_audio_emit_upsampled_right(const dsd_opts* opts, dsd_state* state) {
    int n;

    state->audio_out_temp_buf_pR = state->audio_out_temp_bufR;
    for (n = 0; n < 160; n++) {
        upsample(state, *state->audio_out_temp_buf_pR);
        state->audio_out_temp_buf_pR++;
        state->audio_out_float_buf_pR += 6;
        state->audio_out_idxR += 6;
        state->audio_out_idx2R += 6;
    }

    state->audio_out_float_buf_pR -= (960 + opts->playoffsetR);
    for (n = 0; n < 960; n++) {
        const short pcm = dsd_audio_pcm16_from_f32(*state->audio_out_float_buf_pR);
        *state->audio_out_float_buf_pR = dsd_audio_clamp_pcm16_f32(*state->audio_out_float_buf_pR);
        *state->audio_out_buf_pR = pcm;
        state->s_ru[n] = pcm;
        state->audio_out_buf_pR++;
        state->audio_out_float_buf_pR++;
    }
    state->audio_out_float_buf_pR += opts->playoffsetR;
}

static void
dsd_audio_emit_native_right(dsd_state* state) {
    int n;

    state->audio_out_temp_buf_pR = state->audio_out_temp_bufR;
    for (n = 0; n < 160; n++) {
        const short pcm = dsd_audio_pcm16_from_f32(*state->audio_out_temp_buf_pR);
        *state->audio_out_temp_buf_pR = dsd_audio_clamp_pcm16_f32(*state->audio_out_temp_buf_pR);
        *state->audio_out_buf_pR = pcm;
        state->s_r[n] = pcm;
        state->audio_out_buf_pR++;
        state->audio_out_temp_buf_pR++;
        state->audio_out_idxR++;
        state->audio_out_idx2R++;
    }
}

void
dsd_voice_stage_short_right(const dsd_opts* opts, dsd_state* state) {
    if (opts->pulse_digi_rate_out > 8000) {
        dsd_audio_emit_upsampled_right(opts, state);
        return;
    }
    dsd_audio_emit_native_right(state);
}

// Writes the mono (left) frame in audio_out_temp_buf, clamped to 16 bits in place, as one mono block of @p file.
static void
dsd_audio_write_mono_frame_wav(SNDFILE* file, dsd_state* state, const char* context) {
    int n;
    short aout_buf[160];
    short* aout_buf_p;

    aout_buf_p = aout_buf;
    state->audio_out_temp_buf_p = state->audio_out_temp_buf;

    for (n = 0; n < 160; n++) {
        *aout_buf_p = dsd_audio_pcm16_from_f32(*state->audio_out_temp_buf_p);
        *state->audio_out_temp_buf_p = dsd_audio_clamp_pcm16_f32(*state->audio_out_temp_buf_p);
        aout_buf_p++;
        state->audio_out_temp_buf_p++;
    }

    dsd_audio_write_wav_short_block(file, aout_buf, 160, context);
}

void
writeSynthesizedVoice(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !dsd_receive_current_allows(opts, state, state->currentslot)) {
        return;
    }
    dsd_audio_write_mono_frame_wav(opts->wav_out_f, state, "writeSynthesizedVoice");
}

void
dsd_write_mono_voice_to_slot_wav(dsd_opts* opts, dsd_state* state, int slot) {
    if (opts && state && !dsd_receive_current_allows(opts, state, slot)) {
        return;
    }
    if (!opts || !state) {
        return;
    }
    if (slot == 1) {
        dsd_audio_write_mono_frame_wav(opts->wav_out_fR, state, "dsd_write_mono_voice_to_slot_wav slot 2");
    } else {
        dsd_audio_write_mono_frame_wav(opts->wav_out_f, state, "dsd_write_mono_voice_to_slot_wav slot 1");
    }
}

void
writeSynthesizedVoiceR(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !dsd_receive_current_allows(opts, state, 1)) {
        return;
    }
    int n;
    short aout_buf[160];
    short* aout_buf_p;

    aout_buf_p = aout_buf;
    state->audio_out_temp_buf_pR = state->audio_out_temp_bufR;

    for (n = 0; n < 160; n++) {
        *aout_buf_p = dsd_audio_pcm16_from_f32(*state->audio_out_temp_buf_pR);
        *state->audio_out_temp_buf_pR = dsd_audio_clamp_pcm16_f32(*state->audio_out_temp_buf_pR);
        aout_buf_p++;
        state->audio_out_temp_buf_pR++;
    }

    dsd_audio_write_wav_short_block(opts->wav_out_fR, aout_buf, 160, "writeSynthesizedVoiceR");
}

//short Mono to Stereo version for new static .wav files in stereo format for TDMA
void
writeSynthesizedVoiceMS(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !dsd_receive_current_allows(opts, state, state->currentslot)) {
        return;
    }
    int n;
    short aout_buf[160];
    short* aout_buf_p;

    aout_buf_p = aout_buf;
    state->audio_out_temp_buf_p = state->audio_out_temp_buf;

    for (n = 0; n < 160; n++) {
        *aout_buf_p = dsd_audio_pcm16_from_f32(*state->audio_out_temp_buf_p);
        *state->audio_out_temp_buf_p = dsd_audio_clamp_pcm16_f32(*state->audio_out_temp_buf_p);
        aout_buf_p++;
        state->audio_out_temp_buf_p++;
    }

    short ss[320];
    for (n = 0; n < 160; n++) {
        ss[(n * 2) + 0] = aout_buf[n];
        ss[(n * 2) + 1] = aout_buf[n];
    }

    dsd_audio_write_wav_short_block(opts->wav_out_f, ss, 320, "writeSynthesizedVoiceMS");
}

// The legacy short output's pending samples (state->audio_out_idx of them) to the output, then none pending.
static void
dsd_audio_legacy_write_pending(const dsd_opts* opts, dsd_state* state) {
    dsd_output_s16_block(opts, state, state->audio_out_buf_p - state->audio_out_idx, (size_t)state->audio_out_idx, 1);
    state->audio_out_idx = 0;
}

void
// cppcheck-suppress constParameterPointer -- signature fixed by dsd-neo/core/audio.h
playSynthesizedVoice(dsd_opts* opts, dsd_state* state) {

    //don't synthesize voice if slot is turned off
    if (opts->slot1_on == 0) {
        //clear any previously buffered audio
        state->audio_out_float_buf_p = state->audio_out_float_buf + 100;
        state->audio_out_buf_p = state->audio_out_buf + 100;
        DSD_MEMSET(state->audio_out_float_buf, 0, 100 * sizeof(float));
        DSD_MEMSET(state->audio_out_buf, 0, 100 * sizeof(short));
        state->audio_out_idx2 = 0;
        state->audio_out_idx = 0;
        goto end_psv;
    }

    // A muted call's pending samples are dropped, as on every other output path.
    if (dsd_audio_mono_output_muted(opts, state)) {
        state->audio_out_idx = 0;
        goto end_psv;
    }

    if (state->audio_out_idx > opts->delay) {
        // Stamped only when an output below receives the samples: the local stream while open, the raw fd or UDP.
        if (dsd_audio_activity_armed() && dsd_audio_activity_output_plays(opts, opts->audio_out_stream, 1)) {
            dsd_audio_activity_note();
        }
        dsd_audio_legacy_write_pending(opts, state);
    }

end_psv:

    if (state->audio_out_idx2 >= 800000) {
        state->audio_out_float_buf_p = state->audio_out_float_buf + 100;
        state->audio_out_buf_p = state->audio_out_buf + 100;
        DSD_MEMSET(state->audio_out_float_buf, 0, 100 * sizeof(float));
        DSD_MEMSET(state->audio_out_buf, 0, 100 * sizeof(short));
        state->audio_out_idx2 = 0;
    }
}

static void
dsd_audio_release_input_sources(dsd_opts* opts) {
    if (opts->audio_in_file) {
        sf_close(opts->audio_in_file);
        opts->audio_in_file = NULL;
    }
    if (opts->audio_in_file_info) {
        free(opts->audio_in_file_info);
        opts->audio_in_file_info = NULL;
    }
    dsd_pcm_stream_close(opts->audio_in_stdin);
    opts->audio_in_stdin = NULL;
    if (opts->symbolfile) {
        fclose(opts->symbolfile);
        opts->symbolfile = NULL;
    }
    if (opts->tcp_in_ctx) {
        dsd_net_audio_input_hook_tcp_close(opts->tcp_in_ctx);
        opts->tcp_in_ctx = NULL;
    }
    if (opts->udp_in_ctx) {
        dsd_net_audio_input_hook_udp_stop(opts);
    }
    dsd_opts_reset_pcm_input_state(opts);
}

void
closeAudioInDevice(dsd_opts* opts) {
    if (opts == NULL) {
        return;
    }

    closeAudioInput(opts);
    dsd_audio_release_input_sources(opts);
    if (opts->tcp_sockfd != DSD_INVALID_SOCKET) {
        dsd_socket_close(opts->tcp_sockfd);
        opts->tcp_sockfd = DSD_INVALID_SOCKET;
    }
}

void
dsd_audio_reset_symbol_replay_pacing(dsd_state* state) {
    if (!state) {
        return;
    }
    state->use_throttle = 0;
    state->symbol_replay_next_deadline_ns = 0;
}

static SF_INFO*
dsd_audio_alloc_pcm16_mono_info_exact_rate(int sample_rate_hz) {
    SF_INFO* info = calloc(1, sizeof(*info));
    if (!info) {
        return NULL;
    }

    info->samplerate = sample_rate_hz;
    info->channels = 1;
    info->seekable = 0;
    info->format = SF_FORMAT_RAW | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE;
    return info;
}

/* stdin is raw PCM16LE mono at the -s rate, as libsndfile read it before (SF_FORMAT_RAW): never a container, so no
   header is parsed. One reader serves every consumer (issue #667 D12). */
static int
dsd_audio_open_stdin_input(dsd_opts* opts) {
    opts->audio_in_type = AUDIO_IN_STDIN;
    /* A Windows console or serial device has no bounded wait: its read would hold the decoder, and every watchdog tick
       and command with it, for as long as it sends nothing. PCM comes through a pipe or a file. */
    if (dsd_fd_read_unbounded(dsd_fileno(stdin))) {
        LOG_ERROR("Error, stdin is a console or character device: pipe the audio in (program | dsd-neo -i -)\n");
        return -1;
    }
    opts->audio_in_stdin = dsd_pcm_stream_open_fd(dsd_fileno(stdin));
    if (opts->audio_in_stdin == NULL) {
        LOG_ERROR("Error, couldn't open stdin for audio input\n");
        return -1;
    }
    return 0;
}

static int
dsd_audio_open_udp_input(dsd_opts* opts) {
    opts->audio_in_type = AUDIO_IN_UDP;

    if (opts->udp_in_portno == 0) {
        opts->udp_in_portno = 7355;
    }
    if (opts->udp_in_bindaddr[0] == '\0') {
        DSD_SNPRINTF(opts->udp_in_bindaddr, sizeof(opts->udp_in_bindaddr), "%s", "127.0.0.1");
    }

    if (dsd_net_audio_input_hook_udp_start(opts, opts->udp_in_bindaddr, opts->udp_in_portno, opts->wav_sample_rate)
        < 0) {
        DSD_DIAG_FPRINTF(stderr, "Error, couldn't start UDP input on %s:%d\n", opts->udp_in_bindaddr,
                         opts->udp_in_portno);
        return -1;
    }

    DSD_DIAG_FPRINTF(stderr, "Waiting for UDP audio on %s:%d ...\n", opts->udp_in_bindaddr, opts->udp_in_portno);
    return 0;
}

static int
dsd_audio_open_tcp_input(dsd_opts* opts) {
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->tcp_in_ctx = dsd_net_audio_input_hook_tcp_open(opts->tcp_sockfd, opts->wav_sample_rate);
    if (opts->tcp_in_ctx == NULL) {
        LOG_ERROR("Error, couldn't open TCP audio input\n");
        return -1;
    }
    return 0;
}

static int
dsd_audio_select_radio_input(dsd_opts* opts) {
#ifdef USE_RADIO
    opts->audio_in_type = AUDIO_IN_RTL;
    return 1;
#else
    LOG_ERROR("Radio input '%s' requires a build with radio pipeline support.\n", opts->audio_in_dev);
    return -1;
#endif
}

/* An input named with a leading '-': '-' alone is stdin; any other such name is none (issue #1037): -i and a config's
   file_path refuse it, and a file of that name is opened as ./-name, as the input switch asks. 1 opened, -1 not. */
static int
dsd_audio_open_dash_input(dsd_opts* opts) {
    if (strcmp(opts->audio_in_dev, "-") == 0) {
        return (dsd_audio_open_stdin_input(opts) == 0) ? 1 : -1;
    }
    LOG_ERROR("Error: an input name starting with '-' is no input ('-' alone is stdin; write a file as ./-name)\n");
    return -1;
}

static int
dsd_audio_try_open_named_input(dsd_opts* opts) {
    if (opts->audio_in_dev[0] == '-') {
        return dsd_audio_open_dash_input(opts);
    }
    if (dsd_opts_audio_in_dev_is_m17udp_spec(opts->audio_in_dev)) {
        opts->audio_in_type = AUDIO_IN_NULL;
        return 1;
    }
    if (dsd_opts_audio_in_dev_is_udp_spec(opts->audio_in_dev)) {
        return (dsd_audio_open_udp_input(opts) == 0) ? 1 : -1;
    }
    if (dsd_opts_audio_in_dev_is_tcp_spec(opts->audio_in_dev)) {
        return (dsd_audio_open_tcp_input(opts) == 0) ? 1 : -1;
    }
    if (dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)
        || dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev)
        || dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)
        || dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)
        || dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev)
        || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
        return dsd_audio_select_radio_input(opts);
    }
    if (dsd_opts_audio_in_dev_is_pulse_spec(opts->audio_in_dev)) {
        opts->audio_in_type = AUDIO_IN_PULSE;
        return 1;
    }
    return 0;
}

/* libsndfile's handle on the pipe or character device @p path names, as headerless audio described by @p info: on
   POSIX opened once, without following a link, and checked to be such a stream on the descriptor itself
   (dsd_open_stream_device_read()), which libsndfile then reads, so a name replaced after the lookup is never read in
   its place. NULL when it does not open: *@p open_err the system's error when the open itself failed (EINVAL for a
   name that is no such stream), else 0 (libsndfile's failure). */
static SNDFILE*
dsd_audio_sf_open_stream_device(const char* path, SF_INFO* info, int* open_err) {
    *open_err = 0;
#if DSD_PLATFORM_WIN_NATIVE
    return sf_open(path, SFM_READ, info); /* Windows tells no such kinds apart: whatever it is opens headless */
#else
    const int fd = dsd_open_stream_device_read(path);
    if (fd < 0) {
        *open_err = errno != 0 ? errno : EIO;
        return NULL;
    }
    return sf_open_fd(fd, SFM_READ, info, SF_TRUE);
#endif
}

static int
dsd_audio_open_headless_wav_input(dsd_opts* opts, int sample_rate_hz, int include_path_in_error) {
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_in_file_info = dsd_audio_alloc_pcm16_mono_info_exact_rate(sample_rate_hz);
    if (opts->audio_in_file_info == NULL) {
        LOG_ERROR("Error, couldn't allocate memory for audio input\n");
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, errno);
        return -1;
    }

    int open_err = 0;
    opts->audio_in_file = dsd_audio_sf_open_stream_device(opts->audio_in_dev, opts->audio_in_file_info, &open_err);
    if (opts->audio_in_file == NULL && open_err != 0) {
        LOG_ERROR("Error, couldn't open %s: %s\n", opts->audio_in_dev,
                  open_err == EINVAL ? "not a pipe or character device" : strerror(open_err));
        free(opts->audio_in_file_info);
        opts->audio_in_file_info = NULL;
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, open_err);
        return -1;
    }
    if (opts->audio_in_file == NULL) {
        if (include_path_in_error) {
            LOG_ERROR("Error, couldn't open %s with libsndfile: %s\n", opts->audio_in_dev, sf_strerror(NULL));
        } else {
            LOG_ERROR("Error, couldn't open file/pipe with libsndfile: %s\n", sf_strerror(NULL));
        }
        free(opts->audio_in_file_info);
        opts->audio_in_file_info = NULL;
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, errno);
        return -1;
    }
    return 0;
}

void
dsd_audio_enable_bin_symbol_replay(dsd_state* state) {
    if (!state) {
        return;
    }
    state->use_throttle = 1;
    state->symbol_replay_next_deadline_ns = 0;
    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN;
    state->symbol_replay_header_checked = 0;
    state->symbol_replay_has_soft = 0;
}

static int
dsd_audio_open_symbol_input(dsd_opts* opts, dsd_state* state, int symbol_type, const char* label) {
    dsd_stat_t stat_buf;

    if (dsd_stat_path(opts->audio_in_dev, &stat_buf) != 0) {
        LOG_ERROR("Error, couldn't open %s file %s\n", label, opts->audio_in_dev);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, errno);
        return -1;
    }
    if (!dsd_stat_is_regular(&stat_buf)) {
        LOG_ERROR("Error, %s input path is not a regular file: %s\n", label, opts->audio_in_dev);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, errno);
        return -1;
    }

    opts->symbolfile = dsd_fopen_existing_regular_file(opts->audio_in_dev, "rb");
    if (opts->symbolfile == NULL) {
        LOG_ERROR("Error, couldn't open %s file %s\n", label, opts->audio_in_dev);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, errno);
        return -1;
    }

    opts->audio_in_type = symbol_type;
    if (symbol_type == AUDIO_IN_SYMBOL_BIN) {
        dsd_audio_enable_bin_symbol_replay(state);
    }
    return 0;
}

/* What the name given to `-i` is, never following a link at it, into *@p type: 0, or -1 with the failure logged and
   reported when the lookup fails (a name that is not there, or one that cannot be looked at): an error, never an open
   by the name. */
static int
dsd_audio_input_path_type(const dsd_opts* opts, dsd_path_type* type) {
    if (dsd_path_type_nofollow(opts->audio_in_dev, type) != 1) {
        const int err = errno != 0 ? errno : ENOENT;
        LOG_ERROR("Error, couldn't open input file %s: %s\n", opts->audio_in_dev, strerror(err));
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, err);
        return -1;
    }
    return 0;
}

/* Whether @p path, of the no-follow lookup's @p type, is a pipe or character device: the one kind a headless open by
   name is for (another program's stream, which the open waits on for a writer). A file, folder or link never is.
   Windows tells no such kinds apart here: whatever else it is opens headless, as it always has. */
static int
dsd_audio_path_is_stream_device(const char* path, dsd_path_type type) {
    if (type != DSD_PATH_TYPE_OTHER) {
        return 0;
    }
#if DSD_PLATFORM_WIN_NATIVE
    (void)path;
    return 1;
#else
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISCHR(st.st_mode));
#endif
}

/* A file input: the name looked at without following a link (dsd_audio_input_path_type()); a folder, or a FIFO,
   socket or device, is not a file; a regular file, and a symbolic link, go to the checked open, which refuses the link
   saying so. */
static int
dsd_audio_open_fallback_file_input(dsd_opts* opts, dsd_state* state, int old_effective_input_rate) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dsd_audio_input_path_type(opts, &type) != 0) {
        return -1;
    }
    if (type != DSD_PATH_TYPE_FILE && type != DSD_PATH_TYPE_LINK) {
        LOG_ERROR("Error, couldn't open input file %s: not a regular file\n", opts->audio_in_dev);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, EINVAL);
        return -1;
    }

    opts->audio_in_type = AUDIO_IN_WAV;
    const int raw_sample_rate = opts->wav_sample_rate;
    int configured_file_sample_rate = dsd_opts_requested_file_sample_rate(opts);
    int active_sample_rate = configured_file_sample_rate;
    int opened_as_container = 0;
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    if (dsd_audio_open_mono_file_input_ex(opts->audio_in_dev, configured_file_sample_rate, &opts->audio_in_file,
                                          &opts->audio_in_file_info, &active_sample_rate, &opened_as_container, why)
        != 0) {
        const int err = errno;
        if (why != NULL && why->reason[0] != '\0') {
            dsd_audio_log_file_refusal(why, "Error, ", "");
        } else {
            LOG_ERROR("Error, couldn't open input file %s: %s\n", opts->audio_in_dev,
                      why != NULL ? why->error : "out of memory");
        }
        free(why);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, err);
        return -1;
    }
    free(why);

    if (active_sample_rate != opts->wav_sample_rate) {
        if (opened_as_container) {
            LOG_INFO("NOTICE: WAV header sample rate %d Hz overrides configured %d Hz for %s\n", active_sample_rate,
                     configured_file_sample_rate, opts->audio_in_dev);
        }
        dsd_audio_apply_input_sample_rate(opts, state, old_effective_input_rate, active_sample_rate);
    }
    /* A header rate holds for this file only: a switch away from it opens the next PCM input at the raw rate again
       (issue #634). */
    opts->wav_header_replaced_rate =
        (opened_as_container && active_sample_rate != raw_sample_rate) ? raw_sample_rate : 0;
    return 0;
}

/* An M17 .rrc file: headerless audio at 48 kHz whatever its first bytes, opened once through the checked regular-file
   open (a symbolic link refused, saying so), never probed for a header. */
static int
dsd_audio_open_rrc_file_input(dsd_opts* opts) {
    DSD_DIAG_FPRINTF(stderr, "Opening M17 .rrc headless wav file\n");
    opts->audio_in_type = AUDIO_IN_WAV;
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    if (dsd_audio_open_raw_file_input_ex(opts->audio_in_dev, DSD_AUDIO_RRC_SAMPLE_RATE_HZ, &opts->audio_in_file,
                                         &opts->audio_in_file_info, why)
        != 0) {
        const int err = errno;
        if (why != NULL && why->reason[0] != '\0') {
            dsd_audio_log_file_refusal(why, "Error, ", "");
        } else {
            LOG_ERROR("Error, couldn't open %s: %s\n", opts->audio_in_dev, why != NULL ? why->error : "out of memory");
        }
        free(why);
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_FILE, err);
        return -1;
    }
    free(why);
    return 0;
}

/* An M17 .rrc input opened: it runs at 48 kHz whatever the configured raw rate, as the input switch and a config load
   run it, so the active rate and the symbol timing follow, and the raw rate stays the one the next headerless input
   opens at (wav_header_replaced_rate). */
static void
dsd_audio_commit_rrc_rate(dsd_opts* opts, dsd_state* state, int old_effective_input_rate) {
    const int raw_sample_rate = opts->wav_sample_rate;
    if (raw_sample_rate != DSD_AUDIO_RRC_SAMPLE_RATE_HZ) {
        dsd_audio_apply_input_sample_rate(opts, state, old_effective_input_rate, DSD_AUDIO_RRC_SAMPLE_RATE_HZ);
    }
    opts->wav_header_replaced_rate =
        (raw_sample_rate > 0 && raw_sample_rate != DSD_AUDIO_RRC_SAMPLE_RATE_HZ) ? raw_sample_rate : 0;
}

/* A name with no extension, or a .rrc one (@p rrc): looked at without following a link. A pipe or character device
   named directly opens headless, by its name, as another program's stream; anything else is a file (a .rrc file read
   raw, any other probed for its header, dsd_audio_open_fallback_file_input()), a symbolic link refused. A failed
   lookup is an error. */
static int
dsd_audio_open_stream_or_file_input(dsd_opts* opts, dsd_state* state, int rrc, int old_effective_input_rate) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dsd_audio_input_path_type(opts, &type) != 0) {
        return -1;
    }
    if (dsd_audio_path_is_stream_device(opts->audio_in_dev, type)) {
        if (rrc) {
            DSD_DIAG_FPRINTF(stderr, "Opening M17 .rrc headless wav file\n");
        }
        if (dsd_audio_open_headless_wav_input(opts, rrc ? DSD_AUDIO_RRC_SAMPLE_RATE_HZ : opts->wav_sample_rate, rrc)
            != 0) {
            return -1;
        }
        if (rrc) {
            dsd_audio_commit_rrc_rate(opts, state, old_effective_input_rate);
        }
        return 0;
    }
    if (rrc) {
        if (dsd_audio_open_rrc_file_input(opts) != 0) {
            return -1;
        }
        dsd_audio_commit_rrc_rate(opts, state, old_effective_input_rate);
        return 0;
    }
    return dsd_audio_open_fallback_file_input(opts, state, old_effective_input_rate);
}

static int
dsd_audio_open_extension_input(dsd_opts* opts, dsd_state* state, const char* extension, int old_effective_input_rate) {
    if (extension == NULL || strncmp(extension, ".rrc", 4) == 0) {
        /* A regular file with no extension is a file like any other: its header decides how it opens, as a switch to
           it decides, so a WAV named `capture` is never read as headerless audio, header and all. A .rrc file is read
           raw, as a switch and a config load read it. */
        return dsd_audio_open_stream_or_file_input(opts, state, extension != NULL, old_effective_input_rate);
    }
    if (strncmp(extension, ".raw", 4) == 0) {
        return dsd_audio_open_symbol_input(opts, state, AUDIO_IN_SYMBOL_FLT, "raw (float)");
    }
    if (strncmp(extension, ".sym", 4) == 0) {
        return dsd_audio_open_symbol_input(opts, state, AUDIO_IN_SYMBOL_FLT, "sym (float)");
    }
    if (strncmp(extension, ".bin", 4) == 0) {
        return dsd_audio_open_symbol_input(opts, state, AUDIO_IN_SYMBOL_BIN, "bin");
    }
    return dsd_audio_open_fallback_file_input(opts, state, old_effective_input_rate);
}

/* The symbol timing carried to the rate the opened input runs at, from the rate it is recorded at (issue #1027): base
   values, in 48 kHz units, on a session's first open, or what an earlier session on the same state left. The
   configured rate for an input that runs at it (a PCM file, a pipe, stdin, TCP or UDP audio, and a symbol capture,
   whose pacing and rate readout use the same timing), and Pulse's capture rate. A file whose own rate replaced the
   configured one (a WAV header's, a .rrc file's) was carried there as that rate was applied, so nothing is left to do
   for it. A radio input's output rate is known only once its stream has started: the engine converts there. */
static void
dsd_audio_convert_symbol_timing(const dsd_opts* opts, dsd_state* state) {
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
        case AUDIO_IN_WAV:
        case AUDIO_IN_STDIN:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP:
        case AUDIO_IN_SYMBOL_BIN:
        case AUDIO_IN_SYMBOL_FLT: {
            const int rate_hz = dsd_opts_current_input_timing_rate(opts);
            if (rate_hz > 0) {
                dsd_state_rescale_symbol_timing(state, dsd_state_symbol_timing_rate(state), rate_hz);
            }
            break;
        }
        default: break;
    }
}

int
openAudioInDevice(dsd_opts* opts, dsd_state* state) {
    if (opts == NULL || state == NULL) {
        return -1;
    }
    /* The rate the symbol timing is in when the input opens (issue #1027): the rate the state records. A session's
       first open finds base values, in 48 kHz units: no option scaled them for a rate (-s, a config's file rate and
       the setup wizard only set the rate), so a rate the open replaces (a WAV header's, a .rrc file's 48 kHz) costs no
       second rounding. On a state an embedding host uses again it is the rate its last session left the timing at. */
    int old_effective_input_rate = dsd_state_symbol_timing_rate(state);
    int named_input_status;

    dsd_audio_release_input_sources(opts);
    dsd_audio_reset_symbol_replay_pacing(state);
    opts->wav_header_replaced_rate = 0;

    named_input_status = dsd_audio_try_open_named_input(opts);
    if (named_input_status < 0) {
        return -1;
    }
    if (named_input_status == 0) {
        const char* extension = strrchr(opts->audio_in_dev, '.');
        if (dsd_audio_open_extension_input(opts, state, extension, old_effective_input_rate) != 0) {
            return -1;
        }
    }

    dsd_audio_convert_symbol_timing(opts, state);

    if (opts->split == 1) {
        DSD_FPRINTF(stderr, "Audio In Device: %s\n", opts->audio_in_dev);
    } else {
        DSD_FPRINTF(stderr, "Audio In/Out Device: %s\n", opts->audio_in_dev);
    }
    return dsd_audio_reconfigure_output_for_input_policy(opts);
}
