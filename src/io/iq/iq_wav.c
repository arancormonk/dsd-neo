// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Two-channel WAV I/Q recordings (issue #701). The container rules follow EBU Tech 3306 (RF64) for 64-bit sizes and
 * cover the forms SDR software leaves behind: unfinalized streaming files, odd chunks with and without their pad byte,
 * fmt after data, and trailing chunks after data.
 */

#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_wav.h>
#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/iq_types.h"
#include "dsd-neo/platform/platform.h"

static void wav_set_error(char* err_buf, size_t err_buf_size, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 3, 4);

static void
wav_set_error(char* err_buf, size_t err_buf_size, const char* fmt, ...) {
    if (!err_buf || err_buf_size == 0 || !fmt) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(err_buf, err_buf_size, fmt, ap);
    va_end(ap);
    err_buf[err_buf_size - 1] = '\0';
}

static uint16_t
le16(const uint8_t* p) {
    return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

static uint32_t
le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
le64(const uint8_t* p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

int
dsd_iq_wav_sniff(const void* head, size_t len) {
    if (!head || len < DSD_IQ_WAV_SNIFF_BYTES) {
        return DSD_IQ_WAV_SNIFF_NOT_WAV;
    }
    const uint8_t* p = (const uint8_t*)head;
    if (memcmp(p + 8, "WAVE", 4) != 0) {
        return DSD_IQ_WAV_SNIFF_NOT_WAV;
    }
    if (memcmp(p, "RIFF", 4) == 0 || memcmp(p, "RF64", 4) == 0 || memcmp(p, "BW64", 4) == 0) {
        return DSD_IQ_WAV_SNIFF_WAV;
    }
    if (memcmp(p, "RIFX", 4) == 0) {
        return DSD_IQ_WAV_SNIFF_RIFX;
    }
    return DSD_IQ_WAV_SNIFF_NOT_WAV;
}

const char*
dsd_iq_wav_encoding_name(dsd_iq_wav_encoding encoding) {
    switch (encoding) {
        case DSD_IQ_WAV_ENC_U8: return "PCM 8-bit unsigned";
        case DSD_IQ_WAV_ENC_S16: return "PCM 16-bit";
        case DSD_IQ_WAV_ENC_S24: return "PCM 24-bit";
        case DSD_IQ_WAV_ENC_S32: return "PCM 32-bit";
        case DSD_IQ_WAV_ENC_F32: return "IEEE float 32-bit";
        case DSD_IQ_WAV_ENC_F64: return "IEEE float 64-bit";
        default: return "unknown";
    }
}

const char*
dsd_iq_wav_container_name(dsd_iq_wav_container container) {
    switch (container) {
        case DSD_IQ_WAV_CONTAINER_RIFF: return "RIFF";
        case DSD_IQ_WAV_CONTAINER_RF64: return "RF64";
        case DSD_IQ_WAV_CONTAINER_BW64: return "BW64";
        default: return "unknown";
    }
}

const char*
dsd_iq_wav_source_name(dsd_iq_wav_source source) {
    switch (source) {
        case DSD_IQ_WAV_FROM_AUXI: return "auxi chunk";
        case DSD_IQ_WAV_FROM_FILE_NAME: return "file name";
        case DSD_IQ_WAV_FROM_OPTION: return "--iq-replay-freq";
        default: return "none";
    }
}

/* ---- Conversion ------------------------------------------------------------------------------------------------ */

static float
wav_f64_to_f32(const uint8_t* p) {
    const uint64_t bits = le64(p);
    const uint64_t magnitude = bits & 0x7FFFFFFFFFFFFFFFULL;
    const int negative = (bits >> 63) != 0U;
    /* Classified on the bits, before narrowing, so the checks hold under fast-math: exponent all ones is an infinity
       (mantissa 0) or a NaN; positive doubles order as their bit patterns do, so a magnitude above the clamp's bits
       is above the clamp. */
    if ((magnitude >> 52) == 0x7FFU && (magnitude & 0x000FFFFFFFFFFFFFULL) != 0U) {
        return 0.0f;
    }
    double clamp = DSD_IQ_WAV_F64_CLAMP;
    uint64_t clamp_bits = 0;
    DSD_MEMCPY(&clamp_bits, &clamp, sizeof(clamp_bits));
    if (magnitude > clamp_bits) {
        return negative ? (float)-DSD_IQ_WAV_F64_CLAMP : (float)DSD_IQ_WAV_F64_CLAMP;
    }
    double value = 0.0;
    DSD_MEMCPY(&value, &bits, sizeof(value));
    return (float)value;
}

static void
wav_u8_to_f32(const uint8_t* p, size_t n, float* dst) {
    /* The cu8 widen's form (widen_u8_to_f32_bias127()), so a u8 recording carries no DC line. */
    const float inv = 1.0f / 127.5f;
    for (size_t i = 0; i < n; i++) {
        dst[i] = ((float)p[i] - 127.5f) * inv;
    }
}

static void
wav_s16_to_f32(const uint8_t* p, size_t n, float* dst) {
    const float inv = 1.0f / 32768.0f;
    for (size_t i = 0; i < n; i++) {
        dst[i] = (float)(int16_t)le16(p + i * 2U) * inv;
    }
}

static void
wav_s24_to_f32(const uint8_t* p, size_t n, float* dst) {
    const float inv = 1.0f / 8388608.0f;
    for (size_t i = 0; i < n; i++) {
        const uint8_t* s = p + i * 3U;
        uint32_t u = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16);
        int32_t v = (u & 0x800000U) ? (int32_t)(u | 0xFF000000U) : (int32_t)u;
        dst[i] = (float)v * inv;
    }
}

static void
wav_s32_to_f32(const uint8_t* p, size_t n, float* dst) {
    const float inv = 1.0f / 2147483648.0f;
    for (size_t i = 0; i < n; i++) {
        dst[i] = (float)(int32_t)le32(p + i * 4U) * inv;
    }
}

static void
wav_f32_to_f32(const uint8_t* p, size_t n, float* dst) {
    for (size_t i = 0; i < n; i++) {
        const uint32_t bits = le32(p + i * 4U);
        DSD_MEMCPY(&dst[i], &bits, sizeof(float));
    }
}

static void
wav_f64_samples_to_f32(const uint8_t* p, size_t n, float* dst) {
    for (size_t i = 0; i < n; i++) {
        dst[i] = wav_f64_to_f32(p + i * 8U);
    }
}

void
dsd_iq_wav_frames_to_cf32(dsd_iq_wav_encoding encoding, const void* src, size_t frames, float* dst) {
    if (!src || !dst || frames == 0U) {
        return;
    }
    const uint8_t* p = (const uint8_t*)src;
    const size_t n = frames * 2U;
    switch (encoding) {
        case DSD_IQ_WAV_ENC_U8: wav_u8_to_f32(p, n, dst); break;
        case DSD_IQ_WAV_ENC_S16: wav_s16_to_f32(p, n, dst); break;
        case DSD_IQ_WAV_ENC_S24: wav_s24_to_f32(p, n, dst); break;
        case DSD_IQ_WAV_ENC_S32: wav_s32_to_f32(p, n, dst); break;
        case DSD_IQ_WAV_ENC_F32: wav_f32_to_f32(p, n, dst); break;
        case DSD_IQ_WAV_ENC_F64: wav_f64_samples_to_f32(p, n, dst); break;
        default: DSD_MEMSET(dst, 0, n * sizeof(float)); break;
    }
}

/* An IF lane's 32-bit float sample (issue #947), by the rule a 64-bit one already follows (wav_f64_to_f32()): NaN reads
   0, and infinities and magnitudes above DSD_IQ_WAV_F64_CLAMP are clamped to it. Classified on the bits, so the checks
   hold under fast-math. */
static float
wav_if_f32_sample(const uint8_t* p) {
    const uint32_t bits = le32(p);
    const uint32_t magnitude = bits & 0x7FFFFFFFU;
    if ((magnitude >> 23) == 0xFFU) {
        return (magnitude & 0x007FFFFFU) != 0U
                   ? 0.0f
                   : ((bits >> 31) != 0U ? (float)-DSD_IQ_WAV_F64_CLAMP : (float)DSD_IQ_WAV_F64_CLAMP);
    }
    float clamp = (float)DSD_IQ_WAV_F64_CLAMP;
    uint32_t clamp_bits = 0;
    DSD_MEMCPY(&clamp_bits, &clamp, sizeof(clamp_bits));
    if (magnitude > clamp_bits) {
        return (bits >> 31) != 0U ? -clamp : clamp;
    }
    float value = 0.0f;
    DSD_MEMCPY(&value, &bits, sizeof(value));
    return value;
}

/* One sample of @p encoding at @p p as a float: signed PCM by its full scale, floats by the IF contract. */
static float
wav_if_sample(dsd_iq_wav_encoding encoding, const uint8_t* p) {
    float v = 0.0f;
    switch (encoding) {
        case DSD_IQ_WAV_ENC_S16: wav_s16_to_f32(p, 1U, &v); break;
        case DSD_IQ_WAV_ENC_S24: wav_s24_to_f32(p, 1U, &v); break;
        case DSD_IQ_WAV_ENC_S32: wav_s32_to_f32(p, 1U, &v); break;
        case DSD_IQ_WAV_ENC_F32: v = wav_if_f32_sample(p); break;
        case DSD_IQ_WAV_ENC_F64: v = wav_f64_to_f32(p); break;
        case DSD_IQ_WAV_ENC_U8:
        default: v = 0.0f; break;
    }
    return v;
}

static size_t
wav_encoding_bytes(dsd_iq_wav_encoding encoding) {
    switch (encoding) {
        case DSD_IQ_WAV_ENC_U8: return 1U;
        case DSD_IQ_WAV_ENC_S16: return 2U;
        case DSD_IQ_WAV_ENC_S24: return 3U;
        case DSD_IQ_WAV_ENC_S32:
        case DSD_IQ_WAV_ENC_F32: return 4U;
        case DSD_IQ_WAV_ENC_F64: return 8U;
        default: return 0U;
    }
}

void
dsd_iq_wav_frames_to_if_lanes(dsd_iq_wav_encoding encoding, uint16_t channels, const void* src, size_t frames,
                              float* dst) {
    if (!src || !dst || frames == 0U) {
        return;
    }
    const size_t bytes = wav_encoding_bytes(encoding);
    if (bytes == 0U || encoding == DSD_IQ_WAV_ENC_U8 || (channels != 1U && channels != 2U)) {
        DSD_MEMSET(dst, 0, frames * 2U * sizeof(float));
        return;
    }
    const uint8_t* p = (const uint8_t*)src;
    const size_t frame_bytes = bytes * (size_t)channels;
    for (size_t i = 0; i < frames; i++) {
        const uint8_t* f = p + i * frame_bytes;
        const float left = wav_if_sample(encoding, f);
        dst[i * 2U] = left;
        dst[i * 2U + 1U] = channels == 2U ? wav_if_sample(encoding, f + bytes) : left;
    }
}

/* ---- File-name metadata ---------------------------------------------------------------------------------------- */

static int
ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

static int
ends_with_ci(const char* s, size_t len, const char* suffix) {
    const size_t n = strlen(suffix);
    if (len < n) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (ascii_lower((unsigned char)s[len - n + i]) != ascii_lower((unsigned char)suffix[i])) {
            return 0;
        }
    }
    return 1;
}

/* The base name of @p path without a ".wav" extension, in @p out. 0 when it does not fit. */
static int
name_stem(const char* path, char* out, size_t out_size) {
    if (!path || !out || out_size == 0U) {
        return 0;
    }
    const char* base = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    size_t len = strlen(base);
    if (ends_with_ci(base, len, ".wav")) {
        len -= 4U;
    }
    if (len + 1U > out_size) {
        return 0;
    }
    DSD_MEMCPY(out, base, len);
    out[len] = '\0';
    return 1;
}

/* Next '_'-separated token of @p s from *@p pos: its start and length. 0 at the end. */
static int
next_token(const char* s, size_t* pos, const char** tok, size_t* tok_len) {
    size_t i = *pos;
    if (s[i] == '\0') {
        return 0;
    }
    const size_t start = i;
    while (s[i] != '\0' && s[i] != '_') {
        i++;
    }
    *tok = s + start;
    *tok_len = i - start;
    *pos = (s[i] == '_') ? i + 1U : i;
    return 1;
}

static int
is_digit(char c) {
    return c >= '0' && c <= '9';
}

/* The decimal digits of @p tok from *@p pos (up to @p len) as @p out_value, *@p pos past them. 0 when there are none
   or the value overflows. */
static int
parse_whole_digits(const char* tok, size_t len, size_t* pos, uint64_t* out_value) {
    size_t i = *pos;
    uint64_t whole = 0;
    size_t whole_digits = 0;
    while (i < len && is_digit(tok[i])) {
        const uint64_t d = (uint64_t)(tok[i] - '0');
        if (whole > (UINT64_MAX - d) / 10U) {
            return 0;
        }
        whole = whole * 10U + d;
        whole_digits++;
        i++;
    }
    if (whole_digits == 0U) {
        return 0;
    }
    *pos = i;
    *out_value = whole;
    return 1;
}

/* The decimals a frequency unit ("Hz", "kHz", "MHz", any case) scales by, in @p decimals. 0 for any other unit. */
static int
freq_unit_decimals(const char* unit, size_t unit_len, unsigned* decimals) {
    if (unit_len == 2U && ascii_lower((unsigned char)unit[0]) == 'h' && ascii_lower((unsigned char)unit[1]) == 'z') {
        *decimals = 0;
        return 1;
    }
    if (unit_len != 3U || ascii_lower((unsigned char)unit[1]) != 'h' || ascii_lower((unsigned char)unit[2]) != 'z') {
        return 0;
    }
    const int prefix = ascii_lower((unsigned char)unit[0]);
    if (prefix == 'k') {
        *decimals = 3;
        return 1;
    }
    if (prefix == 'm') {
        *decimals = 6;
        return 1;
    }
    return 0;
}

/* A fraction's @p frac_len digits as hertz at @p decimals, in @p out_hz. The digits past the unit's decimals must be
   0: the value is a whole number of hertz. */
static int
freq_fraction_hz(const char* frac, size_t frac_len, unsigned decimals, uint64_t* out_hz) {
    uint64_t frac_hz = 0;
    for (size_t k = 0; k < frac_len; k++) {
        const uint64_t d = (uint64_t)(frac[k] - '0');
        if (k < decimals) {
            frac_hz = frac_hz * 10U + d;
        } else if (d != 0U) {
            return 0;
        }
    }
    for (size_t k = frac_len; k < decimals; k++) {
        frac_hz *= 10U;
    }
    *out_hz = frac_hz;
    return 1;
}

/* `<n>[.<f>](Hz|kHz|MHz)` as a whole number of hertz. */
static int
parse_freq_token(const char* tok, size_t len, uint64_t* out_hz) {
    size_t i = 0;
    uint64_t whole = 0;
    if (!parse_whole_digits(tok, len, &i, &whole)) {
        return 0;
    }
    const char* frac = NULL;
    size_t frac_len = 0;
    if (i < len && tok[i] == '.') {
        i++;
        frac = tok + i;
        while (i < len && is_digit(tok[i])) {
            frac_len++;
            i++;
        }
        if (frac_len == 0U) {
            return 0;
        }
    }
    unsigned decimals = 0;
    if (!freq_unit_decimals(tok + i, len - i, &decimals)) {
        return 0;
    }
    uint64_t scale = 1;
    for (unsigned k = 0; k < decimals; k++) {
        scale *= 10U;
    }
    if (whole > UINT64_MAX / scale) {
        return 0;
    }
    const uint64_t hz = whole * scale;
    uint64_t frac_hz = 0;
    if (!freq_fraction_hz(frac, frac_len, decimals, &frac_hz) || hz > UINT64_MAX - frac_hz) {
        return 0;
    }
    *out_hz = hz + frac_hz;
    return 1;
}

int
dsd_iq_wav_center_from_name(const char* path, uint64_t* out_hz) {
    char stem[1024];
    if (!out_hz || !name_stem(path, stem, sizeof(stem))) {
        return 0;
    }
    size_t pos = 0;
    const char* tok = NULL;
    size_t tok_len = 0;
    int found = 0;
    uint64_t last = 0;
    while (next_token(stem, &pos, &tok, &tok_len)) {
        uint64_t hz = 0;
        if (parse_freq_token(tok, tok_len, &hz)) {
            last = hz;
            found = 1;
        }
    }
    if (!found || last == 0U || last > UINT32_MAX) {
        return 0;
    }
    *out_hz = last;
    return 1;
}

static int
all_digits(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!is_digit(s[i])) {
            return 0;
        }
    }
    return 1;
}

/* YYYY-MM-DDTHH:MM:SSZ from its fields, kept only when it is a real UTC time. */
static int
format_utc(char* out, size_t out_size, unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute,
           unsigned second) {
    if (!out || out_size < DSD_IQ_WAV_START_UTC_SIZE || year > 9999U || month > 99U || day > 99U || hour > 99U
        || minute > 99U || second > 99U) {
        return 0;
    }
    char text[DSD_IQ_WAV_START_UTC_SIZE];
    DSD_SNPRINTF(text, sizeof(text), "%04u-%02u-%02uT%02u:%02u:%02uZ", year, month, day, hour, minute, second);
    int64_t seconds = 0;
    if (dsd_iq_replay_parse_utc_seconds(text, &seconds) != DSD_IQ_OK) {
        return 0;
    }
    DSD_SNPRINTF(out, out_size, "%s", text);
    return 1;
}

static unsigned
digits_value(const char* s, size_t n) {
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        v = v * 10U + (unsigned)(s[i] - '0');
    }
    return v;
}

int
dsd_iq_wav_start_from_name(const char* path, char* out, size_t out_size) {
    char stem[1024];
    if (!out || out_size < DSD_IQ_WAV_START_UTC_SIZE || !name_stem(path, stem, sizeof(stem))) {
        return 0;
    }
    size_t pos = 0;
    const char* prev = NULL;
    size_t prev_len = 0;
    const char* tok = NULL;
    size_t tok_len = 0;
    while (next_token(stem, &pos, &tok, &tok_len)) {
        if (prev && prev_len == 8U && all_digits(prev, 8U) && tok_len == 7U && all_digits(tok, 6U) && tok[6] == 'Z') {
            if (format_utc(out, out_size, digits_value(prev, 4U), digits_value(prev + 4, 2U),
                           digits_value(prev + 6, 2U), digits_value(tok, 2U), digits_value(tok + 2, 2U),
                           digits_value(tok + 4, 2U))) {
                return 1;
            }
        }
        prev = tok;
        prev_len = tok_len;
    }
    return 0;
}

/* ---- Container ------------------------------------------------------------------------------------------------- */

typedef struct {
    FILE* fp;
    const char* path;
    int real_if; /* reading a receiver's real IF recording: 1 or 2 channels, no 8-bit samples (issue #947) */
    uint64_t file_size;
    uint64_t walk_end;
    uint64_t container_end; /* 8 + the RIFF or ds64 size; UINT64_MAX for a RIFF that runs to the end of the file */
    int rf64;
    int riff_open; /* a RIFF whose size is 0, 0xFFFFFFFF or past the file */
    uint64_t ds64_data_size;
    int have_fmt;
    uint8_t fmt[40];
    uint32_t fmt_size;
    int have_data;
    uint64_t data_offset;
    uint64_t data_size;
    uint64_t declared_data_bytes;
    int unfinalized;
    int have_auxi_center;
    uint64_t auxi_center_hz;
    int have_auxi_start;
    char auxi_start[DSD_IQ_WAV_START_UTC_SIZE];
} wav_walk;

static int
read_at(FILE* fp, uint64_t offset, void* buf, size_t n) {
    if (offset > (uint64_t)INT64_MAX || dsd_fseek64(fp, (int64_t)offset, SEEK_SET) != 0) {
        return -1;
    }
    return fread(buf, 1, n, fp) == n ? 0 : -1;
}

static int
id_is(const uint8_t* id, const char* want) {
    return memcmp(id, want, 4) == 0;
}

static int
id_is_ascii(const uint8_t* id) {
    for (int i = 0; i < 4; i++) {
        if (id[i] < 0x20U || id[i] > 0x7EU) {
            return 0;
        }
    }
    return 1;
}

/* Whether a chunk header can start at @p pos: a printable id, and a body inside the walk (a data chunk may run past
 * it: a truncated recording). */
static int
header_valid_at(const wav_walk* w, uint64_t pos) {
    if (pos > w->walk_end || w->walk_end - pos < 8U) {
        return 0;
    }
    uint8_t hdr[8];
    if (read_at(w->fp, pos, hdr, sizeof(hdr)) != 0 || !id_is_ascii(hdr)) {
        return 0;
    }
    if (id_is(hdr, "data")) {
        return 1;
    }
    return (uint64_t)le32(hdr + 4) <= w->walk_end - pos - 8U;
}

static void
wav_read_auxi(wav_walk* w, uint64_t body, uint64_t size) {
    uint8_t aux[36];
    DSD_MEMSET(aux, 0, sizeof(aux));
    const size_t n = size < sizeof(aux) ? (size_t)size : sizeof(aux);
    if (n < 16U || read_at(w->fp, body, aux, n) != 0) {
        return;
    }
    /* SYSTEMTIME StartTime: wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds. Taken as UTC.
       SYSTEMTIME starts at 1601; an earlier year (0 in a writer that left it unset) records no time. */
    if (!w->have_auxi_start && le16(aux) >= 1601U
        && format_utc(w->auxi_start, sizeof(w->auxi_start), le16(aux), le16(aux + 2), le16(aux + 6), le16(aux + 8),
                      le16(aux + 10), le16(aux + 12))) {
        w->have_auxi_start = 1;
    }
    /* After StartTime and StopTime, the centre frequency in Hz. */
    if (n >= 36U && !w->have_auxi_center) {
        const uint32_t hz = le32(aux + 32);
        if (hz != 0U) {
            w->auxi_center_hz = hz;
            w->have_auxi_center = 1;
        }
    }
}

/* The data chunk at @p body with header size @p size32. Sets the size the walk steps over; *@p stop ends the walk. */
static void
wav_take_data(wav_walk* w, uint64_t body, uint32_t size32, uint64_t* step, int* stop) {
    *stop = 0;
    if (w->rf64 && size32 == 0xFFFFFFFFU) {
        w->data_size = w->ds64_data_size;
        w->declared_data_bytes = w->ds64_data_size;
    } else if (!w->rf64 && w->riff_open && (size32 == 0U || size32 == 0xFFFFFFFFU)) {
        /* An unfinalized RIFF, when data is its last chunk: a size of 0 with a chunk header right after it is an empty
           data chunk instead. 0xFFFFFFFF leaves no way to find a later chunk. */
        if (size32 == 0U && header_valid_at(w, body)) {
            w->data_size = 0;
            w->declared_data_bytes = 0;
        } else {
            w->unfinalized = 1;
            w->declared_data_bytes = size32;
            w->data_size = w->file_size > body ? w->file_size - body : 0U;
            *stop = 1;
        }
    } else {
        w->data_size = size32;
        w->declared_data_bytes = size32;
    }
    w->have_data = 1;
    w->data_offset = body;
    *step = w->data_size;
}

/* RF64/BW64: the ds64 chunk that must come first, and the walk's end from its RIFF size. */
static int
wav_read_ds64(wav_walk* w, char* err_buf, size_t err_buf_size) {
    uint8_t hdr[8];
    uint8_t body[24];
    if (read_at(w->fp, 12, hdr, sizeof(hdr)) != 0 || !id_is(hdr, "ds64")) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': an RF64/BW64 file must start with a ds64 chunk", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    if (le32(hdr + 4) < 24U || read_at(w->fp, 20, body, sizeof(body)) != 0) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the ds64 chunk is too short", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    const uint64_t riff_size = le64(body);
    w->ds64_data_size = le64(body + 8);
    w->container_end = riff_size <= UINT64_MAX - 8U ? 8U + riff_size : UINT64_MAX;
    w->walk_end = w->container_end < w->file_size ? w->container_end : w->file_size;
    return DSD_IQ_OK;
}

/* Where the walk goes after a chunk whose body ends at @p next: the padded position when its size is odd, unless that
 * cannot be a chunk header and the unpadded one can (a writer that left the pad byte out). */
static uint64_t
wav_next_chunk(const wav_walk* w, uint64_t next, uint64_t size) {
    if ((size & 1U) == 0U || next == UINT64_MAX) {
        return next;
    }
    const uint64_t padded = next + 1U;
    if (header_valid_at(w, padded)) {
        return padded;
    }
    if (header_valid_at(w, next)) {
        return next;
    }
    return padded;
}

/* The first fmt chunk, at @p body with header size @p size32: its first 40 bytes, kept for wav_parse_fmt(). */
static int
wav_take_fmt(wav_walk* w, uint64_t body, uint32_t size32, char* err_buf, size_t err_buf_size) {
    if (w->have_fmt) {
        return DSD_IQ_OK;
    }
    w->fmt_size = size32;
    DSD_MEMSET(w->fmt, 0, sizeof(w->fmt));
    const size_t n = size32 < sizeof(w->fmt) ? (size_t)size32 : sizeof(w->fmt);
    if (n < 16U || read_at(w->fp, body, w->fmt, n) != 0) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the fmt chunk is too short (%u bytes)", w->path,
                      (unsigned)size32);
        return DSD_IQ_ERR_INVALID_META;
    }
    w->have_fmt = 1;
    return DSD_IQ_OK;
}

/* A finished walk's verdict: it must have found a fmt chunk and a data chunk. */
static int
wav_walk_found_chunks(const wav_walk* w, char* err_buf, size_t err_buf_size) {
    if (!w->have_fmt) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': no fmt chunk", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    if (!w->have_data) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': no data chunk", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    return DSD_IQ_OK;
}

static int
wav_walk_chunks(wav_walk* w, char* err_buf, size_t err_buf_size) {
    uint64_t pos = 12;
    for (unsigned count = 0; count < DSD_IQ_WAV_MAX_CHUNKS; count++) {
        if (pos > w->walk_end || w->walk_end - pos < 8U) {
            break;
        }
        uint8_t hdr[8];
        if (read_at(w->fp, pos, hdr, sizeof(hdr)) != 0 || !id_is_ascii(hdr)) {
            break;
        }
        const uint32_t size32 = le32(hdr + 4);
        const uint64_t body = pos + 8U;
        uint64_t step = size32;
        int stop = 0;
        if (id_is(hdr, "fmt ")) {
            const int rc = wav_take_fmt(w, body, size32, err_buf, err_buf_size);
            if (rc != DSD_IQ_OK) {
                return rc;
            }
        } else if (id_is(hdr, "data")) {
            if (w->have_data) {
                break;
            }
            wav_take_data(w, body, size32, &step, &stop);
        } else if (id_is(hdr, "auxi")) {
            wav_read_auxi(w, body, size32);
        }
        if (stop || step > UINT64_MAX - body) {
            break;
        }
        const uint64_t next = body + step;
        if (next >= w->walk_end) {
            break;
        }
        pos = wav_next_chunk(w, next, step);
    }
    return wav_walk_found_chunks(w, err_buf, err_buf_size);
}

/* KSDATAFORMAT_SUBTYPE_PCM and _IEEE_FLOAT after their first two bytes (the format tag). */
static const uint8_t kSubformatGuidTail[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
                                               0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

/* WAVE_FORMAT_EXTENSIBLE: the subformat's tag in *@p tag and its valid bits in *@p valid_bits, for a @p bits-bit
   container. */
static int
wav_fmt_extensible(const wav_walk* w, uint16_t bits, uint16_t* tag, uint16_t* valid_bits, char* err_buf,
                   size_t err_buf_size) {
    const uint8_t* f = w->fmt;
    if (w->fmt_size < 40U || le16(f + 16) < 22U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the EXTENSIBLE fmt chunk is too short", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    *valid_bits = le16(f + 18);
    const uint16_t sub = le16(f + 24);
    if ((sub != 1U && sub != 3U) || memcmp(f + 26, kSubformatGuidTail, sizeof(kSubformatGuidTail)) != 0) {
        wav_set_error(err_buf, err_buf_size,
                      "WAV '%s': unsupported EXTENSIBLE subformat (replay reads PCM and IEEE float)", w->path);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    if (*valid_bits == 0U || *valid_bits > bits) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': %u valid bits in a %u-bit sample", w->path,
                      (unsigned)*valid_bits, (unsigned)bits);
        return DSD_IQ_ERR_INVALID_META;
    }
    *tag = sub;
    return DSD_IQ_OK;
}

/* The sample encoding of format tag @p tag (PCM or IEEE float) at @p bits bits, in @p info. */
static int
wav_fmt_encoding(const wav_walk* w, uint16_t tag, uint16_t bits, dsd_iq_wav_info* info, char* err_buf,
                 size_t err_buf_size) {
    if (tag == 1U) {
        switch (bits) {
            case 8: info->encoding = DSD_IQ_WAV_ENC_U8; return DSD_IQ_OK;
            case 16: info->encoding = DSD_IQ_WAV_ENC_S16; return DSD_IQ_OK;
            case 24: info->encoding = DSD_IQ_WAV_ENC_S24; return DSD_IQ_OK;
            case 32: info->encoding = DSD_IQ_WAV_ENC_S32; return DSD_IQ_OK;
            default:
                wav_set_error(err_buf, err_buf_size,
                              "WAV '%s': unsupported PCM sample size %u bits (replay reads 8, 16, 24 and 32)", w->path,
                              (unsigned)bits);
                return DSD_IQ_ERR_UNSUPPORTED_FMT;
        }
    }
    if (tag == 3U) {
        if (bits == 32U) {
            info->encoding = DSD_IQ_WAV_ENC_F32;
            return DSD_IQ_OK;
        }
        if (bits == 64U) {
            info->encoding = DSD_IQ_WAV_ENC_F64;
            return DSD_IQ_OK;
        }
        wav_set_error(err_buf, err_buf_size, "WAV '%s': unsupported float sample size %u bits (replay reads 32 and 64)",
                      w->path, (unsigned)bits);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    wav_set_error(err_buf, err_buf_size,
                  "WAV '%s': unsupported format tag 0x%04X (replay reads PCM, IEEE float and EXTENSIBLE)", w->path,
                  (unsigned)tag);
    return DSD_IQ_ERR_UNSUPPORTED_FMT;
}

/* The frame layout an IF recording takes: 1 or 2 channels of more than 8 valid bits (issue #947). An 8-bit recording,
   or 8 valid bits padded into a wider sample, keeps too little of a weak signal beside the noise to be worth reading;
   a 12-bit converter's samples in a 16-bit container are read. */
static int
wav_fmt_layout_real_if(const wav_walk* w, uint16_t channels, uint16_t bits, char* err_buf, size_t err_buf_size) {
    if (channels != 1U && channels != 2U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s' has %u channels: an IF recording has 1 or 2", w->path,
                      (unsigned)channels);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    if (bits <= 8U) {
        wav_set_error(
            err_buf, err_buf_size,
            "WAV '%s': %u-bit samples; an IF recording is read at more than 8 bits (16, 24 or 32, or as float)",
            w->path, (unsigned)bits);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    return DSD_IQ_OK;
}

/* The frame layout I/Q replay reads: 2 channels of @p bits bits in a @p block_align-byte frame, at a rate above 0 (an IF
   recording: 1 or 2 channels). */
static int
wav_fmt_layout(const wav_walk* w, uint16_t channels, uint16_t bits, uint16_t valid_bits, uint16_t block_align,
               uint32_t rate, char* err_buf, size_t err_buf_size) {
    if (w->real_if) {
        const int rc = wav_fmt_layout_real_if(w, channels, valid_bits, err_buf, err_buf_size);
        if (rc != DSD_IQ_OK) {
            return rc;
        }
    } else if (channels == 1U) {
        wav_set_error(err_buf, err_buf_size,
                      "WAV '%s' has 1 channel: I/Q replay needs 2 (I, then Q); decode an audio WAV with -i '%s'",
                      w->path, w->path);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    if (!w->real_if && channels != 2U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s' has %u channels: I/Q replay needs exactly 2 (I, then Q)",
                      w->path, (unsigned)channels);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    if ((unsigned)block_align != (unsigned)channels * (unsigned)bits / 8U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': block align %u does not match %u channel%s of %u bits", w->path,
                      (unsigned)block_align, (unsigned)channels, channels == 1U ? "" : "s", (unsigned)bits);
        return DSD_IQ_ERR_INVALID_META;
    }
    if (rate == 0U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the sample rate is 0", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    return DSD_IQ_OK;
}

static int
wav_parse_fmt(const wav_walk* w, dsd_iq_wav_info* info, char* err_buf, size_t err_buf_size) {
    const uint8_t* f = w->fmt;
    uint16_t tag = le16(f);
    const uint16_t channels = le16(f + 2);
    const uint32_t rate = le32(f + 4);
    const uint16_t block_align = le16(f + 12);
    const uint16_t bits = le16(f + 14);
    uint16_t valid_bits = bits;
    info->format_tag = tag;
    int rc = DSD_IQ_OK;
    if (tag == 0xFFFEU) {
        rc = wav_fmt_extensible(w, bits, &tag, &valid_bits, err_buf, err_buf_size);
    }
    if (rc == DSD_IQ_OK) {
        rc = wav_fmt_encoding(w, tag, bits, info, err_buf, err_buf_size);
    }
    if (rc == DSD_IQ_OK) {
        rc = wav_fmt_layout(w, channels, bits, valid_bits, block_align, rate, err_buf, err_buf_size);
    }
    if (rc != DSD_IQ_OK) {
        return rc;
    }
    info->channels = channels;
    info->bits_per_sample = bits;
    info->valid_bits = valid_bits;
    info->block_align = block_align;
    info->sample_rate_hz = rate;
    return DSD_IQ_OK;
}

/* The data bytes the header gives: the declared size, cut at the container's end; unbounded when unfinalized. */
static uint64_t
wav_header_data_bytes(const dsd_iq_wav_info* info) {
    uint64_t limit = info->unfinalized ? UINT64_MAX : info->declared_data_bytes;
    const uint64_t in_container =
        info->container_end > info->data_offset ? info->container_end - info->data_offset : 0U;
    return in_container < limit ? in_container : limit;
}

uint64_t
dsd_iq_wav_data_bytes_in_file(const dsd_iq_wav_info* info, uint64_t file_size, int* out_truncated) {
    if (!info) {
        return 0;
    }
    const uint64_t avail = file_size > info->data_offset ? file_size - info->data_offset : 0U;
    const uint64_t limit = wav_header_data_bytes(info);
    if (out_truncated) {
        *out_truncated = !info->unfinalized && limit > avail;
    }
    return limit < avail ? limit : avail;
}

int
dsd_iq_wav_frames_in_file(const dsd_iq_wav_info* info, uint64_t file_size, uint64_t* out_frames, int* out_truncated) {
    if (!info || !out_frames || info->block_align == 0U) {
        return DSD_IQ_ERR_INVALID_ARG;
    }
    int truncated = 0;
    const uint64_t raw = dsd_iq_wav_data_bytes_in_file(info, file_size, &truncated);
    *out_frames = raw / info->block_align;
    if (out_truncated) {
        *out_truncated = truncated;
    }
    return DSD_IQ_OK;
}

static int
wav_open_and_size(const char* path, FILE** out_fp, uint64_t* out_size, char* err_buf, size_t err_buf_size) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': cannot open: %s", path, strerror(errno));
        return DSD_IQ_ERR_IO;
    }
    dsd_stat_t st;
    if (dsd_fstat(dsd_fileno(fp), &st) != 0 || st.st_size < 0) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': cannot read its size: %s", path, strerror(errno));
        fclose(fp);
        return DSD_IQ_ERR_IO;
    }
    *out_fp = fp;
    *out_size = (uint64_t)st.st_size;
    return DSD_IQ_OK;
}

static int
wav_read_header(wav_walk* w, dsd_iq_wav_info* info, char* err_buf, size_t err_buf_size) {
    uint8_t head[DSD_IQ_WAV_SNIFF_BYTES];
    if (w->file_size < sizeof(head) || read_at(w->fp, 0, head, sizeof(head)) != 0) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': too short for a WAV header", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    const int sniff = dsd_iq_wav_sniff(head, sizeof(head));
    if (sniff == DSD_IQ_WAV_SNIFF_RIFX) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': big-endian RIFX files are not supported", w->path);
        return DSD_IQ_ERR_UNSUPPORTED_FMT;
    }
    if (sniff != DSD_IQ_WAV_SNIFF_WAV) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': not a RIFF, RF64 or BW64 WAVE file", w->path);
        return DSD_IQ_ERR_INVALID_META;
    }
    if (memcmp(head, "RIFF", 4) == 0) {
        info->container = DSD_IQ_WAV_CONTAINER_RIFF;
        const uint32_t riff_size = le32(head + 4);
        if (riff_size == 0U || riff_size == 0xFFFFFFFFU || 8U + (uint64_t)riff_size > w->file_size) {
            w->riff_open = 1;
            w->container_end = UINT64_MAX;
            w->walk_end = w->file_size;
        } else {
            w->container_end = 8U + (uint64_t)riff_size;
            w->walk_end = w->container_end;
        }
        return DSD_IQ_OK;
    }
    info->container = memcmp(head, "RF64", 4) == 0 ? DSD_IQ_WAV_CONTAINER_RF64 : DSD_IQ_WAV_CONTAINER_BW64;
    w->rf64 = 1;
    return wav_read_ds64(w, err_buf, err_buf_size);
}

static void
wav_apply_metadata(const wav_walk* w, const char* path, dsd_iq_wav_info* info) {
    if (w->have_auxi_center) {
        info->center_frequency_hz = w->auxi_center_hz;
        info->center_source = DSD_IQ_WAV_FROM_AUXI;
    } else if (!w->real_if && dsd_iq_wav_center_from_name(path, &info->center_frequency_hz)) {
        /* Not for an IF recording (issue #947): a frequency in its name (..._12kHz.wav) names the IF, not the
           receiver's tuned frequency. */
        info->center_source = DSD_IQ_WAV_FROM_FILE_NAME;
    }
    if (w->have_auxi_start) {
        DSD_SNPRINTF(info->start_utc, sizeof(info->start_utc), "%s", w->auxi_start);
        info->start_source = DSD_IQ_WAV_FROM_AUXI;
    } else if (dsd_iq_wav_start_from_name(path, info->start_utc, sizeof(info->start_utc))) {
        info->start_source = DSD_IQ_WAV_FROM_FILE_NAME;
    }
}

static int
wav_read_info(const char* path, int real_if, dsd_iq_wav_info* out, char* err_buf, size_t err_buf_size) {
    if (!path || !out) {
        return DSD_IQ_ERR_INVALID_ARG;
    }
    wav_walk w;
    DSD_MEMSET(&w, 0, sizeof(w));
    w.path = path;
    w.real_if = real_if;
    int rc = wav_open_and_size(path, &w.fp, &w.file_size, err_buf, err_buf_size);
    if (rc != DSD_IQ_OK) {
        return rc;
    }
    dsd_iq_wav_info info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.file_size = w.file_size;
    rc = wav_read_header(&w, &info, err_buf, err_buf_size);
    if (rc == DSD_IQ_OK) {
        rc = wav_walk_chunks(&w, err_buf, err_buf_size);
    }
    fclose(w.fp);
    if (rc != DSD_IQ_OK) {
        return rc;
    }
    rc = wav_parse_fmt(&w, &info, err_buf, err_buf_size);
    if (rc != DSD_IQ_OK) {
        return rc;
    }
    if (!w.unfinalized && w.declared_data_bytes == 0U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the data chunk is empty (no I/Q frames)", path);
        return DSD_IQ_ERR_ALIGNMENT;
    }
    info.data_offset = w.data_offset;
    info.declared_data_bytes = w.declared_data_bytes;
    info.unfinalized = w.unfinalized;
    info.container_end = w.container_end;
    info.container_clamped =
        !w.unfinalized && (w.container_end <= w.data_offset || w.container_end - w.data_offset < w.declared_data_bytes);
    (void)dsd_iq_wav_frames_in_file(&info, w.file_size, &info.frames, &info.truncated);
    if (info.frames == 0U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': the data chunk holds no whole I/Q frame", path);
        return DSD_IQ_ERR_ALIGNMENT;
    }
    if (info.frames > UINT64_MAX / 8U) {
        wav_set_error(err_buf, err_buf_size, "WAV '%s': too many frames", path);
        return DSD_IQ_ERR_INVALID_META;
    }
    info.effective_data_bytes = info.frames * info.block_align;
    wav_apply_metadata(&w, path, &info);
    *out = info;
    return DSD_IQ_OK;
}

int
dsd_iq_wav_read_info(const char* path, dsd_iq_wav_info* out, char* err_buf, size_t err_buf_size) {
    return wav_read_info(path, 0, out, err_buf, err_buf_size);
}

int
dsd_iq_wav_read_info_real_if(const char* path, dsd_iq_wav_info* out, char* err_buf, size_t err_buf_size) {
    return wav_read_info(path, 1, out, err_buf, err_buf_size);
}
