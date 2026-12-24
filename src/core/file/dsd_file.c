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

#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/analog_mode.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/bp.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/core/wav_recording.h>
#include <dsd-neo/crypto/aes.h>
#include <dsd-neo/crypto/des.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/nxdn_keystream.h>
#include <dsd-neo/crypto/rc4.h>
#include <dsd-neo/fec/dmr_late_entry.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/nonce.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/protocol/p25/p25p1_const.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <errno.h>
#include <limits.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../mbe_result_context.h"
#include "../util/call_state_internal.h"
#include "dsd-neo/core/dibit.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "mbe_file_internal.h"
#include "sdrtrunk_test_support.h"
#include "staged_text_internal.h"
#include "symbol_capture_test_support.h"
#include "wav_journal.h"
#include "wav_segment.h"
#include "wav_size_test_support.h"

void
saveImbe4400Data(dsd_opts* opts, const dsd_state* state, const char* imbe_d) {
    int i, j, k;
    unsigned char err;

    err = (unsigned char)state->errs2;
    fputc(err, opts->mbe_out_f);

    k = 0;
    for (i = 0; i < 11; i++) {
        unsigned char b = 0;

        for (j = 0; j < 8; j++) {
            b = b << 1;
            b = b + imbe_d[k];
            k++;
        }
        fputc(b, opts->mbe_out_f);
    }
}

static int
clamp_count(int count, int max) {
    return count < 0 ? 0 : (count > max ? max : count);
}

/* The context byte of an .imc record for a frame synthesized with @p result. The C0 and C4 counts are kept only when
   the synthesis had both (a keystream that changed the frame's bits strips them, dsd_mbe_strip_imbe_context_if_changed(),
   and the frame is judged by its total); a C0 count past its field stays "2 or more", which is all mbelib-neo asks. */
static unsigned
imbe_context_byte(const mbe_process_result* result) {
    unsigned c = 0U;
    if ((result->flags & MBE_PROCESS_FLAG_SOFT_INPUT) != 0U) {
        c |= DSD_MBE_IMC_SOFT;
    }
    if ((result->flags & MBE_PROCESS_FLAG_PROVOICE) != 0U) {
        c |= DSD_MBE_IMC_PROVOICE;
    }
    const unsigned context = MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID;
    if ((result->flags & context) == context) {
        c |= DSD_MBE_IMC_CONTEXT | (unsigned)clamp_count(result->c0_errors, DSD_MBE_IMC_C0_MAX);
        if (result->c4_errors != 0) {
            c |= DSD_MBE_IMC_C4;
        }
    }
    return c;
}

/* One .imc record: the total, the frame's eleven bytes, the context byte. From @p result when the caller has the
   frame's; else state's total and no context. */
static void
save_imbe_context_record(FILE* f, const dsd_state* state, const char* imbe_d, const mbe_process_result* result) {
    const int total = clamp_count(result != NULL ? result->total_errors : state->errs2, DSD_MBE_IMC_TOTAL_MAX);
    fputc((unsigned char)total, f);
    int k = 0;
    for (int i = 0; i < 11; i++) {
        unsigned char b = 0;
        for (int j = 0; j < 8; j++) {
            b = (unsigned char)((b << 1) + imbe_d[k]);
            k++;
        }
        fputc(b, f);
    }
    fputc((unsigned char)(result != NULL ? imbe_context_byte(result) : 0U), f);
}

/* One AMBE record: the error byte, six packed bytes, then the final bit in a byte of its own. @p tail_marks (the
   DSD_MBE_AMB_TAIL_* marks, DSD_MBE_AMB_TAIL_MARKED among them) go in that byte above the bit; 0 writes the byte as
   it always was, the frame's last cell whole. */
static void
save_ambe_record(FILE* f, int errors, const char* ambe_d, unsigned tail_marks) {
    fputc((unsigned char)(errors < 0 ? 0 : errors), f);
    int k = 0;
    for (int i = 0; i < 6; i++) {
        unsigned char b = 0;
        for (int j = 0; j < 8; j++) {
            b = (unsigned char)((b << 1) + ambe_d[k]);
            k++;
        }
        fputc(b, f);
    }
    if (tail_marks != 0U) {
        fputc((unsigned char)(((unsigned)ambe_d[48] & DSD_MBE_AMB_TAIL_BIT) | tail_marks), f);
    } else {
        fputc((unsigned char)ambe_d[48], f);
    }
}

/* An AMBE 2450 record's error byte packs the frame's C0 error count and total behind DSD_MBE_AMB_ERR_FLAG: replay
   restores the C0 count as C0 context, so a frame repeats as it did live (4, uncorrectable), and the total for
   mbelib's error rate, which mutes a long noisy stream as it did live. mbelib-neo's totals count parity bits;
   replaying one alone through mbelib's no-context rule (more than 3) would repeat frames the channel decoder
   corrected. A byte without the flag is a total: a frame decoded without C0 context, older captures, other tools.
   The counts are not all a replay needs: a soft-decision frame can be rejected with nothing counted against it, which
   the record's last byte says (DSD_MBE_AMB_TAIL_REJECTED, ambe_tail_marks()). */
static int
pack_ambe_errors(int c0, int total) {
    return (int)(DSD_MBE_AMB_ERR_FLAG | ((unsigned)clamp_count(c0, DSD_MBE_AMB_ERR_C0_MAX) << DSD_MBE_AMB_ERR_C0_SHIFT)
                 | (unsigned)clamp_count(total, DSD_MBE_AMB_ERR_TOTAL_MAX));
}

void
saveAmbe2450Data(dsd_opts* opts, const dsd_state* state, const char* ambe_d) {
    save_ambe_record(opts->mbe_out_f, pack_ambe_errors(state->errs, state->errs2), ambe_d, 0U);
}

void
saveAmbe2450DataR(dsd_opts* opts, const dsd_state* state, const char* ambe_d) {
    save_ambe_record(opts->mbe_out_fR, pack_ambe_errors(state->errsR, state->errs2R), ambe_d, 0U);
}

/* The marks an AMBE record's last byte carries for a frame synthesized with @p result: read from the decoder's
   context flags, which the synthesis keeps, never from what it then did (a repeat or a mute follows from them and
   from the decoder's history, which a replay rebuilds). */
static unsigned
ambe_tail_marks(const mbe_process_result* result) {
    unsigned marks = DSD_MBE_AMB_TAIL_MARKED;
    if ((result->flags & MBE_PROCESS_FLAG_SOFT_INPUT) != 0U) {
        marks |= DSD_MBE_AMB_TAIL_SOFT;
    }
    if ((result->flags & (MBE_PROCESS_FLAG_SOFT_REJECTED | MBE_PROCESS_FLAG_C0_UNCORRECTABLE)) != 0U) {
        marks |= DSD_MBE_AMB_TAIL_REJECTED;
    }
    return marks;
}

/* An AMBE 2450 record's error byte for a frame synthesized with @p result: packed as pack_ambe_errors() has it when
   the synthesis had C0 context; the total alone, below the flag, when it had none (YSF V/D type 2), so the replay
   gives mbelib-neo none either. */
static int
ambe_result_error_byte(const mbe_process_result* result) {
    if ((result->flags & MBE_PROCESS_FLAG_C0_VALID) != 0U) {
        return pack_ambe_errors(result->c0_errors, result->total_errors);
    }
    return clamp_count(result->total_errors, (int)DSD_MBE_AMB_ERR_FLAG - 1);
}

static int
setvbuf_size_sanitize(size_t requested_size, size_t* out_size) {
    if (!out_size) {
        return 0;
    }
    size_t size = requested_size;
    if (size < (size_t)2u) {
        size = (size_t)2u;
    }
    if (size > (size_t)INT_MAX) {
        size = (size_t)INT_MAX;
    }
    *out_size = size;
    return 1;
}

static void
configure_file_stream_buffer(FILE* stream, int mode, size_t requested_size) {
    if (!stream) {
        return;
    }
    size_t size = 0;
    if (!setvbuf_size_sanitize(requested_size, &size)) {
        return;
    }
    (void)setvbuf(stream, NULL, mode, size);
}

static int
frame_log_ensure_open(dsd_opts* opts) {
    if (!opts || opts->frame_log_file[0] == '\0') {
        return 0;
    }
    if (opts->frame_log_f != NULL) {
        return 1;
    }
    opts->frame_log_f = dsd_fopen_private(opts->frame_log_file, "a");
    if (opts->frame_log_f == NULL) {
        if (!opts->frame_log_open_error_reported) {
            LOG_ERROR("Unable to open frame log file: %s\n", opts->frame_log_file);
            opts->frame_log_open_error_reported = 1;
        }
        return 0;
    }
    opts->frame_log_open_error_reported = 0;
    configure_file_stream_buffer(opts->frame_log_f, dsd_text_log_buffer_mode(), (size_t)BUFSIZ);
    return 1;
}

static void
frame_log_sanitize_line(char* line) {
    if (!line) {
        return;
    }
    for (char* p = line; *p != '\0'; ++p) {
        if (*p == '\r' || *p == '\n' || *p == '\t') {
            *p = ' ';
        }
    }
}

int
dsd_frame_log_enabled(const dsd_opts* opts) {
    return (opts != NULL && opts->frame_log_file[0] != '\0') ? 1 : 0;
}

int
dsd_frame_detail_enabled(const dsd_opts* opts) {
    return (opts != NULL && (opts->payload == 1 || dsd_frame_log_enabled(opts))) ? 1 : 0;
}

void
dsd_frame_log_close(dsd_opts* opts) {
    if (!opts || opts->frame_log_f == NULL) {
        return;
    }
    fflush(opts->frame_log_f);
    fclose(opts->frame_log_f);
    opts->frame_log_f = NULL;
}

static void
frame_log_write_failed(dsd_opts* opts) {
    if (!opts->frame_log_write_error_reported) {
        LOG_ERROR("Failed writing frame log file: %s\n", opts->frame_log_file);
        opts->frame_log_write_error_reported = 1;
    }
    dsd_frame_log_close(opts);
}

int
dsd_frame_log_write_record(dsd_opts* opts, const char* record, size_t len) {
    if (!record || !frame_log_ensure_open(opts)) {
        return -1;
    }
    if (fwrite(record, 1, len, opts->frame_log_f) != len) {
        frame_log_write_failed(opts);
        return -1;
    }
    return 0;
}

void
dsd_frame_log_flush_checked(dsd_opts* opts) {
    if (!opts || opts->frame_log_f == NULL) {
        return;
    }
    if (fflush(opts->frame_log_f) != 0 || ferror(opts->frame_log_f)) {
        frame_log_write_failed(opts);
        return;
    }
    opts->frame_log_write_error_reported = 0;
}

void
dsd_frame_logf(dsd_opts* opts, const char* format, ...) {
    if (!format || !dsd_frame_log_enabled(opts)) {
        return;
    }

    char line[4096] = {0};
    va_list args;
    va_start(args, format);
    DSD_VSNPRINTF(line, sizeof(line), format, args);
    va_end(args);
    frame_log_sanitize_line(line);

    /* Stamped when logged, also when the record waits in the staging queue until the run's outputs open. */
    time_t now = dsd_decode_time();
    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);

    char record[sizeof line + sizeof datestr + sizeof timestr + 3];
    DSD_SNPRINTF(record, sizeof record, "%s %s %s\n", datestr, timestr, line);
    if (dsd_staged_text_is_staging()) {
        dsd_staged_text_append(DSD_STAGED_TEXT_FRAME_LOG, record, strlen(record));
        return;
    }
    if (dsd_frame_log_write_record(opts, record, strlen(record)) == 0) {
        opts->frame_log_write_error_reported = 0;
    }
}

void
PrintIMBEData(dsd_opts* opts, const dsd_state* state, const char* imbe_d) // For P25P1 and ProVoice
{
    if (!opts || !state || !imbe_d) {
        return;
    }

    uint8_t imbe[11];
    char imbe_hex[23];
    size_t hex_off = 0;
    imbe_hex[0] = '\0';
    for (int i = 0; i < 11; i++) {
        imbe[i] = convert_bits_into_output((uint8_t*)imbe_d + ((size_t)i * 8u), 8);
        if (hex_off + 2 < sizeof(imbe_hex)) {
            (void)DSD_SNPRINTF(imbe_hex + hex_off, sizeof(imbe_hex) - hex_off, "%02X", imbe[i]);
            hex_off += 2;
        }
    }
    imbe_hex[sizeof(imbe_hex) - 1] = '\0';

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n IMBE %s err = [%X] [%X] ", imbe_hex, state->errs, state->errs2);
    }
    dsd_frame_logf(opts, "FRAME IMBE slot=%d data=%s err=[%X] [%X]", state->currentslot + 1, imbe_hex, state->errs,
                   state->errs2);
}

/* The 49 AMBE bits as -Z and the frame log print them: MSB first, shifted to fill 56 bits. unsigned long long, not
   uint64_t, so %llX fits on 32- and 64-bit builds alike. */
static unsigned long long int
ambe_payload_value(const char* ambe_d) {
    unsigned long long int ambe = convert_bits_into_output((const uint8_t*)ambe_d, 49);
    return ambe << 7;
}

/* One AMBE frame's -Z text, without line breaks: PrintAMBEData() and dsd_print_held_ambe_data() share it. */
static void
print_ambe_payload_body(unsigned long long int ambe, int errs, int errs2) {
    DSD_FPRINTF(stderr, " AMBE %014llX err = [%X] [%X] ", ambe, errs, errs2);
}

void
dsd_print_held_ambe_data(const dsd_opts* opts, const char* ambe_d, int errs, int errs2) {
    if (!opts || !ambe_d || opts->payload != 1) {
        return;
    }
    print_ambe_payload_body(ambe_payload_value(ambe_d), errs, errs2);
    DSD_FPRINTF(stderr, "\n");
}

void
PrintAMBEData(dsd_opts* opts, const dsd_state* state, const char* ambe_d) {
    if (!opts || !state || !ambe_d) {
        return;
    }

    const unsigned long long int ambe = ambe_payload_value(ambe_d);
    int errs = 0;
    int errs2 = 0;

    if (state->currentslot == 0) {
        errs = state->errs;
        errs2 = state->errs2;
    } else {
        errs = state->errsR;
        errs2 = state->errs2R;
    }

    if (opts->payload == 1) {
        int dmr_mono_active = opts->dmr_mono == 1 && DSD_SYNC_IS_DMR(state->synctype);

        //preceeding line break, if required
        if (opts->dmr_stereo == 0 && !dmr_mono_active) {
            DSD_FPRINTF(stderr, "\n");
        }

        print_ambe_payload_body(ambe, errs, errs2);

        //trailing line break, if required
        if (opts->dmr_stereo == 1 || dmr_mono_active) {
            DSD_FPRINTF(stderr, "\n");
        }
    }

    dsd_frame_logf(opts, "FRAME AMBE slot=%d data=%014llX err=[%X] [%X]", state->currentslot + 1, ambe, errs, errs2);
}

/* A name for a diagnostic: the file's, or "the MBE input" for a direct call that names none. */
static const char*
mbe_input_name(const char* name) {
    return (name != NULL && name[0] != '\0') ? name : "the MBE input";
}

size_t
dsd_mbe_record_size(dsd_mbe_record_format format) {
    switch (format) {
        case DSD_MBE_RECORD_IMBE_4400: return 12U;
        case DSD_MBE_RECORD_IMBE_CONTEXT: return 13U;
        case DSD_MBE_RECORD_AMBE_2450:
        default: return 8U;
    }
}

dsd_mbe_record_format
dsd_mbe_file_record_format(int type) {
    switch (type) {
        case DSD_MBE_FILE_IMB: return DSD_MBE_RECORD_IMBE_4400;
        case DSD_MBE_FILE_IMC: return DSD_MBE_RECORD_IMBE_CONTEXT;
        default: return DSD_MBE_RECORD_AMBE_2450;
    }
}

dsd_mbe_read_status
dsd_mbe_file_read_record(FILE* f, dsd_mbe_record_format format, dsd_mbe_file_record* rec) {
    const size_t want = dsd_mbe_record_size(format);
    rec->len = fread(rec->bytes, 1, want, f);
    rec->err = errno;
    if (rec->len == want) {
        return DSD_MBE_READ_OK;
    }
    if (ferror(f)) {
        return DSD_MBE_READ_ERROR;
    }
    return rec->len == 0U ? DSD_MBE_READ_END : DSD_MBE_READ_SHORT;
}

/* The bits of @p n record bytes from @p bytes into @p bits, most significant first; under -Z each byte as hex. */
static void
mbe_record_take_bits(const dsd_opts* opts, const unsigned char* bytes, size_t n, char* bits) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned char b = bytes[i];
        for (int j = 7; j >= 0; j--) {
            bits[k++] = (char)((b >> j) & 1U);
        }
        if (opts->payload == 1) {
            DSD_FPRINTF(stderr, "%02X", b);
        }
    }
}

/* What an IMBE record keeps of its decode: the total alone of a 12-byte .imb record; of a 13-byte .imc one what its
   context byte says. A context byte whose counts cannot be a frame's (more C0 and C4 errors than errors in all) gives
   no context: the frame is judged by its total, as a record without one is. */
static void
imbe_record_context(const dsd_mbe_file_record* rec, dsd_mbe_record_context* context) {
    DSD_MEMSET(context, 0, sizeof(*context));
    context->total = rec->bytes[0];
    context->c0 = context->total;
    if (rec->len != dsd_mbe_record_size(DSD_MBE_RECORD_IMBE_CONTEXT)) {
        return;
    }
    const unsigned c = rec->bytes[12];
    context->marked = 1U;
    context->soft = (uint8_t)((c & DSD_MBE_IMC_SOFT) != 0U);
    context->provoice = (uint8_t)((c & DSD_MBE_IMC_PROVOICE) != 0U);
    if (context->total > DSD_MBE_IMC_TOTAL_MAX) {
        /* More errors than a frame has cells: a damaged record. mbelib-neo would refuse the count and the frame
           would play silent; it plays as a frame with every cell wrong and no context, which the library conceals. */
        context->total = DSD_MBE_IMC_TOTAL_MAX;
        context->c0 = context->total;
        return;
    }
    const int c0 = (int)(c & (unsigned)DSD_MBE_IMC_C0_MAX);
    const int c4 = (c & DSD_MBE_IMC_C4) != 0U ? 1 : 0;
    if ((c & DSD_MBE_IMC_CONTEXT) != 0U && c0 + c4 <= context->total) {
        context->c0_valid = 1U;
        context->c0 = c0;
        context->c4_errors = (uint8_t)c4;
    }
}

void
dsd_mbe_file_take_imbe(dsd_opts* opts, dsd_state* state, const dsd_mbe_file_record* rec, char* imbe_d,
                       dsd_mbe_record_context* context) {
    dsd_mbe_record_context kept;
    imbe_record_context(rec, &kept);
    if (context != NULL) {
        *context = kept;
    }
    state->errs2 = kept.total;
    state->errs = kept.c0;
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n IMBE ");
    }
    mbe_record_take_bits(opts, rec->bytes + 1, 11U, imbe_d);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " err = [%X] [%X] ", state->errs, state->errs2); //not sure that errs here are legit values
    }
    if (dsd_frame_log_enabled(opts)) {
        char imbe_hex[23];
        size_t hex_off = 0;
        imbe_hex[0] = '\0';
        for (int i = 0; i < 11; i++) {
            uint8_t oct = convert_bits_into_output((uint8_t*)imbe_d + ((size_t)i * 8u), 8);
            if (hex_off + 2 < sizeof(imbe_hex)) {
                (void)DSD_SNPRINTF(imbe_hex + hex_off, sizeof(imbe_hex) - hex_off, "%02X", oct);
                hex_off += 2;
            }
        }
        imbe_hex[sizeof(imbe_hex) - 1] = '\0';
        dsd_frame_logf(opts, "FRAME IMBE slot=%d data=%s err=[%X] [%X] source=mbe-file", state->currentslot + 1,
                       imbe_hex, state->errs, state->errs2);
    }
}

void
dsd_mbe_file_take_ambe(dsd_opts* opts, dsd_state* state, const dsd_mbe_file_record* rec, char* ambe_d,
                       dsd_mbe_record_context* context) {
    const unsigned c = rec->bytes[0];
    if ((c & DSD_MBE_AMB_ERR_FLAG) != 0U) {
        state->errs = (int)((c >> DSD_MBE_AMB_ERR_C0_SHIFT) & (unsigned)DSD_MBE_AMB_ERR_C0_MAX);
        state->errs2 = (int)(c & (unsigned)DSD_MBE_AMB_ERR_TOTAL_MAX);
        state->mbe_file_c0_valid = 1;
    } else {
        state->errs2 = (int)c;
        state->errs = state->errs2;
        state->mbe_file_c0_valid = 0;
    }
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n AMBE ");
    }
    mbe_record_take_bits(opts, rec->bytes + 1, 6U, ambe_d); // AMBE payload occupies six bytes
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " err = [%X] [%X] ", state->errs, state->errs2);
    }
    const unsigned tail = rec->bytes[7];
    ambe_d[48] = (char)(tail & DSD_MBE_AMB_TAIL_BIT);
    if (context != NULL) {
        /* The marks count only behind DSD_MBE_AMB_TAIL_MARKED: a record without it says nothing of the decode. */
        const int marked = (tail & DSD_MBE_AMB_TAIL_MARKED) != 0U;
        DSD_MEMSET(context, 0, sizeof(*context));
        context->total = state->errs2;
        context->c0 = state->errs;
        context->c0_valid = (uint8_t)(state->mbe_file_c0_valid != 0);
        context->marked = (uint8_t)marked;
        context->soft = (uint8_t)(marked && (tail & DSD_MBE_AMB_TAIL_SOFT) != 0U);
        context->rejected = (uint8_t)(marked && (tail & DSD_MBE_AMB_TAIL_REJECTED) != 0U);
    }
    if (dsd_frame_log_enabled(opts)) {
        unsigned long long ambe = convert_bits_into_output((uint8_t*)ambe_d, 49);
        ambe = ambe << 7;
        dsd_frame_logf(opts, "FRAME AMBE slot=%d data=%014llX err=[%X] [%X] source=mbe-file", state->currentslot + 1,
                       ambe, state->errs, state->errs2);
    }
}

int
readImbe4400Data(dsd_opts* opts, dsd_state* state, char* imbe_d) {
    dsd_mbe_file_record rec;
    if (dsd_mbe_file_read_record(opts->mbe_in_f, DSD_MBE_RECORD_IMBE_4400, &rec) != DSD_MBE_READ_OK) {
        return 1;
    }
    dsd_mbe_file_take_imbe(opts, state, &rec, imbe_d, NULL);
    return 0;
}

int
readImbeContextData(dsd_opts* opts, dsd_state* state, char* imbe_d) {
    dsd_mbe_file_record rec;
    if (dsd_mbe_file_read_record(opts->mbe_in_f, DSD_MBE_RECORD_IMBE_CONTEXT, &rec) != DSD_MBE_READ_OK) {
        return 1;
    }
    dsd_mbe_file_take_imbe(opts, state, &rec, imbe_d, NULL);
    return 0;
}

int
readAmbe2450Data(dsd_opts* opts, dsd_state* state, char* ambe_d) {
    dsd_mbe_file_record rec;
    if (dsd_mbe_file_read_record(opts->mbe_in_f, DSD_MBE_RECORD_AMBE_2450, &rec) != DSD_MBE_READ_OK) {
        return 1;
    }
    dsd_mbe_file_take_ambe(opts, state, &rec, ambe_d, NULL);
    return 0;
}

int
dsd_mbe_file_outcome_failed(dsd_mbe_file_outcome outcome) {
    return outcome == DSD_MBE_FILE_UNOPENED || outcome == DSD_MBE_FILE_UNREADABLE || outcome == DSD_MBE_FILE_NO_CONTENT;
}

/* Whether the exit flag ends an operation of @p stop's: only the playlist's ever read it. */
static int
mbe_open_stopped(dsd_mbe_stop_policy stop) {
    return stop == DSD_MBE_STOP_HONOURED && dsd_exitflag_load() == 1;
}

/* The candidate @p o refused with @p status: its stream closed, nothing handed over. */
static void
mbe_open_refuse(dsd_mbe_open* o, dsd_mbe_open_status status) {
    if (o->f != NULL) {
        fclose(o->f);
        o->f = NULL;
    }
    o->type = -1;
    o->status = status;
}

/* The type a whole cookie names (DSD_MBE_FILE_*): .imb, .amb, .dmb, .imc, or an SDRTrunk export, which its name
   tells (.mbe); -1 none. */
static int
mbe_cookie_type(const char cookie[5], const char ext[5]) {
    if (strstr(cookie, ".amb") != NULL) { //ambe+2
        return DSD_MBE_FILE_AMB;
    }
    if (strstr(cookie, ".imb") != NULL) { //p1 and pv, the total alone
        return DSD_MBE_FILE_IMB;
    }
    if (strstr(cookie, ".dmb") != NULL) { //d-star ambe
        return DSD_MBE_FILE_DMB;
    }
    if (strstr(cookie, ".imc") != NULL) { //p1, ysf full rate and pv with their decode context
        return DSD_MBE_FILE_IMC;
    }
    if (strncmp(".mbe", ext, 4) == 0) { //sdrtrunk formated mbe json file
        return DSD_MBE_FILE_SDRTRUNK;
    }
    return -1;
}

dsd_mbe_open
dsd_mbe_file_open_checked(const char* path, dsd_mbe_stop_policy stop) {
    dsd_mbe_open o = {NULL, -1, DSD_MBE_OPEN_OK, 0};
    const char* name = mbe_input_name(path);
    o.f = dsd_fopen_existing_regular_file(path, "rb");
    if (o.f == NULL) {
        o.err = errno;
        if (mbe_open_stopped(stop)) {
            mbe_open_refuse(&o, DSD_MBE_OPEN_STOPPED);
            return o;
        }
        LOG_ERROR("Error: could not open %s\n", name);
        mbe_open_refuse(&o, DSD_MBE_OPEN_UNOPENED);
        return o;
    }

    //this will check the last 4 characters of the file's name
    char ext[5];
    DSD_MEMSET(ext, 0, sizeof(ext));
    const size_t str_len = path != NULL ? strlen(path) : 0U;
    if (str_len >= 4U) {
        DSD_STRNCPY(ext, path + (str_len - 4U), 4);
    }

    // read cookie
    char cookie[5];
    DSD_MEMSET(cookie, 0, sizeof(cookie));
    const size_t got = fread(cookie, 1, 4U, o.f);
    o.err = errno;
    if (got < 4U && ferror(o.f)) {
        if (mbe_open_stopped(stop)) {
            mbe_open_refuse(&o, DSD_MBE_OPEN_STOPPED);
            return o;
        }
        LOG_ERROR("Error: could not read %s\n", name);
        mbe_open_refuse(&o, DSD_MBE_OPEN_UNREADABLE);
        return o;
    }
    /* A cookie no reader takes is the file's content: a failure whatever Stop does (C6 rule 2). */
    if (got < 4U && strncmp(".mbe", ext, 4) != 0) {
        LOG_ERROR("Error - incomplete MBE file header: %s\n", name);
        mbe_open_refuse(&o, DSD_MBE_OPEN_NO_CONTENT);
        return o;
    }
    o.type = got < 4U ? DSD_MBE_FILE_SDRTRUNK : mbe_cookie_type(cookie, ext);
    if (o.type < 0) {
        LOG_ERROR("Error - unrecognized file type: %s\n", name);
        mbe_open_refuse(&o, DSD_MBE_OPEN_NO_CONTENT);
        return o;
    }
    /* A candidate that can go on: Stop looked at between this step and the next (C6 rule 3). */
    if (mbe_open_stopped(stop)) {
        mbe_open_refuse(&o, DSD_MBE_OPEN_STOPPED);
    }
    return o;
}

void
openMbeInFile(dsd_opts* opts, dsd_state* state) {
    state->mbe_file_type = -1;
    const dsd_mbe_open o = dsd_mbe_file_open_checked(opts->mbe_in_file, DSD_MBE_STOP_IGNORED);
    opts->mbe_in_f = o.f;
    if (o.status == DSD_MBE_OPEN_OK) {
        state->mbe_file_type = o.type;
    }
}

//slot 1
void
closeMbeOutFile(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);

    if (opts->mbe_out == 1) {
        if (opts->mbe_out_f != NULL) {
            fflush(opts->mbe_out_f);
            fclose(opts->mbe_out_f);
            opts->mbe_out_f = NULL;
            opts->mbe_out = 0;
            opts->mbe_out_owner = 0;
            opts->mbe_out_format = DSD_MBE_OUT_FORMAT_NONE;
            LOG_INFO("NOTICE: \nClosing MBE out file 1.\n");
        }
    }
}

//slot 2
void
closeMbeOutFileR(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);

    if (opts->mbe_outR == 1) {
        if (opts->mbe_out_fR != NULL) {
            fflush(opts->mbe_out_fR);
            fclose(opts->mbe_out_fR);
            opts->mbe_out_fR = NULL;
            opts->mbe_outR = 0;
            opts->mbe_out_ownerR = 0;
            opts->mbe_out_formatR = DSD_MBE_OUT_FORMAT_NONE;
            LOG_INFO("NOTICE: \nClosing MBE out file 2.\n");
        }
    }
}

/* Owner ids for dsd_mbe_out_owner_of(); 0 is a handle the capture writer did not create. */
enum {
    MBE_OUT_OWNER_P25 = 1,
    MBE_OUT_OWNER_DMR,
    MBE_OUT_OWNER_X2TDMA,
    MBE_OUT_OWNER_DSTAR,
    MBE_OUT_OWNER_NXDN,
    MBE_OUT_OWNER_DPMR,
    MBE_OUT_OWNER_YSF,
    MBE_OUT_OWNER_EDACS,
    MBE_OUT_OWNER_M17,
    MBE_OUT_OWNER_NONE_SYNC,
    MBE_OUT_OWNER_OTHER_BASE = 1000,
};

/* Bounded retries on a name some other file already holds (a same-second nonce collision). */
#define MBE_OUT_CREATE_ATTEMPTS  8
/* A creation that failed is not retried for this long, so a folder that refuses files costs one attempt a second. */
#define MBE_OUT_RETRY_INTERVAL_S 1.0

int
dsd_mbe_out_owner_of(int synctype) {
    if (DSD_SYNC_IS_P25(synctype)) {
        return MBE_OUT_OWNER_P25;
    }
    if (DSD_SYNC_IS_X2TDMA(synctype)) {
        return MBE_OUT_OWNER_X2TDMA;
    }
    if (DSD_SYNC_IS_DSTAR(synctype)) {
        return MBE_OUT_OWNER_DSTAR;
    }
    if (DSD_SYNC_IS_DMR(synctype)) {
        return MBE_OUT_OWNER_DMR;
    }
    if (DSD_SYNC_IS_DPMR(synctype)) {
        return MBE_OUT_OWNER_DPMR;
    }
    if (DSD_SYNC_IS_NXDN(synctype)) {
        return MBE_OUT_OWNER_NXDN;
    }
    if (DSD_SYNC_IS_YSF(synctype)) {
        return MBE_OUT_OWNER_YSF;
    }
    if (DSD_SYNC_IS_EDACS(synctype)) {
        return MBE_OUT_OWNER_EDACS;
    }
    if (DSD_SYNC_IS_M17(synctype)) {
        return MBE_OUT_OWNER_M17;
    }
    if (synctype < 0) {
        return MBE_OUT_OWNER_NONE_SYNC;
    }
    return MBE_OUT_OWNER_OTHER_BASE + synctype;
}

int
dsd_mbe_out_frame_protocol(const dsd_state* state) {
    if (!state) {
        return DSD_SYNC_NONE;
    }
    return state->frame_dispatch_active ? state->frame_dispatch_synctype : state->synctype;
}

int
dsd_mbe_out_enabled(const dsd_opts* opts, int slot) {
    if (!opts || (slot != 0 && slot != 1)) {
        return 0;
    }
    return opts->mbe_out_dir[0] != 0 || (slot == 1 ? opts->mbe_out_fR : opts->mbe_out_f) != NULL;
}

/* Set only while a YSF voice frame of a played SDRTrunk export is decoded (sdrtrunk_json_decode_unkeyed_hex()):
   SDRTrunk wrote it after its own FICH check, and an export carries none for this decoder to verify. Decoder thread
   only. */
static int s_sdrtrunk_ysf_frame;

/* YSF decodes the payload of a frame whose FICH failed from the last FICH that passed, possibly on an earlier
   transmission, so a YSF frame is captured only once a FICH has verified this one on this carrier, or when it is a
   played export's (s_sdrtrunk_ysf_frame). Every other protocol hands the vocoder only what its own gates accepted. */
static int
mbe_out_protocol_confirmed(const dsd_state* state, int protocol) {
    if (DSD_SYNC_IS_YSF(protocol)) {
        return state->ysf_fich_confirmed != 0 || s_sdrtrunk_ysf_frame != 0;
    }
    return 1;
}

static const char*
mbe_out_format_ext(dsd_mbe_out_format format) {
    switch (format) {
        case DSD_MBE_OUT_FORMAT_IMBE: return ".imc";
        case DSD_MBE_OUT_FORMAT_AMBE: return ".amb";
        case DSD_MBE_OUT_FORMAT_DSTAR: return ".dmb";
        case DSD_MBE_OUT_FORMAT_NONE:
        default: return NULL;
    }
}

/* Folder and file name joined with a separator unless the folder already ends in one (-d caps and -d caps/ alike).
   Windows also takes '/' and treats a drive ("C:") as a place of its own. -1 when the path does not fit. */
static int
mbe_out_join_path(char* out, size_t out_size, const char* dir, const char* file) {
    const size_t len = strlen(dir);
    const char last = len > 0U ? dir[len - 1U] : '\0';
    int has_separator = last == '/';
#if DSD_PLATFORM_WIN_NATIVE
    has_separator = has_separator || last == '\\' || last == ':';
#endif
    const int n = DSD_SNPRINTF(out, out_size, "%s%s%s", dir, (len == 0U || has_separator) ? "" : "/", file);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

/* One slot's capture fields, so the code below reads a slot without a choice per field. */
typedef struct {
    int slot;
    FILE** handle;
    short* open_flag;
    int* owner;
    int* format;
    double* retry_at;
    int* fail_logged;
    char* name;
    size_t name_size;
} mbe_out_slot;

static mbe_out_slot
mbe_out_slot_view(dsd_opts* opts, int slot) {
    if (slot == 1) {
        return (mbe_out_slot){1,
                              &opts->mbe_out_fR,
                              &opts->mbe_outR,
                              &opts->mbe_out_ownerR,
                              &opts->mbe_out_formatR,
                              &opts->mbe_out_retry_atR,
                              &opts->mbe_out_fail_loggedR,
                              opts->mbe_out_fileR,
                              sizeof opts->mbe_out_fileR};
    }
    return (mbe_out_slot){0,
                          &opts->mbe_out_f,
                          &opts->mbe_out,
                          &opts->mbe_out_owner,
                          &opts->mbe_out_format,
                          &opts->mbe_out_retry_at,
                          &opts->mbe_out_fail_logged,
                          opts->mbe_out_file,
                          sizeof opts->mbe_out_file};
}

static void
mbe_out_creation_failed(const mbe_out_slot* s, const char* what) {
    *s->retry_at = dsd_realtime_mono_s() + MBE_OUT_RETRY_INTERVAL_S;
    if (!*s->fail_logged) {
        LOG_ERROR("\nError, couldn't create an MBE capture for slot %d: %s\n", s->slot + 1, what);
        *s->fail_logged = 1;
    }
}

/* A new file in the folder under a name no other file holds: a name taken in the same second is another capture, never
   truncated, so the next nonce is tried. NULL, with the failure recorded, when none can be created. */
static FILE*
mbe_out_open_new_file(dsd_opts* opts, const mbe_out_slot* s, const char* ext) {
    const time_t now = dsd_decode_time();
    char timestr[7];
    char datestr[9];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);

    for (int attempt = 0; attempt < MBE_OUT_CREATE_ATTEMPTS; attempt++) {
        //random element of filename, so two files won't overwrite one another
        const uint16_t random_number = dsd_nonce_u16();
        DSD_SNPRINTF(s->name, s->name_size, "%s_%s_%04X_S%d%s", datestr, timestr, random_number, s->slot + 1, ext);
        if (mbe_out_join_path(opts->mbe_out_path, sizeof opts->mbe_out_path, opts->mbe_out_dir, s->name) != 0) {
            mbe_out_creation_failed(s, "the folder path is too long");
            return NULL;
        }
        /* Binary: MBE frames are raw bytes, which a text-mode stream on Windows would rewrite (LF to CRLF). */
        FILE* fp = dsd_fopen_private(opts->mbe_out_path, "wbx");
        if (fp != NULL) {
            return fp;
        }
        if (errno != EEXIST) {
            break;
        }
    }
    mbe_out_creation_failed(s, opts->mbe_out_path);
    return NULL;
}

/* Create slot's capture for owner in format. */
static int
mbe_out_create(dsd_opts* opts, dsd_state* state, const mbe_out_slot* s, int owner, dsd_mbe_out_format format) {
    if (*s->retry_at > 0.0 && dsd_realtime_mono_s() < *s->retry_at) {
        return 0;
    }
    const char* ext = mbe_out_format_ext(format);
    FILE* fp = ext ? mbe_out_open_new_file(opts, s, ext) : NULL;
    if (fp == NULL) {
        return 0;
    }

    //reset talkgroup id buffer
    for (int i = 0; i < 12; i++) {
        for (int j = 0; j < 25; j++) {
            state->tg[j][i] = 0;
        }
    }
    state->tgcount = 0;

    /* Fully buffered output to reduce syscall overhead */
    configure_file_stream_buffer(fp, _IOFBF, (size_t)64u * 1024u);
    DSD_FPRINTF(fp, "%s", ext);
    *s->handle = fp;
    *s->open_flag = 1;
    *s->owner = owner;
    *s->format = (int)format;
    *s->retry_at = 0.0;
    *s->fail_logged = 0;
    /* The folder is there now, whatever the start found (issue #1023: one created after the start failed it): the
       frontends show the capture from the next publish. */
    opts->mbe_out_dir_ready = 1;
    return 1;
}

static void
mbe_out_close_slot(dsd_opts* opts, dsd_state* state, int slot) {
    if (slot == 1) {
        closeMbeOutFileR(opts, state);
    } else {
        closeMbeOutFile(opts, state);
    }
}

/* Close a capture the writer created whose owner or format is not the frame's. */
static void
mbe_out_retire_if_other(dsd_opts* opts, dsd_state* state, const mbe_out_slot* s, int owner, dsd_mbe_out_format format) {
    if (*s->handle != NULL && *s->owner != 0 && (*s->owner != owner || *s->format != (int)format)) {
        mbe_out_close_slot(opts, state, s->slot);
    }
}

/* The frame's owner when it may be written to slot's capture at all, 0 when not. */
static int
mbe_out_frame_owner(const dsd_opts* opts, const dsd_state* state, int slot, dsd_mbe_out_format format) {
    /* IMBE has no slot 2 record writer: no protocol carries IMBE on a second TDMA slot. */
    if ((slot != 0 && slot != 1) || mbe_out_format_ext(format) == NULL
        || (slot == 1 && format == DSD_MBE_OUT_FORMAT_IMBE) || !dsd_mbe_out_enabled(opts, slot)) {
        return 0;
    }
    /* What was read after the carrier boundary moved the count belongs to no capture of either carrier, nor what was
       read after an input interruption cut the frame. */
    if (state->frame_dispatch_active && dsd_state_frame_read_lost(state, state->frame_dispatch_carrier_seq)) {
        return 0;
    }
    const int protocol = dsd_mbe_out_frame_protocol(state);
    return mbe_out_protocol_confirmed(state, protocol) ? dsd_mbe_out_owner_of(protocol) : 0;
}

/* Slot's capture ready for a frame of owner in format: a capture of another owner or format, on this slot or the
   other, belongs to what came before this frame and closes (a TDMA pair, DMR or P25 Phase 2, shares owner and format
   and stays); then one is created if none is open. A handle a caller attached is used as it is. */
static int
mbe_out_slot_ready(dsd_opts* opts, dsd_state* state, int slot, int owner, dsd_mbe_out_format format) {
    const mbe_out_slot s = mbe_out_slot_view(opts, slot);
    const mbe_out_slot other = mbe_out_slot_view(opts, 1 - slot);
    mbe_out_retire_if_other(opts, state, &other, owner, format);
    if (*s.handle != NULL && *s.owner == 0) {
        return 1;
    }
    mbe_out_retire_if_other(opts, state, &s, owner, format);
    if (*s.handle != NULL) {
        return 1;
    }
    return opts->mbe_out_dir[0] != 0 && mbe_out_create(opts, state, &s, owner, format);
}

void
dsd_mbe_out_write(dsd_opts* opts, dsd_state* state, int slot, dsd_mbe_out_format format, const char* bits) {
    dsd_mbe_out_write_rx(opts, state, slot, slot, format, bits);
}

/* One record of @p format for @p bits into slot's open capture: from @p result when the caller has the frame's (its
   counts, context and marks), else from state's counts, unmarked. */
static void
mbe_out_save_record(dsd_opts* opts, const dsd_state* state, int slot, dsd_mbe_out_format format, const char* bits,
                    const mbe_process_result* result) {
    FILE* const f = slot == 1 ? opts->mbe_out_fR : opts->mbe_out_f;
    if (format == DSD_MBE_OUT_FORMAT_IMBE) {
        save_imbe_context_record(f, state, bits, result);
    } else if (format == DSD_MBE_OUT_FORMAT_DSTAR) {
        /* AMBE 2400's error level takes the total, so a .dmb record keeps it: below DSD_MBE_AMB_ERR_FLAG, which the
           reader takes for an .amb record's packed counts in either file type. */
        if (result != NULL) {
            save_ambe_record(f, clamp_count(result->total_errors, (int)DSD_MBE_AMB_ERR_FLAG - 1), bits,
                             ambe_tail_marks(result));
        } else {
            save_ambe_record(f, slot == 1 ? state->errs2R : state->errs2, bits, 0U);
        }
    } else if (result != NULL) {
        save_ambe_record(f, ambe_result_error_byte(result), bits, ambe_tail_marks(result));
    } else if (slot == 1) {
        saveAmbe2450DataR(opts, state, bits);
    } else {
        saveAmbe2450Data(opts, state, bits);
    }
}

void
dsd_mbe_out_write_rx(dsd_opts* opts, dsd_state* state, int slot, int rx_slot, dsd_mbe_out_format format,
                     const char* bits) {
    dsd_mbe_out_write_result(opts, state, slot, rx_slot, format, bits, NULL);
}

void
dsd_mbe_out_write_result(dsd_opts* opts, dsd_state* state, int slot, int rx_slot, dsd_mbe_out_format format,
                         const char* bits, const struct mbe_process_result* result) {
    if (!dsd_receive_current_allows(opts, state, rx_slot)) {
        return;
    }
    if (!opts || !state || !bits) {
        return;
    }
    const int owner = mbe_out_frame_owner(opts, state, slot, format);
    if (owner == 0 || !mbe_out_slot_ready(opts, state, slot, owner, format)) {
        return;
    }
    mbe_out_save_record(opts, state, slot, format, bits, result);
}

void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    if (!opts) {
        return;
    }
    const int owner = dsd_mbe_out_owner_of(synctype);
    if ((slot_mask & DSD_MBE_OUT_SLOT1) != 0 && opts->mbe_out_f != NULL
        && (opts->mbe_out_owner == 0 || opts->mbe_out_owner == owner)) {
        closeMbeOutFile(opts, state);
    }
    if ((slot_mask & DSD_MBE_OUT_SLOT2) != 0 && opts->mbe_out_fR != NULL
        && (opts->mbe_out_ownerR == 0 || opts->mbe_out_ownerR == owner)) {
        closeMbeOutFileR(opts, state);
    }
}

//temp filename should not have the .wav extension, will be renamed with one after event is closed
/* Per-call WAV temp names are unique by construction (issue #661): libsndfile's SFM_RDWR appends to a file that
   already exists, so a name opened twice would mix two calls. The token tells processes apart (64 random bits drawn
   once; collision-resistant, not unique), the sequence this process's files. */
static uint64_t s_wav_temp_token;
/* The token's one spelling, shared by the temp names, the journal ids and dsd_wav_temp_token_text(). */
#define WAV_TEMP_TOKEN_FMT "%016llX"
/* 0 = not drawn, 1 = drawing, 2 = drawn. */
static atomic_int s_wav_temp_token_state = 0;
static dsd_atomic_u64 s_wav_temp_seq;

static uint64_t
wav_temp_token(void) {
    if (atomic_load(&s_wav_temp_token_state) != 2) {
        int expected = 0;
        if (atomic_compare_exchange_strong(&s_wav_temp_token_state, &expected, 1)) {
            uint64_t token = 0;
            dsd_nonce_fill(&token, sizeof token);
            s_wav_temp_token = token;
            atomic_store(&s_wav_temp_token_state, 2);
        } else {
            while (atomic_load(&s_wav_temp_token_state) != 2) {
                dsd_thread_yield();
            }
        }
    }
    return s_wav_temp_token;
}

uint64_t
dsd_wav_temp_token(void) {
    return wav_temp_token();
}

int
dsd_wav_temp_token_text(char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';
    if (out_size < DSD_WAV_TEMP_TOKEN_TEXT_SIZE) {
        return -1;
    }
    (void)DSD_SNPRINTF(out, out_size, WAV_TEMP_TOKEN_FMT, (unsigned long long)wav_temp_token());
    return 0;
}

/* The last path component of @p path, either separator. */
static const char*
wav_temp_basename(const char* path) {
    const char* base = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    return base;
}

/* Whether @p token starts with 16 uppercase hex digits, the temp token's form. */
static int
wav_temp_token_hex(const char* token) {
    for (int i = 0; i < 16; i++) {
        const char c = token[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

/* The recording journal's id for a per-call segment, "<token>-<sequence>", read back from the temp name
   open_wav_file() gave it (so the open, its discard and its errors name one id); 0 for a name it did not make. */
static int
wav_temp_id(const char* temp_filename, char* out, size_t out_size) {
    out[0] = '\0';
    if (!temp_filename) {
        return 0;
    }
    const char* base = wav_temp_basename(temp_filename);
    if (strncmp(base, "TEMP_", 5) != 0) {
        return 0;
    }
    size_t len = strlen(base);
    if (len > 4 && strcmp(base + len - 4, ".wav") == 0) {
        len -= 4;
    }
    /* ..._<16 hex>_<decimal> */
    size_t seq_start = len;
    while (seq_start > 0 && base[seq_start - 1] >= '0' && base[seq_start - 1] <= '9') {
        seq_start--;
    }
    if (seq_start == len || seq_start < 18 || base[seq_start - 1] != '_' || base[seq_start - 18] != '_') {
        return 0;
    }
    const char* token = base + seq_start - 17;
    if (!wav_temp_token_hex(token)) {
        return 0;
    }
    const int n = DSD_SNPRINTF(out, out_size, "%.16s-%.*s", token, (int)(len - seq_start), base + seq_start);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

/* A failed per-call segment, in the journal: it is not published (issue #708). */
static void
wav_journal_segment_error(const char* kind, const char* temp_filename, const char* dir) {
    if (!wav_journal_active()) {
        return;
    }
    char id[48];
    (void)wav_temp_id(temp_filename, id, sizeof id);
    wav_journal_error(id[0] ? id : NULL, kind, temp_filename, dir);
}

SNDFILE*
open_wav_file(char* dir, char* temp_filename, size_t temp_filename_size, uint16_t sample_rate, uint8_t ext) {
    if (temp_filename == NULL || temp_filename_size == 0) {
        return NULL;
    }

    const unsigned long long token = (unsigned long long)wav_temp_token();
    const unsigned long long seq = (unsigned long long)dsd_atomic_u64_fetch_add_relaxed(&s_wav_temp_seq, 1U);
    const time_t now = dsd_decode_time();
    char datestr[9];
    char timestr[7];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);

    int written = 0;
    if (ext == 0) {
        written = DSD_SNPRINTF(temp_filename, temp_filename_size, "%s/TEMP_%s_%s_" WAV_TEMP_TOKEN_FMT "_%llu", dir,
                               datestr, timestr, token, seq);
    } else {
        written = DSD_SNPRINTF(temp_filename, temp_filename_size, "%s/TEMP_%s_%s_" WAV_TEMP_TOKEN_FMT "_%llu.wav", dir,
                               datestr, timestr, token, seq);
    }
    if (written < 0 || (size_t)written >= temp_filename_size) {
        if (dsd_wav_recording_note_failure(DSD_WAV_RECORDING_ERROR_OPEN)) {
            LOG_ERROR("Error - wav output temp filename is too long; later open failures are counted, not logged\n");
        }
        temp_filename[0] = '\0';
        if (wav_journal_active()) {
            char id[48];
            (void)DSD_SNPRINTF(id, sizeof id, WAV_TEMP_TOKEN_FMT "-%llu", token, seq);
            wav_journal_error(id, "open", "", dir);
        }
        return NULL;
    }

    /* stack buffers; no free */

    SNDFILE* wav;
    SF_INFO info;
    info.samplerate = sample_rate;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE;
    //RDWR will append to file instead of overwrite file
    wav = wav_segment_test_refuses_open() ? NULL : sf_open(temp_filename, SFM_RDWR, &info);

    if (wav == NULL) {
        /* Once per run, as for every kind of per-call recording failure: a full disk fails every segment that follows,
           and the recording status counts them all (issue #708). */
        if (dsd_wav_recording_note_failure(DSD_WAV_RECORDING_ERROR_OPEN)) {
            LOG_ERROR("Error - could not open wav output file %s; later open failures are counted, not logged\n",
                      temp_filename);
        }
        /* An open that created the file and then failed (a full disk) leaves it empty: nothing to keep. No file holds
           the name after that, so no later close may try to publish it. */
        if (dsd_wav_file_size_or_negative(temp_filename) == 0) {
            (void)dsd_remove_file(temp_filename);
        }
        wav_journal_segment_error("open", temp_filename, dir);
        temp_filename[0] = '\0';
        return NULL;
    }

    wav_segment_opened(wav);
    return wav;
}

SNDFILE*
close_wav_file(SNDFILE* wav_file) {
    if (wav_file != NULL) {
        (void)wav_segment_close(wav_file, NULL);
    }
    wav_file = NULL;
    return wav_file;
}

/* The name's system part: as long as the row's sysid_string. */
#define WAV_RENAME_SYS_STR_SIZE 200

typedef struct {
    char datestr[9];
    char timestr[7];
    uint16_t random_number;
    uint32_t source_id;
    uint32_t target_id;
    char sys_str[WAV_RENAME_SYS_STR_SIZE];
    char src_str[200];
    char tgt_str[200];
    char gi_str[10];
    char service[DSD_SERVICE_LABEL_SIZE + 5];
    /* An analog call's `<MODE>_<freq Hz | FREQ_UNKNOWN>[_CTCSS_<x.y> | _DCS_D<nnn><N|I>]` (issue #668): room for the
       longest mode word sys_str holds, then at most 44 characters of frequency and tone part. */
    char analog_part[WAV_RENAME_SYS_STR_SIZE + 48];
    uint8_t is_string;
    uint8_t is_analog; /* A conventional analog call: no talkgroup, source or call type to name it by (issue #637). */
} wav_rename_metadata;

static const Event_History*
wav_rename_get_event_item(const Event_History_I* event_struct) {
    if (!event_struct) {
        return NULL;
    }
    return &event_struct->Event_History_Items[0];
}

/* Replace, in a component of a recording's file name, every character a file name on some platform cannot hold
   (path separators, control characters, the Windows reserved set) and the dots and spaces, with '_'; so too every
   byte that is no part of a well-formed UTF-8 character (8-bit radio text), which the journal would write as U+FFFD
   and so name a file that is not there. */
static void
wav_rename_sanitize_component(char* text) {
    unsigned char* p = (unsigned char*)text;
    const unsigned char* end = p + strlen(text);
    while (p < end) {
        const unsigned char c = *p;
        if (c >= 0x80U) {
            const size_t seq = wav_journal_utf8_seq_len(p, end);
            if (seq == 0) {
                *p++ = '_';
            } else {
                p += seq;
            }
            continue;
        }
        if (c < 32 || c == 127 || strchr("/\\:*?\"<>|. ", c)) {
            *p = '_';
        }
        p++;
    }
}

static void
wav_rename_service(const char* label, wav_rename_metadata* metadata) {
    metadata->service[0] = '\0';
    if (label && label[0]) {
        DSD_SNPRINTF(metadata->service, sizeof(metadata->service), "_SVC_%s", label);
        wav_rename_sanitize_component(metadata->service + 5);
    }
}

/* The analog name's tone part, `_CTCSS_100.0` or `_DCS_D023N`, for a tone the call's row confirmed; nothing for a
   confirmed untoned call or one never judged. Built from the stored value directly: the name sanitizer would turn the
   '.' of a CTCSS tone into '_'. */
static void
wav_rename_analog_tone(const dsd_receive_identity* identity, char* out, size_t out_size) {
    out[0] = '\0';
    if (!identity || !identity->known) {
        return;
    }
    const int kind = identity->kind;
    char value[16];
    if ((kind != DSD_RECEIVE_CTCSS && kind != DSD_RECEIVE_DCS)
        || dsd_receive_value_format(kind, identity->value, value, sizeof value) <= 0) {
        return;
    }
    DSD_SNPRINTF(out, out_size, "_%s_%s", kind == DSD_RECEIVE_CTCSS ? "CTCSS" : "DCS", value);
}

/* An analog call's mode word @p mode (its row's, or the mode the call kept: NFM, AM, or ANALOG on audio input, where
   another receiver demodulated; issue #667), then its frequency (@p freq_hz, 0 unknown) and received tone. */
static void
wav_rename_analog(const char* mode, int64_t freq_hz, const dsd_receive_identity* identity,
                  wav_rename_metadata* metadata) {
    char tone[24];
    wav_rename_analog_tone(identity, tone, sizeof tone);
    if (freq_hz > 0) {
        DSD_SNPRINTF(metadata->analog_part, sizeof(metadata->analog_part), "%s_%lld%s", mode, (long long)freq_hz, tone);
    } else {
        DSD_SNPRINTF(metadata->analog_part, sizeof(metadata->analog_part), "%s_FREQ_UNKNOWN%s", mode, tone);
    }
}

/* The service label that names the file: the row's, or without a row the analog call's kept one (issue #668). */
static const char*
wav_rename_service_label(const Event_History* event_item, const dsd_analog_wav_name* analog_name) {
    if (event_item) {
        return event_item->service_label;
    }
    return analog_name ? analog_name->service : NULL;
}

/* An analog file's mode, frequency and tone part, from its row, or without a row from the analog call's kept parts. */
static void
wav_rename_analog_from(const Event_History* event_item, const dsd_analog_wav_name* analog_name,
                       wav_rename_metadata* metadata) {
    if (event_item) {
        const char* mode =
            metadata->sys_str[0] != '\0' ? metadata->sys_str : dsd_analog_mode_name(event_item->analog_mode);
        wav_rename_analog(mode, event_item->freq_hz, &event_item->receive_identity, metadata);
    } else if (analog_name) {
        wav_rename_analog(dsd_analog_mode_name(analog_name->mode), analog_name->freq_hz, &analog_name->identity,
                          metadata);
    }
}

/* A row's target or source as the history shows it: the text, else the number, else nothing. */
static void
wav_journal_identity(char* out, size_t out_size, const char* text, uint32_t id) {
    if (text && text[0] != '\0') {
        (void)DSD_SNPRINTF(out, out_size, "%s", text);
    } else if (id != 0U) {
        (void)DSD_SNPRINTF(out, out_size, "%u", (unsigned int)id);
    } else {
        out[0] = '\0';
    }
}

/* Whether each endpoint of @p row is named as the history shows it: its text, else its number, else nothing. With text
   on either one it is (issue #888 B9), and for a played ProVoice or YSF call that names no target or no source: its
   file left it out, and does not say it is 0. Any other wholly numeric row keeps TGT_<n>_SRC_<n>. */
static int
wav_rename_names_each_party(const Event_History* row) {
    return row->src_str[0] != '\0' || row->tgt_str[0] != '\0'
           || (row->replay != 0U && (row->source_id == 0U || row->target_id == 0U));
}

/* Names the file from @p event_item, its row; without a row from @p analog_name, the analog call's own parts (its
   teardown, issue #668), or else as no row's. */
static void
wav_rename_build_metadata(const Event_History* event_item, const dsd_analog_wav_name* analog_name,
                          wav_rename_metadata* metadata) {
    if (!metadata) {
        return;
    }
    metadata->is_analog = (uint8_t)(event_item ? event_item->systype == DSD_SYNC_ANALOG : analog_name != NULL);

    time_t event_time = dsd_decode_time();
    if (event_item && event_item->event_time > 0) {
        event_time = event_item->event_time;
    }
    (void)dsd_format_local_datetime(event_time, DSD_LOCAL_DATETIME_DATE_COMPACT, metadata->datestr,
                                    sizeof metadata->datestr);
    (void)dsd_format_local_datetime(event_time, DSD_LOCAL_DATETIME_TIME_COMPACT, metadata->timestr,
                                    sizeof metadata->timestr);
    metadata->random_number = dsd_nonce_u16();
    metadata->source_id = event_item ? event_item->source_id : 0U;
    metadata->target_id = event_item ? event_item->target_id : 0U;
    DSD_MEMSET(metadata->sys_str, 0, sizeof(metadata->sys_str));
    DSD_MEMSET(metadata->src_str, 0, sizeof(metadata->src_str));
    DSD_MEMSET(metadata->tgt_str, 0, sizeof(metadata->tgt_str));
    DSD_MEMSET(metadata->gi_str, 0, sizeof(metadata->gi_str));

    wav_rename_service(wav_rename_service_label(event_item, analog_name), metadata);
    int8_t gi = event_item ? event_item->gi : 0;
    if (event_item) {
        DSD_SNPRINTF(metadata->sys_str, sizeof(metadata->sys_str), "%s", event_item->sysid_string);
        metadata->is_string = (uint8_t)wav_rename_names_each_party(event_item);
        if (metadata->is_string) {
            wav_journal_identity(metadata->src_str, sizeof(metadata->src_str), event_item->src_str,
                                 event_item->source_id);
            wav_journal_identity(metadata->tgt_str, sizeof(metadata->tgt_str), event_item->tgt_str,
                                 event_item->target_id);
        }
        /* The name's copies only: an M17 or D-STAR callsign can hold a '/', which would name a folder and fail the
           publish (issue #708). The row, and the rdio-scanner sidecar built from it, keep the identity as received. */
        wav_rename_sanitize_component(metadata->sys_str);
        wav_rename_sanitize_component(metadata->src_str);
        wav_rename_sanitize_component(metadata->tgt_str);
    }
    if (gi == 0) {
        DSD_SNPRINTF(metadata->gi_str, sizeof(metadata->gi_str), "%s", "GROUP");
    } else if (gi == 1) {
        DSD_SNPRINTF(metadata->gi_str, sizeof(metadata->gi_str), "%s", "PRIVATE");
    }
    if (metadata->is_analog) {
        wav_rename_analog_from(event_item, analog_name, metadata);
    }
}

static void
wav_rename_build_final_filename(char* out, size_t out_cap, const char* dir, const wav_rename_metadata* metadata) {
    if (!out || out_cap == 0 || !dir || !metadata) {
        return;
    }
    if (metadata->is_analog) {
        DSD_SNPRINTF(out, out_cap, "%s/%s_%s_%05d_%s%s.wav", dir, metadata->datestr, metadata->timestr,
                     metadata->random_number, metadata->analog_part, metadata->service);
    } else if (metadata->is_string == 1) {
        DSD_SNPRINTF(out, out_cap, "%s/%s_%s_%05d_%s%s_%s_TGT_%s_SRC_%s.wav", dir, metadata->datestr, metadata->timestr,
                     metadata->random_number, metadata->sys_str, metadata->service, metadata->gi_str, metadata->tgt_str,
                     metadata->src_str);
    } else {
        DSD_SNPRINTF(out, out_cap, "%s/%s_%s_%05d_%s%s_%s_TGT_%u_SRC_%u.wav", dir, metadata->datestr, metadata->timestr,
                     metadata->random_number, metadata->sys_str, metadata->service, metadata->gi_str,
                     (unsigned int)metadata->target_id, (unsigned int)metadata->source_id);
    }
}

int64_t
dsd_wav_file_size_or_negative(const char* filename) {
    if (!filename || filename[0] == '\0') {
        return -1;
    }

    FILE* file = dsd_fopen_existing_regular_file(filename, "rb");
    if (file == NULL) {
        return -1;
    }
    /* 64-bit positions: long is 32 bits on Windows, which loses a recording past 2 GiB. */
    if (dsd_fseek64(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }
    const int64_t size = dsd_ftell64(file);
    fclose(file);
    return size;
}

/* Bounded retries on a final name another recording already holds. */
#define WAV_PUBLISH_ATTEMPTS 8

/* Publish the recording at @p from under @p to, never over another file: a final name another recording holds draws
   another number (issue #661). 1 once published; 0 on any other failure, the recording still under @p from. */
static int
wav_publish_noreplace(const char* from, char* to, size_t to_size, const char* dir, wav_rename_metadata* metadata) {
    for (int attempt = 0; attempt < WAV_PUBLISH_ATTEMPTS; attempt++) {
        int source_left = 0;
        if (dsd_rename_noreplace(from, to, &source_left) == 0) {
            if (source_left) {
                LOG_WARN("Recording %s published, but its temp name %s could not be removed\n", to, from);
            }
            return 1;
        }
        if (errno != EEXIST) {
            return 0;
        }
        metadata->random_number = dsd_nonce_u16();
        wav_rename_build_final_filename(to, to_size, dir, metadata);
    }
    return 0;
}

/* The segment's length and rate from libsndfile, read before the close finalizes it; 0 when unknown. */
static void
wav_segment_length(SNDFILE* wav_file, int64_t* duration_ms, int* rate) {
    int64_t frames = 0;
    *duration_ms = wav_segment_info(wav_file, &frames, rate) ? frames * 1000 / *rate : 0;
}

/* The published recording, in the journal (issue #708). */
static void
wav_journal_published(const char* id, const char* path, const char* dir, const Event_History_I* event_struct,
                      time_t start, int64_t duration_ms, int rate, const dsd_wav_owner* owner, int rdio_queued,
                      int failed) {
    const Event_History* event_item = wav_rename_get_event_item(event_struct);
    char target[256];
    char source[256];
    wav_journal_identity(target, sizeof target, event_item ? event_item->tgt_str : NULL,
                         event_item ? event_item->target_id : 0U);
    wav_journal_identity(source, sizeof source, event_item ? event_item->src_str : NULL,
                         event_item ? event_item->source_id : 0U);
    wav_journal_publish_record rec;
    DSD_MEMSET(&rec, 0, sizeof rec);
    rec.id = id[0] ? id : NULL;
    rec.path = path;
    rec.dir = dir;
    rec.start = start;
    rec.duration_ms = duration_ms;
    rec.rate = rate;
    rec.has_instance = event_struct != NULL;
    rec.instance = event_struct ? event_struct->instance : 0U;
    if (owner) {
        rec.owner = *owner;
    } else {
        rec.owner.kind = DSD_WAV_OWNER_NONE;
        rec.owner.slot = DSD_WAV_OWNER_SLOT_UNKNOWN;
    }
    rec.rdio_queued = rdio_queued;
    rec.failed = failed;
    rec.system = event_item ? event_item->sysid_string : "";
    rec.target = target;
    rec.source = source;
    /* The Signal search visit on the air names the detection it was received on (issue #809): the engine keeps the
       tag until the closing step that ends the visit's reception has published it. */
    rec.has_search = dsd_signal_search_visit_get(&rec.search_session, &rec.search_hit);
    wav_journal_publish(&rec);
}

/* What a per-call segment's journal records name (issue #708), read before its close. */
typedef struct {
    int on; /* a close with options while the journal is active */
    char id[48];
    int64_t duration_ms;
    int rate;
    int failed;
} wav_close_journal;

/* The id a journal record names: none for a segment whose temp name gave none. */
static const char*
wav_close_journal_id(const wav_close_journal* journal) {
    return journal->id[0] ? journal->id : NULL;
}

/* Close the segment, reading what its journal records name first. 0 once closed (or with nothing to close); -1 when
   the close failed, journaled and reported, the file keeping its temp name. */
static int
wav_close_segment(SNDFILE* wav_file, const char* wav_out_filename, const char* dir, wav_close_journal* journal) {
    if (journal->on) {
        (void)wav_temp_id(wav_out_filename, journal->id, sizeof journal->id);
        wav_segment_length(wav_file, &journal->duration_ms, &journal->rate);
    }
    if (wav_file == NULL || wav_segment_close(wav_file, &journal->failed) == 0) {
        return 0;
    }
    /* The header may not hold what was written: the file keeps its temp name, as on a failed rename. */
    if (dsd_wav_recording_note_failure(DSD_WAV_RECORDING_ERROR_CLOSE)) {
        LOG_WARN("Recording %s did not close cleanly; it keeps its temp name, and later close failures are "
                 "counted, not logged\n",
                 wav_out_filename ? wav_out_filename : "");
    }
    if (journal->on) {
        wav_journal_error(wav_close_journal_id(journal), "close", wav_out_filename, dir);
    }
    return -1;
}

/* Called just before an empty segment's removal, by a test (dsd_wav_test_set_discard_hook()); NULL for none. */
static dsd_wav_test_discard_fn s_wav_test_discard_hook;

void
dsd_wav_test_set_discard_hook(dsd_wav_test_discard_fn hook) {
    s_wav_test_discard_hook = hook;
}

/* An empty segment (the header alone) at @p path: removed, and journaled as discarded once it is gone, by its removal
   or because it was already. Any other removal error (a read-only folder, a folder that cannot be searched, a reader
   on Windows that shares no delete) leaves the file: a warning and an `error` record of kind `discard` name it (issue
   #888). The removal's own error decides, not whether the file can still be read. */
static void
wav_close_discard(const char* path, const char* dir, const wav_close_journal* journal) {
    if (s_wav_test_discard_hook != NULL) {
        s_wav_test_discard_hook(path);
    }
    if (dsd_remove_file(path) != 0 && errno != ENOENT) {
        LOG_WARN("Recording %s was to be discarded but could not be removed\n", path);
        if (journal->on) {
            wav_journal_error(wav_close_journal_id(journal), "discard", path, dir);
        }
        return;
    }
    if (journal->on) {
        wav_journal_discard(wav_close_journal_id(journal));
    }
}

/* Whether a close in @p export_mode may give @p row the fallback talkgroup (issue #888 D7): a commit rotation's row,
   which the event layer has kept; an early close's only when the event layer is known to keep it: the row names a
   call, as a number or text, or its protocol's voice never carries identity (X2-TDMA, standalone ProVoice), whose
   identity-less rows are always kept. An EDACS row (an EDACS sync, or ProVoice with a grant's LCN: an EDACS call, not
   standalone ProVoice) names its call by its decoded IDs or by a grant that says an all-call or a group, 0 included
   (dsd_call_edacs_options_name_target()), never by its strings: standard addressing renders placeholders ("LID_UNK",
   "000_AFS_00_000") into them for parties it does not know. Any other identity-less row vouches
   for itself only by media and a positive end, a verdict not known before its commit. The naming test is the twin of
   watchdog_event_row_names_call() (dsd_events.c), the event layer's keep rescue: the two must agree on what names a
   call, except that the rescue keeps EDACS rows by those placeholders, for history, and an early export does not. */
static int
wav_close_allows_fallback(int export_mode, const Event_History* row) {
    if (export_mode == DSD_WAV_EXPORT_COMMITTED) {
        return 1;
    }
    if (export_mode != DSD_WAV_EXPORT_EARLY || row == NULL || row->category != DSD_EVENT_CATEGORY_VOICE) {
        return 0;
    }
    if (row->target_id != 0U || row->source_id != 0U) {
        return 1;
    }
    if (DSD_SYNC_IS_EDACS_ONLY(row->systype) || (DSD_SYNC_IS_PROVOICE(row->systype) && row->channel != 0U)) {
        return dsd_call_edacs_options_name_target(row->systype, row->svc);
    }
    return row->src_str[0] != '\0' || row->tgt_str[0] != '\0'
           || dsd_call_state_protocol_voice_is_anonymous(row->systype);
}

/* The line for a voice row with no talkgroup that may not take the fallback (Event_History::fallback_blocked), once a
   run. */
static void
wav_close_note_fallback_blocked(const Event_History* row) {
    if (row->fallback_blocked != 0U && row->target_id == 0U && row->category == DSD_EVENT_CATEGORY_VOICE
        && wav_recording_fallback_blocked_first_this_run()) {
        LOG_WARN("Rdio export: a call with no talkgroup is recorded but not exported when its ID could not be read (a "
                 "played SDRTrunk roaming or ISSI ID) or it is a YSF call that did not end on its own terminator\n");
    }
}

/* A row with no talkgroup, not exported: said once a run per class while rdio export is on, with no failure line. An
   analog call with no frequency (issue #668); a digital call the fallback would number but has nothing to number it
   by (issue #888 B3); a digital call the fallback may not number (Event_History::fallback_blocked, issue #888),
   whether or not this close would allow the fallback. Any other row the fallback never numbers says nothing, and
   leaves the line for one that it would. */
static void
wav_close_note_rdio_skip(const dsd_opts* opts, const Event_History* row, int allow_fallback) {
    if (row == NULL || opts->rdio_mode == DSD_RDIO_MODE_OFF) {
        return;
    }
    if (row->systype == DSD_SYNC_ANALOG) {
        if (wav_recording_analog_rdio_skip_first_this_run()) {
            LOG_WARN("Rdio export: analog calls with no channel frequency (an audio input has none) are not exported; "
                     "set --rdio-analog-talkgroup to export them under one talkgroup\n");
        }
    } else if (dsd_rdio_call_fallback_eligible(row, allow_fallback)) {
        if (wav_recording_digital_rdio_skip_first_this_run()) {
            LOG_WARN("Rdio export: digital calls with no talkgroup and no channel frequency (an audio input has none) "
                     "are not exported; set --rdio-unknown-talkgroup to export them under one talkgroup\n");
        }
    } else {
        wav_close_note_fallback_blocked(row);
    }
}

/* A recording closed with DSD_WAV_EXPORT_NONE (the event layer's drop path, as at a played file's boundary) is never
   exported. One whose row named a party no ID could be read for (a played SDRTrunk roaming source to an ISSI
   talkgroup, a row the drop path takes since it names nothing) is said as an export's close says it
   (wav_close_note_rdio_skip()), so the run says why such a call stayed local wherever it closes (issue #888). */
static void
wav_close_note_unexported(const dsd_opts* opts, const Event_History* row) {
    if (row != NULL && opts->rdio_mode != DSD_RDIO_MODE_OFF && row->stream_blocked == 0U
        && !DSD_SYNC_IS_YSF(row->systype)) {
        wav_close_note_fallback_blocked(row);
    }
}

/* Export a published recording to rdio-scanner; returns whether an API upload was queued. The row's stream verdict
   (issue #773 D7): a recording whose talkgroup or radio has stream=off stays local, with no DirWatch sidecar and no
   upload. A row the event layer never judged allows it. The talkgroup is dsd_rdio_call_talkgroup()'s: a conventional
   NFM row's frequency in kHz or --rdio-analog-talkgroup (issue #668), a digital row's target, else, when
   @p export_mode allows the fallback (wav_close_allows_fallback()), its frequency in kHz or --rdio-unknown-talkgroup
   (issue #888). A row with none is not exported, without a failure line (wav_close_note_rdio_skip()). */
static int
wav_close_export_rdio(const dsd_opts* opts, const Event_History_I* event_struct, const Event_History* event_item,
                      const char* path, time_t opened, time_t started, int export_mode) {
    int rdio_queued = 0;
    if (export_mode == DSD_WAV_EXPORT_NONE) {
        wav_close_note_unexported(opts, event_item);
        return 0;
    }
    if (event_item != NULL && event_item->stream_blocked != 0U) {
        return 0;
    }
    const int allow_fallback = wav_close_allows_fallback(export_mode, event_item);
    if (dsd_rdio_call_talkgroup(opts, event_item, allow_fallback) == 0U) {
        wav_close_note_rdio_skip(opts, event_item, allow_fallback);
        return 0;
    }
    if (dsd_rdio_export_call_fallback(opts, event_struct, path, opened, started, allow_fallback, &rdio_queued) != 0) {
        LOG_WARN("Rdio export failed for %s\n", path);
    }
    return rdio_queued;
}

/* @p analog_name names an NFM recording that has no row (its teardown, issue #668); NULL for every other close. */
static SNDFILE*
wav_close_and_publish(SNDFILE* wav_file, const dsd_opts* opts, const char* wav_out_filename, const char* dir,
                      const Event_History_I* event_struct, time_t opened, time_t started, int export_mode,
                      const dsd_analog_wav_name* analog_name, const dsd_wav_owner* owner) {
    /* Only a close with options is journaled: the analog teardown's (no options, no row) writes nothing. */
    wav_close_journal journal;
    DSD_MEMSET(&journal, 0, sizeof journal);
    journal.on = opts != NULL && wav_journal_active();
    if (wav_close_segment(wav_file, wav_out_filename, dir, &journal) != 0) {
        return NULL;
    }

    if (wav_out_filename == NULL || wav_out_filename[0] == '\0') {
        return NULL;
    }

    const Event_History* event_item = wav_rename_get_event_item(event_struct);
    wav_rename_metadata metadata;
    DSD_MEMSET(&metadata, 0, sizeof(metadata));
    wav_rename_build_metadata(event_item, analog_name, &metadata);

    char new_filename[2000];
    DSD_MEMSET(new_filename, 0, sizeof(new_filename));
    wav_rename_build_final_filename(new_filename, sizeof(new_filename), dir, &metadata);

    const int64_t size = dsd_wav_file_size_or_negative(wav_out_filename);
    if (size == 44) {
        wav_close_discard(wav_out_filename, dir, &journal);
        wav_file = NULL;
        return wav_file;
    }

    /* Never over an earlier recording (issue #661); any failure but a taken name keeps the temp file, as before. */
    if (!wav_publish_noreplace(wav_out_filename, new_filename, sizeof(new_filename), dir, &metadata)) {
        if (dsd_wav_recording_note_failure(DSD_WAV_RECORDING_ERROR_PUBLISH)) {
            LOG_ERROR("Error - could not rename wav file %s -> %s; later rename failures are counted, not logged\n",
                      wav_out_filename, new_filename);
        }
        if (journal.on) {
            wav_journal_error(wav_close_journal_id(&journal), "publish", wav_out_filename, dir);
        }
        return NULL;
    }

    const int64_t final_size = dsd_wav_file_size_or_negative(new_filename);
    if (final_size == 44) {
        wav_close_discard(new_filename, dir, &journal);
        wav_file = NULL;
        return wav_file;
    }

    int rdio_queued = 0;
    if (opts && final_size > 44) {
        rdio_queued = wav_close_export_rdio(opts, event_struct, event_item, new_filename, opened, started, export_mode);
    }
    if (journal.on) {
        wav_journal_published(journal.id, new_filename, dir, event_struct,
                              dsd_rdio_recording_start(event_item, opened, started), journal.duration_ms, journal.rate,
                              owner, rdio_queued, journal.failed);
    }

    wav_file = NULL;
    return wav_file;
}

SNDFILE*
close_and_rename_wav_file_ex(SNDFILE* wav_file, const dsd_opts* opts, const char* wav_out_filename, const char* dir,
                             const Event_History_I* event_struct, time_t opened, int export_mode,
                             const dsd_wav_owner* owner) {
    return wav_close_and_publish(wav_file, opts, wav_out_filename, dir, event_struct, opened, 0, export_mode, NULL,
                                 owner);
}

SNDFILE*
close_and_rename_analog_wav_file(SNDFILE* wav_file, const char* wav_out_filename, const char* dir,
                                 const dsd_analog_wav_name* name) {
    /* With no parts kept, the name has none: ANALOG_FREQ_UNKNOWN. The date and time are the close's, as with no row. */
    static const dsd_analog_wav_name k_no_name = {0};
    return wav_close_and_publish(wav_file, NULL, wav_out_filename, dir, NULL, 0, 0, DSD_WAV_EXPORT_NONE,
                                 name ? name : &k_no_name, NULL);
}

SNDFILE*
discard_analog_wav_file(SNDFILE* wav_file, const char* wav_out_filename) {
    /* Through the segment table, so a short write's latch goes with the handle. A close that fails still removes the
       file: none of it was to be kept. Nothing is journaled; what its open or a write reported stays. */
    (void)wav_segment_close(wav_file, NULL);
    if (wav_out_filename != NULL && wav_out_filename[0] != '\0' && dsd_remove_file(wav_out_filename) != 0
        && dsd_wav_file_size_or_negative(wav_out_filename) >= 0) {
        LOG_WARN("Unused call recording %s could not be removed\n", wav_out_filename);
    }
    return NULL;
}

SNDFILE*
close_and_publish_call_wav_ex(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                              const char* wav_out_filename, const char* dir, time_t opened, time_t started) {
    /* The policy as it is at the close: an import or edit applied since the row's last render counts. */
    dsd_event_refresh_stream_verdict(opts, state, slot);
    const Event_History_I* event_struct =
        (state && state->event_history_s && slot < 2U) ? &state->event_history_s[slot] : NULL;
    dsd_wav_owner owner = {DSD_WAV_OWNER_NONE, slot, 0U, 0U};
    /* The epoch whose staged row names the file: its commit links the recording to the row (issue #708). Read before
       the close, outside the event layer's lock, which none of these closers holds. */
    if (event_struct && opts && wav_journal_active()) {
        owner.epoch = dsd_call_state_pending_row_epoch(state, slot);
        owner.kind = owner.epoch != 0U ? DSD_WAV_OWNER_PENDING : DSD_WAV_OWNER_NONE;
    }
    /* Before the row's keep verdict: the fallback only for a row that names a call (issue #888 D7). */
    return wav_close_and_publish(wav_file, opts, wav_out_filename, dir, event_struct, opened, started,
                                 DSD_WAV_EXPORT_EARLY, NULL, &owner);
}

SNDFILE*
close_and_publish_call_wav(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                           const char* wav_out_filename, const char* dir, time_t opened) {
    return close_and_publish_call_wav_ex(wav_file, opts, state, slot, wav_out_filename, dir, opened, 0);
}

SNDFILE*
open_static_wav_file(const char* path) {
    SF_INFO info;
    info.samplerate = 8000; //8000
    info.channels = 2;      //2 channel for stereo output
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE;
    SNDFILE* wav = sf_open(path, SFM_RDWR, &info); //RDWR will append to file instead of overwrite file
    if (wav == NULL) {
        LOG_ERROR("Error - could not open wav output file %s\n", path);
    }
    return wav;
}

void
openWavOutFileLR(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);
    opts->wav_out_f = open_static_wav_file(opts->wav_out_file);
}

SNDFILE*
open_raw_wav_file(const dsd_opts* opts, const char* path) {
    SF_INFO info;
    /* The analog sink rate: every block is converted to it, whatever rate the input runs at (issue #633). */
    info.samplerate = dsd_opts_analog_sink_rate_hz(opts);
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE;
    SNDFILE* wav = sf_open(path, SFM_WRITE, &info);
    if (wav == NULL) {
        LOG_ERROR("Error - could not open raw wav output file %s\n", path);
    }
    return wav;
}

void
openWavOutFileRaw(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);
    opts->wav_out_raw = open_raw_wav_file(opts, opts->wav_out_file_raw);
}

/* Test seam (symbol_capture_test_support.h): the open, fflush() and fclose() a symbol capture makes; NULL for the real
   ones. */
static dsd_symbol_capture_test_io_fn s_symbol_capture_test_flush;
static dsd_symbol_capture_test_io_fn s_symbol_capture_test_close;
static dsd_symbol_capture_test_open_fn s_symbol_capture_test_open;

void
dsd_symbol_capture_test_set_open(dsd_symbol_capture_test_open_fn open_fn) {
    s_symbol_capture_test_open = open_fn;
}

static FILE*
symbol_capture_open(const char* path, const char* mode, int* out_opened) {
    return s_symbol_capture_test_open != NULL ? s_symbol_capture_test_open(path, mode, out_opened)
                                              : dsd_fopen_private_ex(path, mode, out_opened);
}

void
dsd_symbol_capture_test_set_io(dsd_symbol_capture_test_io_fn flush_fn, dsd_symbol_capture_test_io_fn close_fn) {
    s_symbol_capture_test_flush = flush_fn;
    s_symbol_capture_test_close = close_fn;
}

static int
symbol_capture_flush(FILE* fp) {
    return s_symbol_capture_test_flush != NULL ? s_symbol_capture_test_flush(fp) : fflush(fp);
}

static int
symbol_capture_close(FILE* fp) {
    return s_symbol_capture_test_close != NULL ? s_symbol_capture_test_close(fp) : fclose(fp);
}

/* A manual open ("wb") that just emptied the file Replay last names: Replay last no longer points at it, so a capture
   that then fails (its header, its close) leaves no Replay last of an emptied file; a clean close names it again
   (closeSymbolOutFile()). The same file by identity, or by name when either cannot be read. */
static void
symbol_capture_forget_truncated_last(dsd_opts* opts) {
    if (opts->symbol_capture_last[0] == '\0') {
        return;
    }
    int same = 0;
    if (dsd_path_same_file(opts->symbol_capture_last, opts->symbol_out_file, &same) != 0) {
        same = strcmp(opts->symbol_capture_last, opts->symbol_out_file) == 0;
    }
    if (same) {
        opts->symbol_capture_last[0] = '\0';
    }
}

/* Open opts->symbol_out_file as the capture (issue #1023): 0 once its header is on disk, else -1 with the capture off,
   reported here and nowhere else. The capture it replaces closes first, and is what Replay last replays. Automatic mode
   (the hourly rotation) is set only by an automatic open that succeeded; any other open leaves it off. */
static int
open_symbol_out_file_as(dsd_opts* opts, dsd_state* state, int automatic) {
    closeSymbolOutFile(opts, state);
    opts->symbol_out_file_is_auto = 0;
    /* An automatic name has one-second resolution: a file that already has it is an earlier capture, never
       truncated. */
    int created = 0;
    FILE* fp = symbol_capture_open(opts->symbol_out_file, automatic ? "wbx" : "wb", &created);
    if (fp == NULL) {
        const int err = errno;
        if (automatic && created) {
            /* The exclusive open created the file but no stream over it: remove what this attempt made, so the name
               is free again. An earlier capture of that name is never opened (EEXIST), so never removed. */
            (void)dsd_remove_file(opts->symbol_out_file);
        } else if (created) {
            /* A manual open emptied the file before its stream failed: as after an open that worked. */
            symbol_capture_forget_truncated_last(opts);
        }
        errno = err;
        if (automatic && err == EEXIST) {
            LOG_ERROR("Error - symbol capture file %s already exists; it was not overwritten\n", opts->symbol_out_file);
        } else {
            LOG_ERROR("Error - could not open symbol capture file %s\n", opts->symbol_out_file);
        }
        return -1;
    }
    if (!automatic) {
        symbol_capture_forget_truncated_last(opts);
    }
    const unsigned char header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0,
    };
    /* Flushed now: a buffered header the file cannot take would otherwise fail only at a write nobody checks. */
    const int written = fwrite(header, 1, sizeof(header), fp) == sizeof(header);
    if (!written || symbol_capture_flush(fp) != 0) {
        (void)symbol_capture_close(fp);
        LOG_ERROR("Error - could not write symbol capture header to %s; capture is off\n", opts->symbol_out_file);
        if (automatic) {
            /* The exclusive open created this file, so removing it takes nothing that was there before. */
            (void)dsd_remove_file(opts->symbol_out_file);
        }
        return -1;
    }
    opts->symbol_out_f = fp;
    /* The name this capture is written under: a rotation or a new capture renames symbol_out_file before it
       closes this one (issue #634). */
    DSD_SNPRINTF(opts->symbol_out_open_path, sizeof opts->symbol_out_open_path, "%s", opts->symbol_out_file);
    if (automatic) {
        opts->symbol_out_file_creation_time = dsd_decode_time();
        opts->symbol_out_file_is_auto = 1;
    }
    return 0;
}

int
openSymbolOutFile(dsd_opts* opts, dsd_state* state) {
    return open_symbol_out_file_as(opts, state, 0);
}

int
open_auto_symbol_out_file(dsd_opts* opts, dsd_state* state) {
    const time_t now = dsd_decode_time();
    char timestr[7];
    char datestr[9];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
    DSD_SNPRINTF(opts->symbol_out_file, sizeof(opts->symbol_out_file), "%s_%s_dibit_capture.bin", datestr, timestr);
    return open_symbol_out_file_as(opts, state, 1);
}

void
closeSymbolOutFile(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);

    if (opts->symbol_out_f) {
        /* A record write that failed (a full disk, a size limit) leaves the stream's error indicator, which a close
           that then succeeds does not clear: such a capture is no Replay last either. */
        const int write_failed = ferror(opts->symbol_out_f) != 0;
        const int closed = symbol_capture_close(opts->symbol_out_f);
        opts->symbol_out_f = NULL;
        if (write_failed) {
            LOG_ERROR("Error - writing symbol capture file %s failed; its symbols may be missing\n",
                      opts->symbol_out_open_path);
        } else if (closed != 0) {
            /* Its last records may be lost: no Replay last of a capture that did not close cleanly. */
            LOG_ERROR("Error - symbol capture file %s did not close cleanly; its last symbols may be missing\n",
                      opts->symbol_out_open_path);
        } else if (opts->symbol_out_open_path[0] != '\0') {
            /* A capture that got as far as its header is what Replay last replays (issue #634). */
            DSD_SNPRINTF(opts->symbol_capture_last, sizeof opts->symbol_capture_last, "%s", opts->symbol_out_open_path);
        }
    }
    opts->symbol_out_open_path[0] = '\0';
}

void
rotate_symbol_out_file(dsd_opts* opts, dsd_state* state) {
    if (opts->symbol_out_f && opts->symbol_out_file_is_auto == 1) {
        if ((dsd_decode_time() - opts->symbol_out_file_creation_time) >= 3600) //3600 is one hour in seconds
        {
            if (open_auto_symbol_out_file(opts, state) != 0) {
                /* The opener logged why; the capture is off and rotates no more (issue #1023). */
                if (state != NULL) {
                    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg,
                                 "Failed: Symbol capture rotation -> %s; capture stopped (see log)",
                                 opts->symbol_out_file);
                    dsd_state_toast_publish(state, dsd_realtime_time() + 4);
                }
                return;
            }

            //add a system event to echo in the event history
            char event_str[2000];
            DSD_MEMSET(event_str, 0, sizeof(event_str));
            DSD_SNPRINTF(event_str, sizeof(event_str), "DSD-neo Dibit Capture File Rotated: %s;",
                         opts->symbol_out_file);
            (void)dsd_event_emit_system_notice(opts, state, 0U, event_str);
        }
    }
}

//take len amount of bits and pack into x amount of bytes (asymmetrical)
void
pack_ambe(const char* input, uint8_t* output, int len) {
    int i = 0;
    int k = len % 8;
    for (i = 0; i < len; i++) {
        output[i / 8] <<= 1;
        output[i / 8] |= (uint8_t)input[i];
    }
    // If any leftover bits that don't flush the last byte fully packed, shift them over left
    if (k) {
        output[i / 8] <<= 8 - k;
    }
}

//unpack byte array with ambe data into a 49-bit bitwise array
void
unpack_ambe(const uint8_t* input, char* ambe) {
    // Contract: input spans at least 7 octets, ambe at least 49 bit elements.
    dsd_unpack_bytes_to_bits(input, 7U, (uint8_t*)ambe, 49U, 6U);
    ambe[48] = input[6] >> 7;
}

//recover previous IV for SDRTrunk .mbe files when P25p1
static uint64_t
reverse_lfsr_64_to_len(const dsd_opts* opts, uint8_t* iv, int16_t len) {

    uint64_t lfsr = 0;
    uint64_t bit2 = 0;

    lfsr = ((uint64_t)iv[0] << 56ULL) + ((uint64_t)iv[1] << 48ULL) + ((uint64_t)iv[2] << 40ULL)
           + ((uint64_t)iv[3] << 32ULL) + ((uint64_t)iv[4] << 24ULL) + ((uint64_t)iv[5] << 16ULL)
           + ((uint64_t)iv[6] << 8ULL) + ((uint64_t)iv[7] << 0ULL);

    DSD_MEMSET(iv, 0, 8 * sizeof(uint8_t));

    for (int16_t cnt = 0; cnt < len; cnt++) {
        //63,61,45,37,27,14
        // Polynomial is C(x) = x^64 + x^62 + x^46 + x^38 + x^27 + x^15 + 1

        //basically, just get the taps at the +1 position on all but MSB, then check the LSB and configure bit as required
        uint64_t bit1 = ((lfsr >> 62) ^ (lfsr >> 46) ^ (lfsr >> 38) ^ (lfsr >> 27) ^ (lfsr >> 15)) & 0x1;
        bit2 = lfsr & 1;
        if (bit1 == bit2) {
            bit2 = 0;
        } else {
            bit2 = 1;
        }

        //just run this in reverse of normal LFSR
        lfsr = (lfsr >> 1) | (bit2 << 63);
    }

    for (int16_t i = 0; i < 8; i++) {
        iv[i] = (lfsr >> (56 - (i * 8))) & 0xFF;
    }

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " RV LFSR(%02d): ", len);
        for (int16_t i = 0; i < 8; i++) {
            DSD_FPRINTF(stderr, "%02X", iv[i]);
        }
        DSD_FPRINTF(stderr, ";");
    }

    return bit2;
}

static void
sdrtrunk_lfsr_64_to_128(uint8_t* iv) {
    uint64_t lfsr = 0;

    lfsr = ((uint64_t)iv[0] << 56ULL) + ((uint64_t)iv[1] << 48ULL) + ((uint64_t)iv[2] << 40ULL)
           + ((uint64_t)iv[3] << 32ULL) + ((uint64_t)iv[4] << 24ULL) + ((uint64_t)iv[5] << 16ULL)
           + ((uint64_t)iv[6] << 8ULL) + ((uint64_t)iv[7] << 0ULL);

    uint8_t cnt = 0;
    uint8_t x = 64;
    for (cnt = 0; cnt < 64; cnt++) {
        // Polynomial is C(x) = x^64 + x^62 + x^46 + x^38 + x^27 + x^15 + 1
        uint64_t bit = ((lfsr >> 63) ^ (lfsr >> 61) ^ (lfsr >> 45) ^ (lfsr >> 37) ^ (lfsr >> 26) ^ (lfsr >> 14)) & 0x1;
        lfsr = (lfsr << 1) | bit;
        iv[x / 8] = (uint8_t)((iv[x / 8] << 1) + bit);
        x++;
    }
}

static unsigned long long
sdrtrunk_u64_from_be8(const uint8_t* v) {
    return ((unsigned long long)v[0] << 56ULL) | ((unsigned long long)v[1] << 48ULL)
           | ((unsigned long long)v[2] << 40ULL) | ((unsigned long long)v[3] << 32ULL)
           | ((unsigned long long)v[4] << 24ULL) | ((unsigned long long)v[5] << 16ULL)
           | ((unsigned long long)v[6] << 8ULL) | ((unsigned long long)v[7] << 0ULL);
}

static uint8_t
hex_pair_to_u8_or_zero(const char* in) {
    if (!in) {
        return 0;
    }
    const int hi = dsd_hex_nibble_value((unsigned char)in[0]);
    const int lo = dsd_hex_nibble_value((unsigned char)in[1]);
    if (hi < 0 || lo < 0) {
        return 0;
    }
    return (uint8_t)(((uint8_t)hi << 4U) | (uint8_t)lo);
}

//convert a user string into a uint8_t array
uint16_t
parse_raw_user_string(const char* input, uint8_t* output, size_t out_cap) {
    if (!input || !output || out_cap == 0) {
        return 0;
    }

    // Since we want this as octets, get strlen value, then divide by two
    size_t in_len = strlen((const char*)input);
    if (in_len == 0) {
        return 0;
    }

    // If odd number of nibbles, logically pad the missing low nibble with zero.
    if (in_len & 1U) {
        in_len++; // treat as if one extra nibble was provided
    }

    // Number of octets we intend to produce from input
    size_t want_octets = in_len / 2U;
    // Respect the capacity of the output buffer
    size_t max_octets = out_cap;
    if (want_octets > max_octets) {
        want_octets = max_octets;
    }

    char octet_char[3];
    octet_char[2] = '\0';
    size_t k = 0; // input nibble offset

    for (size_t i = 0; i < want_octets; i++) {
        // Copy up to two hex chars (nibbles); guard against reading past input
        octet_char[0] = '\0';
        octet_char[1] = '\0';
        for (int c = 0; c < 2; c++) {
            size_t pos = k + (size_t)c;
            if (pos < strlen(input)) {
                octet_char[c] = input[pos];
            } else {
                // logical pad with zero if input ended (only possible on odd nibble)
                octet_char[c] = '0';
            }
        }
        // Parse two nibbles into a byte
        output[i] = hex_pair_to_u8_or_zero(octet_char);
        k += 2;
    }

    return (uint16_t)want_octets;
}

enum {
    SDRTRUNK_KS_BYTES = 384,
};

static int
sdrtrunk_build_rc4_keystream_bytes(const dsd_state* state, uint16_t key_id, const uint8_t iv64[8], int rc4_db,
                                   int rc4_mod, uint8_t* ks_bytes, size_t ks_cap) {
    if (!state || !iv64 || !ks_bytes || ks_cap < SDRTRUNK_KS_BYTES) {
        return 0;
    }

    // The imported key when present (an imported zero included), else the direct one.
    const int imported = keyring_kid_scalar_present(state, key_id);
    if (!imported && !dsd_key_scalar_present(state, 0)) {
        return 0;
    }
    unsigned long long int rc4_key = imported ? state->rkey_array[key_id] : state->R;

    uint8_t rc4_kiv[13];
    DSD_MEMSET(rc4_kiv, 0, sizeof(rc4_kiv));
    rc4_kiv[0] = (uint8_t)((rc4_key >> 32ULL) & 0xFFULL);
    rc4_kiv[1] = (uint8_t)((rc4_key >> 24ULL) & 0xFFULL);
    rc4_kiv[2] = (uint8_t)((rc4_key >> 16ULL) & 0xFFULL);
    rc4_kiv[3] = (uint8_t)((rc4_key >> 8ULL) & 0xFFULL);
    rc4_kiv[4] = (uint8_t)((rc4_key >> 0ULL) & 0xFFULL);
    if (rc4_mod == 9) {
        DSD_MEMCPY(rc4_kiv + 5, iv64 + 4, 4);
    } else {
        DSD_MEMCPY(rc4_kiv + 5, iv64, 8);
    }
    // codeql[cpp/weak-cryptographic-algorithm] RC4 is required for active radio protocol interoperability.
    rc4_block_output(rc4_db, rc4_mod, SDRTRUNK_KS_BYTES, rc4_kiv, ks_bytes);
    return 1;
}

static int
sdrtrunk_build_des_keystream_bytes(const dsd_state* state, uint16_t key_id, const uint8_t iv64[8], int protocol,
                                   uint8_t* ks_bytes, size_t ks_cap, size_t* skip_bytes) {
    if (!state || !iv64 || !ks_bytes || !skip_bytes || ks_cap < SDRTRUNK_KS_BYTES) {
        return 0;
    }

    // NXDN without the keyloader keys from the direct key alone; otherwise the imported key when present (an imported
    // zero included), and the direct one when nothing was imported, except for NXDN under the keyloader.
    const int imported = !(protocol == 3 && state->keyloader != 1) && keyring_kid_scalar_present(state, key_id);
    const int direct_allowed = protocol != 3 || state->keyloader != 1;
    if (!imported && !(direct_allowed && dsd_key_scalar_present(state, 0))) {
        return 0;
    }
    unsigned long long int des_key = imported ? state->rkey_array[key_id] : state->R;

    unsigned long long int iv_u64 = sdrtrunk_u64_from_be8(iv64);
    // codeql[cpp/weak-cryptographic-algorithm] DES is required for active radio protocol interoperability.
    des_ofb_keystream_output(iv_u64, des_key, ks_bytes, SDRTRUNK_KS_BYTES / 8);
    *skip_bytes = (protocol == 1) ? 19u : 8u;
    return 1;
}

// @p words: the ALG's key width in 64-bit segments; the key must be that wide (by import flags, zero values allowed).
static int
sdrtrunk_load_aes_key(const dsd_state* state, uint16_t key_id, int strict_lookup, unsigned int words, uint8_t key[32]) {
    uint64_t key_words[4];
    if (strict_lookup && state->keyloader != 1) {
        key_words[0] = state->K1;
        key_words[1] = state->K2;
        key_words[2] = state->K3;
        key_words[3] = state->K4;
    } else {
        key_words[0] = state->rkey_array[key_id];
        key_words[1] = state->rkey_array[key_id + 0x101];
        key_words[2] = state->rkey_array[key_id + 0x201];
        key_words[3] = state->rkey_array[key_id + 0x301];
    }
    // Imported material is present by its import flags (an all-zero key included) and must reach the ALG's width; the
    // direct K1..K4 key by dsd_key_direct_words_complete().
    int present = (strict_lookup && state->keyloader != 1) ? dsd_key_direct_words_complete(state, words)
                                                           : keyring_kid_aes_segments(state, key_id) >= (int)words;
    if (!present && !strict_lookup) {
        key_words[0] = state->K1;
        key_words[1] = state->K2;
        key_words[2] = state->K3;
        key_words[3] = state->K4;
        present = dsd_key_direct_words_complete(state, words);
    }
    if (!present) {
        return 0;
    }
    for (unsigned word = 0; word < 4U; word++) {
        for (unsigned byte = 0; byte < 8U; byte++) {
            key[word * 8U + byte] = (uint8_t)(key_words[word] >> (56U - byte * 8U));
        }
    }
    return 1;
}

static int
sdrtrunk_expand_aes_iv(const dsd_state* state, uint8_t alg_id, int protocol, const uint8_t mi_bytes[8],
                       uint8_t iv[16]) {
    const uint64_t mi = sdrtrunk_u64_from_be8(mi_bytes);
    if (alg_id == 0x24 || alg_id == 0x25) {
        if (mi > UINT32_MAX || !DSD_SYNC_IS_DMR(state->synctype)) {
            return 0;
        }
        (void)dmr_aes_expand_iv((uint32_t)mi, iv);
    } else if (protocol == 3) {
        nxdn_lfsr128_expand_iv_from_mi64(mi, iv);
    } else {
        DSD_MEMCPY(iv, mi_bytes, 8);
        sdrtrunk_lfsr_64_to_128(iv);
    }
    return 1;
}

/* The AES key size a replayed record's algorithm uses: NXDN AES, P25 0x84 and DMR 0x25 are AES-256, the rest
   (P25 0x89, DMR 0x24) AES-128. */
static dsd_aes_key_size
sdrtrunk_aes_key_size(uint8_t alg_id, int nxdn) {
    return (nxdn || alg_id == 0x84 || alg_id == 0x25) ? DSD_AES_KEY_256 : DSD_AES_KEY_128;
}

static int
sdrtrunk_build_aes_keystream_bytes(const dsd_state* state, uint16_t key_id, uint8_t alg_id, const uint8_t iv64[8],
                                   int protocol, uint8_t* ks_bytes, size_t ks_cap, size_t* skip_bytes) {
    if (!state || !iv64 || !ks_bytes || !skip_bytes || ks_cap < SDRTRUNK_KS_BYTES) {
        return 0;
    }
    const int dmr_aes = alg_id == 0x24 || alg_id == 0x25;
    const int nxdn = protocol == 3;
    const dsd_aes_key_size key_size = sdrtrunk_aes_key_size(alg_id, nxdn);
    uint8_t aes_key[32];
    // The key words the algorithm uses: an AES-128 key is two, an AES-256 key four.
    const unsigned int words = key_size == DSD_AES_KEY_256 ? 4U : 2U;
    if (!sdrtrunk_load_aes_key(state, key_id, dmr_aes || nxdn, words, aes_key)) {
        return 0;
    }
    uint8_t aes_iv[16] = {0};
    if (!sdrtrunk_expand_aes_iv(state, alg_id, protocol, iv64, aes_iv)) {
        return 0;
    }
    aes_ofb_keystream_output(aes_iv, aes_key, ks_bytes, key_size, SDRTRUNK_KS_BYTES / 16);
    *skip_bytes = (protocol == 1) ? 27u : 16u;
    return 1;
}

static int
sdrtrunk_build_voice_keystream_bytes(const dsd_state* state, uint8_t alg_id, uint16_t key_id, const uint8_t iv64[8],
                                     int rc4_db, int rc4_mod, int protocol, uint8_t* ks_bytes, size_t ks_cap,
                                     size_t* skip_bytes) {
    if (!skip_bytes) {
        return 0;
    }
    *skip_bytes = 0;
    if (protocol == 3) {
        if (alg_id == 2) {
            return sdrtrunk_build_des_keystream_bytes(state, key_id, iv64, protocol, ks_bytes, ks_cap, skip_bytes);
        }
        if (alg_id == 3) {
            return sdrtrunk_build_aes_keystream_bytes(state, key_id, alg_id, iv64, protocol, ks_bytes, ks_cap,
                                                      skip_bytes);
        }
        return 0;
    }
    if (alg_id == 0xAA || alg_id == 0x21) {
        return sdrtrunk_build_rc4_keystream_bytes(state, key_id, iv64, rc4_db, rc4_mod, ks_bytes, ks_cap);
    }
    if (alg_id == 0x81) {
        return sdrtrunk_build_des_keystream_bytes(state, key_id, iv64, protocol, ks_bytes, ks_cap, skip_bytes);
    }
    if (alg_id == 0x84 || alg_id == 0x89 || alg_id == 0x24 || alg_id == 0x25) {
        return sdrtrunk_build_aes_keystream_bytes(state, key_id, alg_id, iv64, protocol, ks_bytes, ks_cap, skip_bytes);
    }
    return 0;
}

static int
sdrtrunk_build_voice_keystream_bits(const dsd_state* state, uint8_t alg_id, uint16_t key_id, const uint8_t iv64[8],
                                    int rc4_db, int rc4_mod, int protocol, uint8_t* out_bits, size_t out_bits_cap) {
    if (!state || !iv64 || !out_bits || out_bits_cap < 8) {
        return 0;
    }

    uint8_t ks_bytes[SDRTRUNK_KS_BYTES];
    DSD_MEMSET(ks_bytes, 0, sizeof(ks_bytes));

    size_t skip_bytes = 0;
    if (!sdrtrunk_build_voice_keystream_bytes(state, alg_id, key_id, iv64, rc4_db, rc4_mod, protocol, ks_bytes,
                                              sizeof(ks_bytes), &skip_bytes)) {
        return 0;
    }

    if (SDRTRUNK_KS_BYTES <= skip_bytes) {
        return 0;
    }

    DSD_MEMSET(out_bits, 0, out_bits_cap);
    // Filling whatever of the keystream fits the caller's buffer is the intent here.
    const size_t unpack_bytes = SDRTRUNK_KS_BYTES - skip_bytes;
    dsd_unpack_bytes_to_bits_truncating(ks_bytes + skip_bytes, sizeof(ks_bytes) - skip_bytes, out_bits, out_bits_cap,
                                        unpack_bytes);
    return 1;
}

static void
sdrtrunk_decode_voice_dibits(const char* input, size_t input_nibbles, uint8_t* dibits) {
    for (size_t i = 0; i < input_nibbles; i++) {
        const int parsed = dsd_hex_nibble_value((unsigned char)input[i]);
        const uint8_t nibble = (parsed < 0) ? 0U : (uint8_t)parsed;
        dibits[(i * 2U) + 0U] = (nibble >> 2) & 0x3U;
        dibits[(i * 2U) + 1U] = nibble & 0x3U;
    }
}

/* @p ks NULL: a protocol with no keystream (ProVoice, YSF), whose bits stay as they are. */
static uint16_t
sdrtrunk_apply_keystream(char* frame_bits, size_t frame_bits_len, const uint8_t* ks, uint16_t ks_idx) {
    if (ks == NULL) {
        return ks_idx;
    }
    for (size_t i = 0; i < frame_bits_len; i++) {
        frame_bits[i] ^= ks[(ks_idx++) % 3000];
    }
    return ks_idx;
}

/* The superframe's late-entry MI, when @p complete (every one of its 18 frames gave its fragment) and it decodes. */
static void
sdrtrunk_dmr_process_late_entry_mi(dsd_state* state, int complete) {
    if (!state) {
        return;
    }

    const uint8_t slot_idx = (state->currentslot == 1) ? 1U : 0U;
    if (slot_idx != 0U) {
        return;
    }

    if (state->payload_mi != 0) {
        state->payload_mi = dmr_mi_advance32((uint32_t)state->payload_mi);
    }

    dsd_dmr_late_entry_result result = {0};
    if (!complete || !dsd_dmr_late_entry_decode(&state->late_entry_mi_fragment[slot_idx][0][0], &result)) {
        return;
    }

    if (state->payload_mi != result.mi && result.crc_ok) {
        state->payload_mi = result.mi;
    }
}

static void
purge_audio_buffers_if_needed(dsd_state* state) {
    if (state->audio_out_idx2 >= 800000) {
        state->audio_out_float_buf_p = state->audio_out_float_buf + 100;
        state->audio_out_buf_p = state->audio_out_buf + 100;
        DSD_MEMSET(state->audio_out_float_buf, 0, 100 * sizeof(float));
        DSD_MEMSET(state->audio_out_buf, 0, 100 * sizeof(short));
        state->audio_out_idx2 = 0;
    }
}

/* Set while a played file not in SDRTrunk's own shape plays (read_sdrtrunk_json_format()): its audio is played, written
   to the static WAV and captured as any other's, but none of it to the per-call recording, so it leaves no per-call
   recording to publish or export (issue #888). Decoder thread only. */
static int s_sdrtrunk_per_call_off;

// Playback settles crypto itself (decode_audio_is_allowed), so its recordings,
// WAV and MBE capture, answer to the replayed call's talkgroup policy alone; the
// call is on slot 0.
static int
sdrtrunk_json_record_allowed(const dsd_opts* opts, const dsd_state* state) {
    int allow = 0;
    return dsd_audio_record_policy_gate_slot(opts, state, 0, &allow) == 0 && allow;
}

static int
decode_audio_is_allowed(uint8_t is_enc, uint8_t ks_available) {
    return (is_enc == 0 || ks_available == 1) ? 1 : 0;
}

// Every synthesized frame, speech or silence, goes through the voice chain as soon as it is made, before the
// decrypt-or-mute decision (issue #653), as the vocoder runs it: playback, the static WAV and the per-call WAV then
// carry the same filtered, gained samples in both output formats, and a withheld frame still moves the filter and gain
// on. The export's own encryption flag and keystream say whether the frame was decrypted; playback is admitted.
static void
sdrtrunk_chain_frame(const dsd_opts* opts, dsd_state* state, dsd_voice_media media, uint8_t is_enc,
                     uint8_t ks_available) {
    const dsd_voice_frame_info info = {(uint8_t)media, (uint8_t)decode_audio_is_allowed(is_enc, ks_available), 1U, 0U};
    dsd_voice_chain_run(opts, state, 0, state->audio_out_temp_buf, &info);
}

// The chained frame's consumers share short staging in both output formats. A file not in SDRTrunk's own shape writes
// nothing to the per-call recording (s_sdrtrunk_per_call_off).
static void
run_decode_audio_output_path(dsd_opts* opts, dsd_state* state) {
    dsd_voice_stage_short_left(opts, state);
    const int record = sdrtrunk_json_record_allowed(opts, state);
    if (record && opts->wav_out_f != NULL && opts->dmr_stereo_wav == 1 && s_sdrtrunk_per_call_off == 0) {
        writeSynthesizedVoice(opts, state);
    }
    if (record && opts->wav_out_f != NULL && opts->static_wav_file == 1) {
        writeSynthesizedVoiceMS(opts, state);
    }

    if (opts->audio_out == 1) {
        if (opts->static_wav_file == 1 || opts->dmr_stereo_wav == 1) {
            playSynthesizedVoice(opts, state);
        } else {
            playSynthesizedVoiceMS(opts, state);
        }
    } else if (opts->audio_out == 0) {
        purge_audio_buffers_if_needed(state);
    }
}

static void
store_sdrtrunk_decode_result(dsd_state* state, int ret, const mbe_process_result* result) {
    if (ret < 0) {
        state->errs = 0;
        state->errs2 = 0;
        return;
    }
    state->errs = ((result->flags & MBE_PROCESS_FLAG_C0_VALID) != 0u) ? result->c0_errors : result->total_errors;
    state->errs2 = result->total_errors;
}

static void
store_sdrtrunk_process_result(dsd_state* state, int ret, const mbe_process_result* result) {
    if (ret < 0) {
        mbe_synthesizeSilencef(state->audio_out_temp_buf);
        state->errs = 0;
        state->errs2 = 0;
        state->err_str[0] = '\0';
        return;
    }
    dsd_mbe_float_to_pcm16_scale(state->audio_out_temp_buf);
    store_sdrtrunk_decode_result(state, ret, result);
    mbe_formatProcessResult(state->err_str, sizeof(state->err_str), result);
}

/* The frame's DMR late-entry MI fragment @p fragment, stored at its place in the superframe during a late entry. */
static void
ambe2_store_late_entry_fragment(dsd_state* state, uint8_t dmra_le, const int* ambe2_counter, uint8_t fragment) {
    if (dmra_le != 0 && ambe2_counter != NULL && *ambe2_counter >= 0 && *ambe2_counter < 18) {
        state->currentslot = 0;
        state->late_entry_mi_fragment[0][(*ambe2_counter / 3) + 1][*ambe2_counter % 3] = fragment;
    }
}

/* The late-entry MI fragment an AMBE frame carries: the four bits of its C3 word's first nibble. */
static uint8_t
ambe2_late_entry_fragment_of(const char (*ambe_fr)[24]) {
    uint8_t c3[24];
    for (int i = 0; i < 24; i++) {
        c3[i] = (uint8_t)ambe_fr[3][i];
    }
    return (uint8_t)convert_bits_into_output(c3, 4);
}

/* A lost AMBE frame (a malformed "hex", sdrtrunk_json_frame_is_valid()): nothing is decoded, played or recorded, but
   it takes its keystream bits, as a decoded frame does. It gives no DMR late-entry MI fragment, so its superframe
   assembles no MI (sdrtrunk_json_note_fragment()). Returns the keystream position after it. */
static uint16_t
ambe2_lost_frame(uint16_t ks_idx, uint8_t dmra) {
    return (uint16_t)(ks_idx + 49U + (dmra == 1 ? 7U : 0U));
}

/* @p ambe_str NULL: a lost frame (ambe2_lost_frame()). */
static uint16_t
ambe2_str_to_decode(dsd_opts* opts, dsd_state* state, const char* ambe_str, const uint8_t* ks, uint16_t ks_idx,
                    uint8_t dmra, uint8_t dmra_le, const int* ambe2_counter, uint8_t is_enc, uint8_t ks_available) {
    if (ambe_str == NULL) {
        return ambe2_lost_frame(ks_idx, dmra);
    }
    char ambe_fr[4][24];
    DSD_MEMSET(ambe_fr, 0, sizeof(ambe_fr));
    uint8_t dibits[DSD_AMBE_2450_DIBITS];
    sdrtrunk_decode_voice_dibits(ambe_str, 18U, dibits);
    for (size_t i = 0U; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        ambe_fr[map->high_row][map->high_col] = (char)((dibits[i] >> 1U) & 1U);
        ambe_fr[map->low_row][map->low_col] = (char)(dibits[i] & 1U);
    }

    if (dmra_le != 0) {
        ambe2_store_late_entry_fragment(state, dmra_le, ambe2_counter,
                                        ambe2_late_entry_fragment_of((const char (*)[24])ambe_fr));
    }

    char ambe_d[49];
    DSD_MEMSET(ambe_d, 0, sizeof(ambe_d));
    mbe_process_result result;
    int decode_ret = mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result);
    store_sdrtrunk_decode_result(state, decode_ret, &result);
    if (decode_ret >= 0) {
        state->debug_audio_errors += state->errs2;
    }

    ks_idx = sdrtrunk_apply_keystream(ambe_d, 49, ks, ks_idx);

    //DMRA or P25 KS, skip the left over 7 bits from a byte
    if (dmra == 1) {
        ks_idx += 7;
    }

    if (decode_ret < 0) {
        mbe_synthesizeSilencef(state->audio_out_temp_buf);
        sdrtrunk_chain_frame(opts, state, DSD_VOICE_MEDIA_NONE, is_enc, ks_available);
        if (decode_audio_is_allowed(is_enc, ks_available)) {
            run_decode_audio_output_path(opts, state);
        }
        return ks_idx;
    }

    int process_ret = mbe_processAmbe2450Dataf(state->audio_out_temp_buf, &result, ambe_d, state->cur_mp,
                                               state->prev_mp, state->prev_mp_enhanced);
    store_sdrtrunk_process_result(state, process_ret, &result);
    sdrtrunk_chain_frame(opts, state, dsd_voice_media_of_mbe(process_ret, result.flags), is_enc, ks_available);

    if (dsd_frame_detail_enabled(opts)) {
        PrintAMBEData(opts, state, ambe_d);
    }

    if (decode_audio_is_allowed(is_enc, ks_available)) {
        if (dsd_mbe_out_enabled(opts, 0) && sdrtrunk_json_record_allowed(opts, state)) {
            const mbe_process_result kept = dsd_mbe_record_result(process_ret, &result);
            dsd_mbe_out_write_result(opts, state, 0, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe_d, &kept);
        }
        run_decode_audio_output_path(opts, state);
    }

    return ks_idx; //return current ks_idx
}

/* A fresh speech decoder and clear high-pass state: the next frame follows on none before it. */
static void
mbe_file_start_speech(dsd_state* state) {
    if (state->cur_mp != NULL && state->prev_mp != NULL && state->prev_mp_enhanced != NULL) {
        mbe_initMbeParms(state->cur_mp, state->prev_mp, state->prev_mp_enhanced);
    }
    dsd_voice_hpf_reset(state, -1);
}

/* The rest of an IMBE frame's way, from its frame decode (@p decode_ret, *@p result): the synthesis of @p imbe_d, the
   voice chain, the frame print and, when the frame may be heard, its capture record and the outputs. */
static void
imbe_play_decoded(dsd_opts* opts, dsd_state* state, char imbe_d[88], int decode_ret, mbe_process_result* result,
                  uint8_t is_enc, uint8_t ks_available) {
    if (decode_ret < 0) {
        mbe_synthesizeSilencef(state->audio_out_temp_buf);
        sdrtrunk_chain_frame(opts, state, DSD_VOICE_MEDIA_NONE, is_enc, ks_available);
        if (decode_audio_is_allowed(is_enc, ks_available)) {
            run_decode_audio_output_path(opts, state);
        }
        return;
    }

    int process_ret = mbe_processImbe4400Dataf(state->audio_out_temp_buf, result, imbe_d, state->cur_mp, state->prev_mp,
                                               state->prev_mp_enhanced);
    store_sdrtrunk_process_result(state, process_ret, result);
    sdrtrunk_chain_frame(opts, state, dsd_voice_media_of_mbe(process_ret, result->flags), is_enc, ks_available);

    if (dsd_frame_detail_enabled(opts)) {
        PrintIMBEData(opts, state, imbe_d);
    }

    if (decode_audio_is_allowed(is_enc, ks_available)) {
        if (dsd_mbe_out_enabled(opts, 0) && sdrtrunk_json_record_allowed(opts, state)) {
            const mbe_process_result kept = dsd_mbe_record_result(process_ret, result);
            dsd_mbe_out_write_result(opts, state, 0, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe_d, &kept);
        }
        run_decode_audio_output_path(opts, state);
    }
}

/* @p imbe_str NULL: a lost frame (a malformed "hex"), which decodes, plays and records nothing but takes its 88
   keystream bits, as a decoded frame does. */
static uint16_t
imbe_str_to_decode(dsd_opts* opts, dsd_state* state, const char* imbe_str, const uint8_t* ks, uint16_t ks_idx,
                   uint8_t is_enc, uint8_t ks_available) {
    if (imbe_str == NULL) {
        return (uint16_t)(ks_idx + 88U);
    }
    char imbe_fr[8][23];
    DSD_MEMSET(imbe_fr, 0, sizeof(imbe_fr));
    uint8_t dibits[72];
    sdrtrunk_decode_voice_dibits(imbe_str, 36U, dibits);
    for (size_t i = 0U; i < 72U; i++) {
        imbe_fr[p25p1_imbe_interleave_w[i]][p25p1_imbe_interleave_x[i]] = (char)((dibits[i] >> 1U) & 1U);
        imbe_fr[p25p1_imbe_interleave_y[i]][p25p1_imbe_interleave_z[i]] = (char)(dibits[i] & 1U);
    }

    char imbe_d[88];
    DSD_MEMSET(imbe_d, 0, sizeof(imbe_d));
    mbe_process_result result;
    int decode_ret = mbe_decodeImbe7200x4400Frame((const char (*)[23])imbe_fr, imbe_d, &result);
    store_sdrtrunk_decode_result(state, decode_ret, &result);
    if (decode_ret >= 0) {
        state->debug_audio_errors += state->errs2;
    }

    char decoded_imbe_d[88];
    DSD_MEMCPY(decoded_imbe_d, imbe_d, sizeof(decoded_imbe_d));
    ks_idx = sdrtrunk_apply_keystream(imbe_d, 88, ks, ks_idx);

    if (decode_ret >= 0) {
        (void)dsd_mbe_strip_imbe_context_if_changed(decoded_imbe_d, imbe_d, &result);
    }
    imbe_play_decoded(opts, state, imbe_d, decode_ret, &result, is_enc, ks_available);

    return ks_idx; //return current ks_idx
}

/* A ProVoice frame (IMBE 7100x4400) as SDRTrunk writes one: the 7 by 24 bit grid the frame decoder takes, row by row,
   most significant bit first, deinterleaved and with its polarity corrected. */
static void
provoice_str_to_decode(dsd_opts* opts, dsd_state* state, const char* imbe_str) {
    char imbe_fr[7][24];
    for (size_t row = 0U; row < 7U; row++) {
        for (size_t col = 0U; col < 24U; col++) {
            const int nibble = dsd_hex_nibble_value((unsigned char)imbe_str[((row * 24U) + col) / 4U]);
            imbe_fr[row][col] = (char)(((unsigned)nibble >> (3U - (col % 4U))) & 1U);
        }
    }

    char imbe_d[88];
    DSD_MEMSET(imbe_d, 0, sizeof(imbe_d));
    mbe_process_result result;
    const int decode_ret = mbe_decodeImbe7100x4400Frame((const char (*)[24])imbe_fr, imbe_d, &result);
    store_sdrtrunk_decode_result(state, decode_ret, &result);
    if (decode_ret >= 0) {
        state->debug_audio_errors += state->errs2;
    }
    imbe_play_decoded(opts, state, imbe_d, decode_ret, &result, 0U, 0U);
}

typedef struct {
    int8_t protocol;
    uint16_t version;
    uint8_t is_enc;
    uint8_t ks_available;
    uint8_t is_dmra;
    uint8_t dmra_le;
    // Whether the call's row carries its recording start yet, the first frame "time" that parsed (issue #888 B21).
    // Cleared when the call-state layer opens another call inside the file.
    uint8_t time_stamped;
    // The calls the call-state layer opened while the file was read. From the second on, each row is stamped afresh.
    uint8_t calls_opened;
    uint8_t alg_id;
    uint8_t alg_seen;
    uint16_t key_id;
    /* What the voice frame being read says of the call's key ID (issue #995): an "encryption_key_id" of the frame the
       reader parsed (0 included) names it from the recording's metadata, with the frame's algorithm whatever order its
       members come in; a P25 "encryption_algorithm" of 0x80 (clear: no key) withdraws it. Each holds for the frame it
       was read in (key_frame, clear_frame: sdrtrunk_json_cursor::frame_seq) and is published only with that frame's
       members; a frame naming neither leaves the call's, and a member outside a voice frame names nothing. frame_now:
       the frame the member being processed belongs to, 0 for none (sdrtrunk_json_process_token()). */
    uint8_t key_named;
    uint8_t clear_named;
    unsigned key_frame;
    unsigned clear_frame;
    unsigned frame_now;
    /* The frame's own members, apart from the working alg_id/key_id a member outside it can rewrite: the key ID it
       named, and the algorithm it named (alg_frame: the frame it was read in), the evidence pair published. */
    uint16_t frame_kid;
    uint8_t frame_alg;
    unsigned alg_frame;
    int rc4_db;
    int rc4_mod;
    // Raw IV bytes of the last "encryption_mi", kept so a keystream can be rebuilt from the same
    // IV once a later token resolves a different key id (see sdrtrunk_json_apply_dmr_tg_key_map()).
    uint8_t mi_iv[8];
    uint8_t mi_seen;
    // Key id ctx->ks was last built from -- not necessarily ctx->key_id, which is the signaled one.
    // ks_built qualifies it: 0x00 is a legal key id, so ks_key_id alone cannot say "never built".
    uint16_t ks_key_id;
    uint8_t ks_built;
    // Key id the --dmr-tg-key-csv map last installed, and whether one is installed at all. The
    // map applies on partially-parsed records, so it has to be able to take itself back out.
    uint16_t map_kid;
    uint8_t map_applied;
    uint8_t ks[3000];
    uint16_t ks_idx;
    uint8_t ks_i[3000];
    uint16_t ks_idx_i;
    int imbe_counter;
    int ambe2_counter;
    // The DMR late-entry MI fragments the superframe gave so far, bit n for its frame n (sdrtrunk_json_note_fragment()).
    uint32_t le_fragments;
    uint8_t nxdn_sacch;
    dsd_call_kind kind;
    uint32_t source_id;
    uint32_t target_id;
    // A "to" or "from" the reader could not read (sdrtrunk_json_parse_id()), such as an SDRTrunk roaming or ISSI
    // identity: the call is published with dsd_call_observation::identity_unread, so it never takes the fallback
    // talkgroup (issue #888).
    uint8_t id_unread;
    // The protocol the records named last, as recognised (sdrtrunk_json_protocol_of()): protocol's number alone does
    // not tell DMR from P25 Phase 2.
    dsd_sdrtrunk_proto_id proto_id;
    // For ProVoice and YSF, the protocols with no key code (sdrtrunk_json_unkeyed()), whose files hold one record in
    // SDRTrunk's order (sdrtrunk_json_judge()). is_enc is their call's mark alone.
    // How many voice frames, from the next "hex" on, a mark on one of them still mutes (sdrtrunk_json_mark_group()).
    uint8_t mute_left;
    // The sdrtrunk_codec of the last frame, or none when it was muted: a frame heard of another starts a fresh speech
    // decoder.
    uint8_t heard_codec;
    // ProVoice frames muted for a mark on their message in a call not marked encrypted.
    uint64_t group_muted;
    // "from" and "to" as text, a YSF call's identity (sdrtrunk_json_copy_text()).
    char source_text[DSD_CALL_IDENTITY_TEXT_SIZE];
    char target_text[DSD_CALL_IDENTITY_TEXT_SIZE];
    // The walk's count of frames played, and the first one's "hex" key offset and protocol (issue #1037 part 2).
    uint64_t frames_played;
    int64_t first_offset;
    dsd_sdrtrunk_proto_id first_protocol;
} sdrtrunk_json_context;

/* The separators the SDRTrunk export's JSON puts between its tokens: white space and structure. */
#define SDRTRUNK_JSON_SEPARATORS " \t\r\n,:{}[]"

/* Where the reader is in the export's JSON: the text left, and how deep it sits in objects and arrays, counted from the
   braces and brackets the tokenizer passes over (one inside a quoted string is text). A record is a top-level object
   (or, in a file that is one array, an element of it); its "frames" array holds the voice frames, whose members sit at
   frames_depth + 1. */
typedef struct {
    char* text; // the text's start: a member's offset is counted from it
    char* p;
    unsigned depth;        // objects and arrays open around the cursor
    unsigned record_depth; // the depth of a record's own members: 1, or 2 in a file that is one array of records
    unsigned frames_depth; // the depth inside the record's "frames" array; 0 outside one
    unsigned frame_seq;    // voice frames entered so far: a new value at each object opened directly inside "frames"
} sdrtrunk_json_cursor;

static void
sdrtrunk_json_cursor_init(sdrtrunk_json_cursor* cursor, char* text) {
    cursor->text = text;
    cursor->p = text;
    cursor->depth = 0U;
    cursor->record_depth = 1U;
    cursor->frames_depth = 0U;
    cursor->frame_seq = 0U;
}

/* Count one structural character the cursor passes over. */
static void
sdrtrunk_json_cursor_pass(sdrtrunk_json_cursor* cursor, char c) {
    if (c == '{' || c == '[') {
        if (cursor->depth == 0U) {
            cursor->record_depth = c == '[' ? 2U : 1U;
        }
        cursor->depth++;
        if (c == '{' && cursor->frames_depth != 0U && cursor->depth == cursor->frames_depth + 1U) {
            cursor->frame_seq++;
        }
    } else if (c == '}' || c == ']') {
        if (cursor->depth > 0U) {
            cursor->depth--;
        }
        if (cursor->depth < cursor->frames_depth) {
            cursor->frames_depth = 0U;
        }
    }
}

/* Whether the member at @p cursor is a voice frame's: one directly inside an object of the record's "frames". */
static int
sdrtrunk_json_in_frame(const sdrtrunk_json_cursor* cursor) {
    return cursor->frames_depth != 0U && cursor->depth == cursor->frames_depth + 1U;
}

/* The next token of the SDRTrunk export's JSON at @p cursor, which moves past it: a quoted string whole, spaces and
   escapes (\" and \\ among them, left as written) included, with its closing quote cut; else bare text (a number,
   true, false, null) up to the next separator. NULL at the end of the text. *@p is_key, when given, gets whether the
   token is a member's name, a string a ':' follows: only such a token is a key, so a word inside a value never is.
   *@p len gets the token's length. With @p terminate the character that ends it (its closing quote, or the separator
   after bare text) is overwritten with a NUL, always behind the cursor, which never reads back; without, the text is
   left as it was and the cursor moves exactly the same way. */
static char*
sdrtrunk_json_token(sdrtrunk_json_cursor* cursor, int* is_key, int terminate, size_t* len) {
    *len = 0U;
    if (is_key != NULL) {
        *is_key = 0;
    }
    char* p = cursor->p;
    if (p == NULL) {
        return NULL;
    }
    while (*p != '\0' && strchr(SDRTRUNK_JSON_SEPARATORS, *p) != NULL) {
        sdrtrunk_json_cursor_pass(cursor, *p);
        p++;
    }
    if (*p == '\0') {
        cursor->p = p;
        return NULL;
    }
    char* token = p;
    char* end = NULL;
    if (*p == '"') {
        token = ++p;
        while (*p != '\0' && *p != '"') {
            p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
        }
        end = p;
        if (is_key != NULL) {
            const char* after = *end == '"' ? end + 1 : end;
            *is_key = after[strspn(after, " \t\r\n")] == ':';
        }
    } else {
        end = p + strcspn(p, SDRTRUNK_JSON_SEPARATORS);
        // The brace or bracket that ends a bare value is cut below: count it here.
        sdrtrunk_json_cursor_pass(cursor, *end);
    }
    *len = (size_t)(end - token);
    if (*end != '\0') {
        if (terminate) {
            *end = '\0';
        }
        cursor->p = end + 1;
    } else {
        cursor->p = end;
    }
    return token;
}

/* The value of the member whose name was just read: its scalar token whole (sdrtrunk_json_token(), @p terminate and
   *@p len as there); NULL when there is none or it is an object or an array, whose members are then read as keys of
   their own. */
static char*
sdrtrunk_json_next_value(sdrtrunk_json_cursor* str_saveptr, int terminate, size_t* len) {
    *len = 0U;
    char* p = str_saveptr->p;
    if (p == NULL) {
        return NULL;
    }
    p += strspn(p, " \t\r\n:");
    str_saveptr->p = p;
    if (*p == '{' || *p == '[' || *p == ',' || *p == '}' || *p == ']') {
        return NULL;
    }
    return sdrtrunk_json_token(str_saveptr, NULL, terminate, len);
}

/* Passes over the object or array at @p cursor whole, its strings read as text, so none of its members is read as a
   key; a cursor at anything else is left. */
static void
sdrtrunk_json_skip_container(sdrtrunk_json_cursor* cursor) {
    char* p = cursor->p;
    if (p == NULL || (*p != '{' && *p != '[')) {
        return;
    }
    const unsigned outer = cursor->depth;
    do {
        if (*p == '"') {
            p++;
            while (*p != '\0' && *p != '"') {
                p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
            }
        } else {
            sdrtrunk_json_cursor_pass(cursor, *p);
        }
        if (*p != '\0') {
            p++;
        }
    } while (*p != '\0' && cursor->depth > outer);
    cursor->p = p;
}

static void
sdrtrunk_json_context_init(sdrtrunk_json_context* ctx) {
    ctx->protocol = -1;
    ctx->version = 1;
    ctx->is_enc = 0;
    ctx->ks_available = 0;
    ctx->is_dmra = 1;
    ctx->dmra_le = 0;
    ctx->time_stamped = 0;
    ctx->calls_opened = 0;
    ctx->alg_id = 0;
    ctx->alg_seen = 0;
    ctx->key_id = 0;
    ctx->key_named = 0;
    ctx->clear_named = 0;
    ctx->key_frame = 0U;
    ctx->clear_frame = 0U;
    ctx->frame_now = 0U;
    ctx->frame_kid = 0U;
    ctx->frame_alg = 0U;
    ctx->alg_frame = 0U;
    ctx->rc4_db = 256;
    ctx->rc4_mod = 13;
    DSD_MEMSET(ctx->mi_iv, 0, sizeof(ctx->mi_iv));
    ctx->mi_seen = 0;
    ctx->ks_key_id = 0;
    ctx->ks_built = 0;
    ctx->map_kid = 0;
    ctx->map_applied = 0;
    DSD_MEMSET(ctx->ks, 0, sizeof(ctx->ks));
    ctx->ks_idx = 0;
    DSD_MEMSET(ctx->ks_i, 0, sizeof(ctx->ks_i));
    ctx->ks_idx_i = 808;
    ctx->imbe_counter = 0;
    ctx->ambe2_counter = 0;
    ctx->le_fragments = 0U;
    ctx->nxdn_sacch = 0;
    ctx->kind = DSD_CALL_KIND_VOICE;
    ctx->source_id = 0U;
    ctx->target_id = 0U;
    ctx->id_unread = 0U;
    ctx->proto_id = DSD_SDRTRUNK_PROTO_NONE;
    ctx->mute_left = 0U;
    ctx->heard_codec = 0U; /* SDRTRUNK_CODEC_NONE */
    ctx->group_muted = 0U;
    DSD_MEMSET(ctx->source_text, 0, sizeof(ctx->source_text));
    DSD_MEMSET(ctx->target_text, 0, sizeof(ctx->target_text));
    ctx->frames_played = 0U;
    ctx->first_offset = -1;
    ctx->first_protocol = DSD_SDRTRUNK_PROTO_NONE;
}

static void
sdrtrunk_json_reset_event_state(dsd_state* state) {
    /* The recording carries no colour code: 16 is "none decoded" (issue #637), so no access filter or service name
       takes a placeholder for a received one. */
    state->dmr_color_code = 16U;
    (void)dsd_call_state_end(state, 0U, 0.0);
    state->synctype = DSD_SYNC_NONE;
    state->lastsynctype = DSD_SYNC_NONE;
}

static void
sdrtrunk_json_reset_crypto_state(dsd_state* state) {
    state->payload_mi = 0;
    state->payload_algid = 0;
    state->payload_keyid = 0;
    if (state->keyloader == 1) {
        state->R = 0;
        state->scalar_key_present[0] = 0;
        state->aes_key_loaded[0] = 0;
    }
}

static void
sdrtrunk_json_apply_forced_basic_privacy(const dsd_state* state, sdrtrunk_json_context* ctx) {
    const unsigned long long key_idx = state->K;
    if (key_idx == 0ULL || key_idx >= (unsigned long long)(sizeof(BPK) / sizeof(BPK[0]))) {
        return;
    }

    uint64_t key = BPK[(size_t)key_idx];
    key = (((key & 0xFF0FU) << 32U) + (key << 16U) + key);
    key <<= 1U;
    key += (key >> 48U) & 1U;
    for (int i = 0; i < 18 * 49; i++) {
        ctx->ks[i] = (uint8_t)((key >> (i % 49)) & 1U);
    }
    ctx->ks_available = 1;
}

// ctx->kind stays DSD_CALL_KIND_VOICE until a call_type token is seen, and apply_forced_algid()
// runs on tokens that precede it. Only an explicit PRIVATE reading suppresses the map, so the
// not-yet-known default behaves like the implicit target-keyed lookup it sits beside.
static int
sdrtrunk_json_target_is_group(const sdrtrunk_json_context* ctx) {
    return ctx->kind != DSD_CALL_KIND_PRIVATE_VOICE;
}

static void
sdrtrunk_json_apply_forced_nxdn(const dsd_state* state, sdrtrunk_json_context* ctx) {
    if (ctx->is_enc && !ctx->alg_seen && state->M == 1 && ctx->alg_id != 1) {
        ctx->alg_id = 1;
        ctx->ks_built = 0;
    }
}

static void
sdrtrunk_json_apply_forced_algid(dsd_state* state, sdrtrunk_json_context* ctx) {
    if (state->M >= 0x21 && state->M <= 0x25) {
        ctx->is_dmra = 1;
        ctx->dmra_le = 1;
        ctx->is_enc = 1;
        if (!ctx->alg_seen) {
            ctx->alg_id = (uint8_t)state->M;
        }
        state->payload_algid = ctx->alg_id;
        ctx->rc4_db = 256;
        ctx->rc4_mod = 9;
        // The keystream below is built from a key id, not from state->R, so the resolved id has to
        // survive past the activation: state->R is only a fallback inside the RC4 builder and is
        // ignored outright by the AES one.
        uint16_t effective_kid = ctx->key_id;
        if (state->keyloader == 1) {
            int mapped = 0;
            // Gated the same way the file's other two resolutions are: state->M is a
            // --dmr-force-algid value, not a protocol, so without the DMR test a P25 replay run
            // with that flag would let a colliding DMR map row key its audio. The resolver's own
            // width guard keeps a 16-bit P25 KID from being resolved as its low byte. The
            // target-indexed fallback below keeps its original gating either way.
            if (DSD_SYNC_IS_DMR(state->synctype)) {
                const int kid =
                    keyring_dmr_effective_kid(state, ctx->target_id, sdrtrunk_json_target_is_group(ctx),
                                              dsd_dmr_alg_key_need((int)ctx->alg_id), (int)ctx->key_id, &mapped);
                if (mapped) {
                    keyring_activate_slot_with_kid(state, 0, kid);
                    effective_kid = (uint16_t)kid;
                }
            }
            if (!mapped && ctx->target_id != 0U && ctx->target_id < 0x1FFFFU) {
                // Pre-existing implicit "key indexed by talkgroup" replay convention. Kept as the
                // fallback so replay workflows that depend on it are unchanged when no row matches.
                // An imported zero key is a key too (keyring_kid_scalar_present()).
                (void)keyring_load_scalar_key(state, 0, (int)ctx->target_id);
            }
        }
        if (ctx->alg_id == 0x21) {
            if (state->payload_mi != 0) {
                uint8_t iv64[8] = {0};
                iv64[4] = (uint8_t)((state->payload_mi >> 24ULL) & 0xFFULL);
                iv64[5] = (uint8_t)((state->payload_mi >> 16ULL) & 0xFFULL);
                iv64[6] = (uint8_t)((state->payload_mi >> 8ULL) & 0xFFULL);
                iv64[7] = (uint8_t)((state->payload_mi >> 0ULL) & 0xFFULL);
                ctx->ks_available =
                    (uint8_t)sdrtrunk_build_voice_keystream_bits(state, ctx->alg_id, effective_kid, iv64, ctx->rc4_db,
                                                                 ctx->rc4_mod, ctx->protocol, ctx->ks, sizeof(ctx->ks));
                // This path owns ctx->ks on every token once an MI is known, and it uses its own
                // payload_mi-derived IV. Recording the id it used keeps the map's rebuild below
                // from overwriting this keystream with one built from the raw "encryption_mi"
                // bytes.
                ctx->ks_key_id = effective_kid;
                ctx->ks_built = 1;
            } else { // No key or no IV yet: we have no keystream. Leaving the previous token's in place
                // kept the decoder XORing against an earlier key while still reporting the record
                // decryptable. Self-corrects on the next token once the MI lands, like everything
                // else in this file.
                ctx->ks_available = 0;
            }
        }
        return;
    }

    if (state->M == 1) {
        sdrtrunk_json_apply_forced_basic_privacy(state, ctx);
    }
}

/* The protocol a record's "protocol" value (@p len characters at @p value) names, as the reader recognises it:
   APCO25-PHASE1 and APCO25-PHASE2 by their first 13 characters, DMR by its first 3, NXDN, EDACS-PROVOICE-IMBE7100 and
   YSF exactly. Any other text names none (dPMR and D-STAR among them), and changes nothing: the record keeps the
   protocol read before it. Pure. */
static dsd_sdrtrunk_proto_id
sdrtrunk_json_protocol_of(const char* value, size_t len) {
    if (len >= 13U && memcmp(value, "APCO25-PHASE1", 13U) == 0) {
        return DSD_SDRTRUNK_PROTO_P25P1;
    }
    if (len >= 13U && memcmp(value, "APCO25-PHASE2", 13U) == 0) {
        return DSD_SDRTRUNK_PROTO_P25P2;
    }
    if (len >= 3U && memcmp(value, "DMR", 3U) == 0) {
        return DSD_SDRTRUNK_PROTO_DMR;
    }
    if (len == 4U && memcmp(value, "NXDN", 4U) == 0) {
        return DSD_SDRTRUNK_PROTO_NXDN;
    }
    if (len == 23U && memcmp(value, "EDACS-PROVOICE-IMBE7100", 23U) == 0) {
        return DSD_SDRTRUNK_PROTO_PROVOICE;
    }
    if (len == 3U && memcmp(value, "YSF", 3U) == 0) {
        return DSD_SDRTRUNK_PROTO_YSF;
    }
    return DSD_SDRTRUNK_PROTO_NONE;
}

/* The reader's protocol numbers of the two that go through no key code (sdrtrunk_json_unkeyed()). */
enum { SDRTRUNK_NUMBER_PROVOICE = 4, SDRTRUNK_NUMBER_YSF = 5 };

/* The reader's protocol number for @p id: 1 P25 Phase 1, 2 DMR and P25 Phase 2 (AMBE), 3 NXDN, 4 ProVoice, 5 YSF, -1
   none. */
static int
sdrtrunk_json_protocol_number(dsd_sdrtrunk_proto_id id) {
    switch (id) {
        case DSD_SDRTRUNK_PROTO_P25P1: return 1;
        case DSD_SDRTRUNK_PROTO_P25P2:
        case DSD_SDRTRUNK_PROTO_DMR: return 2;
        case DSD_SDRTRUNK_PROTO_NXDN: return 3;
        case DSD_SDRTRUNK_PROTO_PROVOICE: return SDRTRUNK_NUMBER_PROVOICE;
        case DSD_SDRTRUNK_PROTO_YSF: return SDRTRUNK_NUMBER_YSF;
        default: return -1;
    }
}

/* Whether the record is ProVoice or YSF. The generic key, algorithm, key map and forced algorithm code is not theirs:
   an export says only whether a ProVoice frame was encrypted, and YSF has no encryption, so a loaded key or a forced
   algorithm changes neither. */
static int
sdrtrunk_json_unkeyed(const sdrtrunk_json_context* ctx) {
    return ctx->protocol == SDRTRUNK_NUMBER_PROVOICE || ctx->protocol == SDRTRUNK_NUMBER_YSF;
}

/* The record's protocol @p id (sdrtrunk_json_protocol_of()) applied: the reader's protocol, its RC4 parameters and the
   sync types; NXDN also leaves the DMR late-entry fields and keeps RC4's. DSD_SDRTRUNK_PROTO_NONE changes nothing. */
static void
sdrtrunk_json_set_protocol(dsd_sdrtrunk_proto_id id, dsd_state* state, sdrtrunk_json_context* ctx) {
    int sync = DSD_SYNC_NONE;
    switch (id) {
        case DSD_SDRTRUNK_PROTO_P25P1:
            ctx->rc4_db = 267;
            ctx->rc4_mod = 13;
            sync = DSD_SYNC_P25P1_POS;
            break;
        case DSD_SDRTRUNK_PROTO_P25P2:
            ctx->rc4_db = 256;
            ctx->rc4_mod = 13;
            sync = DSD_SYNC_P25P2_POS;
            break;
        case DSD_SDRTRUNK_PROTO_DMR:
            ctx->rc4_db = 256;
            ctx->rc4_mod = 9;
            sync = DSD_SYNC_DMR_BS_DATA_POS;
            break;
        case DSD_SDRTRUNK_PROTO_NXDN:
            ctx->is_dmra = 0;
            ctx->dmra_le = 0;
            sync = DSD_SYNC_NXDN_POS;
            break;
        case DSD_SDRTRUNK_PROTO_PROVOICE: sync = DSD_SYNC_PROVOICE_POS; break;
        case DSD_SDRTRUNK_PROTO_YSF: sync = DSD_SYNC_YSF_POS; break;
        default: return;
    }
    ctx->proto_id = id;
    ctx->protocol = sdrtrunk_json_protocol_number(id);
    state->synctype = sync;
    state->lastsynctype = sync;
}

static void
sdrtrunk_json_handle_version(const dsd_opts* opts, const char* value, sdrtrunk_json_context* ctx) {
    if (!value) {
        return;
    }
    uint16_t version = 0;
    if (dsd_parse_uint16_strict(value, 10, UINT16_MAX, &version) == 0) {
        ctx->version = version;
    }
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n Version: %d;", ctx->version);
    }
}

/* Whether the member just read at @p cursor is one of the record's own: a call's IDs are read only there, so a
   "metadata" object's "from" is not the call's (issue #888). */
static int
sdrtrunk_json_at_record(const sdrtrunk_json_cursor* cursor) {
    return cursor->depth == cursor->record_depth;
}

static void
sdrtrunk_json_handle_protocol(dsd_state* state, const char* value, size_t len, sdrtrunk_json_context* ctx) {
    if (!value) {
        return;
    }
    DSD_FPRINTF(stderr, "\n Protocol: %s", value);
    /* The capture, if any, is created by the first voice frame recorded under this protocol (issue #661). */
    sdrtrunk_json_set_protocol(sdrtrunk_json_protocol_of(value, len), state, ctx);
}

static void
sdrtrunk_json_handle_call_type(const char* value, sdrtrunk_json_context* ctx) {
    if (!value) {
        return;
    }
    ctx->kind = (strncmp("GROUP", value, 5) == 0) ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
    DSD_FPRINTF(stderr, "\n Call Type: %s", value);
}

static void
sdrtrunk_json_handle_encrypted(const char* value, sdrtrunk_json_context* ctx) {
    if (!value) {
        return;
    }
    ctx->is_enc = (strncmp("true", value, 4) == 0) ? 1 : 0;
    ctx->alg_id = 0;
    ctx->key_id = 0;
    ctx->alg_seen = 0;
    DSD_FPRINTF(stderr, "\n Encryption: %s", value);
}

/* The group number's length in an SDRTrunk P25 patch group's text past its "P:", the @p len characters at @p value:
   "<group>", then " [<patched talkgroups>]" and " [<patched radios>]" when it has any. 0 for any other text. */
static size_t
sdrtrunk_json_patch_group_digits(const char* value, size_t len) {
    const size_t digits = strspn(value, "0123456789");
    if (digits >= len) {
        return len;
    }
    if (len - digits < 3U || value[digits] != ' ' || value[digits + 1U] != '[' || value[len - 1U] != ']') {
        return 0U;
    }
    return digits;
}

/* An SDRTrunk "to" or "from" value, the @p len characters at @p value: a radio or talkgroup ID in decimal, or, when
   @p patch_group (a "to"), a P25 patch group as SDRTrunk writes one (PatchGroup.toString(): "P:<group>", then
   " [<patched talkgroups>]" and " [<patched radios>]" when it has any), which is its group's talkgroup. An ID is read
   by its value: leading zeros say nothing ("00000005678" is 5678), and the strict parser checks the range. 0 with the
   ID in *@p out; -1 for any other value (an SDRTrunk roaming or ISSI identity among them), which names no ID the reader
   can read: the call then gets no fallback talkgroup (dsd_call_observation::identity_unread, issue #888). */
static int
sdrtrunk_json_parse_id(const char* value, size_t len, int patch_group, uint32_t* out) {
    if (patch_group && len > 2U && value[0] == 'P' && value[1] == ':') {
        value += 2;
        len = sdrtrunk_json_patch_group_digits(value, len - 2U);
    }
    if (len == 0U || strspn(value, "0123456789") < len) {
        return -1;
    }
    while (len > 1U && value[0] == '0') {
        value++;
        len--;
    }
    char text[11];
    if (len >= sizeof text) {
        return -1;
    }
    DSD_MEMCPY(text, value, len);
    text[len] = '\0';
    return dsd_parse_uint32_strict(text, 10, UINT32_MAX, out) == 0 ? 0 : -1;
}

/* A YSF "from" or "to" as text: a callsign, whose field is printable ASCII, or a DG-ID; the file does not say which,
   and "12345" may be either. The two escapes the shape check lets by (\" and \\) become their character, and any
   other byte '_'. */
static void
sdrtrunk_json_copy_text(char out[DSD_CALL_IDENTITY_TEXT_SIZE], const char* value) {
    size_t n = 0U;
    while (*value != '\0' && n + 1U < (size_t)DSD_CALL_IDENTITY_TEXT_SIZE) {
        char c = *value++;
        if (c == '\\' && *value != '\0') {
            c = *value++;
        }
        out[n++] = c >= 0x20 && c < 0x7F ? c : '_';
    }
    out[n] = '\0';
}

static void
sdrtrunk_json_handle_to_from(sdrtrunk_json_context* ctx, int is_to, const char* value) {
    if (!value) {
        return;
    }
    if (ctx->protocol == SDRTRUNK_NUMBER_YSF) {
        sdrtrunk_json_copy_text(is_to ? ctx->target_text : ctx->source_text, value);
        DSD_FPRINTF(stderr, "\n %s: %s", is_to ? "To" : "From", is_to ? ctx->target_text : ctx->source_text);
        return;
    }
    uint32_t parsed = 0;
    uint32_t id = 0U;
    if (sdrtrunk_json_parse_id(value, strlen(value), is_to, &parsed) == 0) {
        id = parsed;
    } else {
        ctx->id_unread = 1U;
    }
    if (is_to) {
        ctx->target_id = id;
        DSD_FPRINTF(stderr, "\n To: %s", value);
    } else {
        ctx->source_id = id;
        DSD_FPRINTF(stderr, "\n From: %s", value);
    }
}

static void
sdrtrunk_json_handle_alg(const dsd_opts* opts, const char* value, sdrtrunk_json_context* ctx) {
    // Whether this member is a voice frame's, read at its key, before the value: reading a bare number moves the cursor
    // past a closing brace that follows it.
    const unsigned frame = ctx->frame_now;
    if (!value) {
        return;
    }
    uint8_t alg_id = 0;
    const uint8_t previous_alg = ctx->alg_id;
    if (dsd_parse_uint8_strict(value, 10, UINT8_MAX, &alg_id) == 0) {
        ctx->alg_id = alg_id;
        ctx->alg_seen = 1;
        if (frame != 0U) {
            ctx->clear_named = (uint8_t)(alg_id == 0x80U);
            ctx->clear_frame = frame;
            ctx->frame_alg = alg_id;
            ctx->alg_frame = frame;
        }
    }
    if (ctx->alg_id != previous_alg) {
        ctx->ks_built = 0;
        ctx->ks_available = 0;
    }
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n Alg ID: %02X;", ctx->alg_id);
    }
    ctx->is_enc = 1;
}

static void
sdrtrunk_json_handle_key_id(const dsd_opts* opts, const char* value, sdrtrunk_json_context* ctx) {
    // Whether this member is a voice frame's, read at its key, before the value: reading a bare number moves the cursor
    // past a closing brace that follows it.
    const unsigned frame = ctx->frame_now;
    if (!value) {
        return;
    }
    uint16_t key_id = 0;
    const uint16_t previous_key = ctx->key_id;
    if (dsd_parse_uint16_strict(value, 10, UINT16_MAX, &key_id) == 0) {
        ctx->key_id = key_id;
        if (frame != 0U) {
            ctx->key_named = 1;
            ctx->key_frame = frame;
            ctx->frame_kid = key_id;
        }
    }
    if (ctx->key_id != previous_key) {
        ctx->ks_built = 0;
        ctx->ks_available = 0;
    }
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n Key ID: %04X;", ctx->key_id);
    }
    ctx->is_enc = 1;
}

static void
sdrtrunk_json_extract_iv(const char* value, char iv_str[20]) {
    DSD_MEMSET(iv_str, 0, 20);
    if (!value) {
        return;
    }

    uint16_t iv_len = (uint16_t)strlen(value);
    if (iv_len == 18) {
        iv_len = 16;
    }
    dsd_strncpy_s(iv_str, 20U, value, iv_len);
}

// key_id is the id that will actually decrypt, which is not always the signaled ctx->key_id: the
// builders index rkey_array by key id and only consult state->R as a fallback, and the AES builder
// never reads state->R at all -- so activating a mapped key without threading its id through here
// leaves replay audio decrypting with the signaled key.
static uint8_t
sdrtrunk_json_build_keystreams(const dsd_opts* opts, const dsd_state* state, sdrtrunk_json_context* ctx,
                               uint16_t key_id) {
    if (ctx->is_enc != 1) {
        return 0;
    }

    // ks_built is the latch the map's rebuild guard reads. It is set here, not before the bail
    // above: a record whose "encrypted"/"encryption_algorithm" token follows "encryption_mi"
    // reaches this with is_enc still 0, and latching then would suppress the rebuild that has to
    // happen once is_enc flips. Callers that must not re-enter on a non-encrypted record test
    // ctx->is_enc themselves.
    ctx->ks_built = 1;
    ctx->ks_key_id = key_id;
    if (ctx->protocol == 3) {
        DSD_MEMSET(ctx->ks, 0, sizeof(ctx->ks));
        if (key_id > 63U) {
            return 0;
        }
        if (ctx->alg_id == 1) {
            const uint64_t key = state->keyloader == 1 ? state->rkey_array[key_id] : state->R;
            const int present =
                state->keyloader == 1 ? keyring_kid_scalar_present(state, key_id) : dsd_key_scalar_present(state, 0);
            if (!present || key > 0x7FFFU) {
                return 0;
            }
            nxdn_pdu_scrambler_keystream_creation(ctx->ks, (int)key, 16 * 49);
            return 1;
        }
        if (!ctx->mi_seen) {
            return 0;
        }
    }
    uint8_t ks_available = (uint8_t)sdrtrunk_build_voice_keystream_bits(
        state, ctx->alg_id, key_id, ctx->mi_iv, ctx->rc4_db, ctx->rc4_mod, ctx->protocol, ctx->ks, sizeof(ctx->ks));
    if (ctx->protocol == 1 && ctx->version == 1 && ks_available) {
        uint8_t iv_prev[8];
        DSD_MEMCPY(iv_prev, ctx->mi_iv, sizeof(iv_prev));
        reverse_lfsr_64_to_len(opts, iv_prev, 64);
        if (!sdrtrunk_build_voice_keystream_bits(state, ctx->alg_id, key_id, iv_prev, ctx->rc4_db, ctx->rc4_mod,
                                                 ctx->protocol, ctx->ks_i, sizeof(ctx->ks_i))) {
            DSD_MEMCPY(ctx->ks_i, ctx->ks, sizeof(ctx->ks_i));
        }
    }
    return ks_available;
}

// Install @p kid into slot 0 and, when a keystream already exists for a different key id, rebuild
// it from the recorded MI. Activation alone decrypts nothing: the voice path XORs ctx->ks, which is
// built from a key id. ctx->ks_idx is deliberately left alone -- frames already consumed are
// unrecoverable, and the keystream position stays continuous for the ones that follow.
//
// The (ks_built, ks_key_id) test makes the rebuild purely a correction: it is false when
// handle_mi() (or the forced-ALGID build, which owns ctx->ks and its own IV on that path) already
// used this key id, so the common ordering never rebuilds and this never fights either of them.
// ks_built is a separate flag because 0x00 is a legal key id and so cannot double as "never built".
static void
sdrtrunk_json_rekey_slot0(const dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, uint16_t kid) {
    keyring_activate_slot_with_kid(state, 0, (int)kid);
    // is_enc is tested here rather than inside the builder: the builder bails on a non-encrypted
    // record before latching, so calling it anyway would re-enter on every remaining token and
    // re-zero the ctx->ks_available that sdrtrunk_json_apply_forced_basic_privacy() just set.
    if (ctx->is_enc == 1 && ctx->mi_seen != 0U && (ctx->ks_built == 0U || ctx->ks_key_id != kid)) {
        ctx->ks_available = sdrtrunk_json_build_keystreams(opts, state, ctx, kid);
    }
}

// JSON object field order is not a contract: ctx->target_id, ctx->kind and ctx->key_id are each set
// by their own token, and sdrtrunk_json_context_init() runs once per FILE, so on any given token
// they may still describe the previous record. Like sdrtrunk_json_apply_forced_algid()'s own
// fallback, this runs on every token and self-corrects as those fields land.
//
// The correction runs in BOTH directions. Applying the map on a partially-parsed record can key a
// call the map must not touch -- a private call whose destination radio id collides with a row
// (DMR radio ids share the talkgroup's 24-bit space) before "call_type" is read, or the previous
// record's talkgroup before this record's "to" is read. So a map application is remembered, and
// when the map stops applying the signaled key id is put back. Only the map's own writes are ever
// undone: with no application on record, an unmapped target leaves whatever the OTA-signaled
// activation set alone -- in particular apply_forced_algid()'s target-indexed replay fallback.
static void
sdrtrunk_json_apply_dmr_tg_key_map(const dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx) {
    if (state->keyloader != 1 || !DSD_SYNC_IS_DMR(state->synctype)) {
        return;
    }
    int mapped = 0;
    // A 16-bit ctx->key_id comes back unmapped from the resolver's width guard and takes the same
    // "row no longer applies" branch below as an ordinary unmapped token, so the undo path still
    // rekeys from the full-width ctx->key_id.
    const int kid = keyring_dmr_effective_kid(state, ctx->target_id, sdrtrunk_json_target_is_group(ctx),
                                              dsd_dmr_alg_key_need((int)ctx->alg_id), (int)ctx->key_id, &mapped);
    if (!mapped) {
        if (ctx->map_applied != 0U) {
            // A row applied on an earlier token no longer does. Undo it rather than leaving a key
            // the resolver has just refused installed for the rest of the record.
            ctx->map_applied = 0U;
            sdrtrunk_json_rekey_slot0(opts, state, ctx, ctx->key_id);
        }
        return;
    }
    if (ctx->map_applied != 0U && ctx->map_kid == kid) {
        return;
    }
    ctx->map_applied = 1U;
    ctx->map_kid = (uint16_t)kid;
    sdrtrunk_json_rekey_slot0(opts, state, ctx, (uint16_t)kid);
}

static void
sdrtrunk_json_log_keystream_ready(const dsd_opts* opts, uint8_t ks_available, uint8_t alg_id) {
    if (opts->payload != 1 || !ks_available) {
        return;
    }
    if (alg_id == 0xAA || alg_id == 0x21) {
        DSD_FPRINTF(stderr, " RC4 keystream ready;");
    } else if (alg_id == 0x81) {
        DSD_FPRINTF(stderr, " DES56 keystream ready;");
    } else if (alg_id == 0x84 || alg_id == 0x89) {
        DSD_FPRINTF(stderr, " AES-%s keystream ready;", (alg_id == 0x84) ? "256" : "128");
    }
}

static void
sdrtrunk_json_classify_p25_crypto(dsd_state* state, const sdrtrunk_json_context* ctx) {
    if (!DSD_SYNC_IS_P25(state->lastsynctype) || ctx->alg_id == 0) {
        return;
    }
    if (ctx->alg_id == 0x80) {
        state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
        return;
    }
    state->p25_crypto_state[0] = ctx->ks_available ? DSD_P25_CRYPTO_DECRYPTABLE : DSD_P25_CRYPTO_BLOCKED;
}

// opts is read-only here: the key activation moved to keyring_activate_slot_with_kid(), which
// takes no opts, leaving only the payload-verbosity read and two const-taking helpers.
static void
sdrtrunk_json_handle_mi(const dsd_opts* opts, dsd_state* state, const char* value, sdrtrunk_json_context* ctx) {
    if (!value) {
        return;
    }

    char iv_str[20];
    sdrtrunk_json_extract_iv(value, iv_str);
    uint64_t iv_parsed = 0;
    const int iv_valid = dsd_parse_uint64_strict(iv_str, 16, UINT64_MAX, &iv_parsed) == 0;
    const unsigned long long int iv_hex = iv_valid ? (unsigned long long int)iv_parsed : 0ULL;
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n IV: %016llX;", iv_hex);
    }

    DSD_MEMSET(ctx->mi_iv, 0, sizeof(ctx->mi_iv));
    (void)parse_raw_user_string(iv_str, ctx->mi_iv, sizeof(ctx->mi_iv));
    ctx->mi_seen = (uint8_t)iv_valid;
    if (DSD_SYNC_IS_DMR(state->synctype) && strlen(iv_str) == 8U && iv_valid) {
        for (unsigned i = 0; i < 8U; i++) {
            ctx->mi_iv[i] = (uint8_t)(iv_parsed >> (56U - i * 8U));
        }
        ctx->ambe2_counter = 0;
    }

    state->currentslot = 0;
    state->payload_algid = ctx->alg_id;
    state->payload_mi = iv_hex;
    state->payload_keyid = ctx->key_id; /* OTA truth, never the override */
    // ctx->key_id is a uint16_t and P25 signals a full 16-bit KID (this handler also serves
    // P25 replay; its own fixtures use 4660 and 8738). The resolver hands such an id back at
    // full width, so a P25 record keeps activating its real rkey_array index, and it is a no-op
    // when the keyring is not loaded, so the result can feed the keystream even when nothing
    // activates.
    uint16_t effective_kid = ctx->key_id;
    if (DSD_SYNC_IS_DMR(state->synctype)) {
        effective_kid =
            (uint16_t)keyring_dmr_effective_kid(state, ctx->target_id, sdrtrunk_json_target_is_group(ctx),
                                                dsd_dmr_alg_key_need((int)ctx->alg_id), (int)ctx->key_id, NULL);
    }
    if (state->keyloader == 1) {
        keyring_activate_slot_with_kid(state, 0, (int)effective_kid);
    }

    ctx->ks_available = sdrtrunk_json_build_keystreams(opts, state, ctx, effective_kid);
    sdrtrunk_json_classify_p25_crypto(state, ctx);
    sdrtrunk_json_log_keystream_ready(opts, ctx->ks_available, ctx->alg_id);
    ctx->ks_idx = 0;
    ctx->imbe_counter = 0;
    ctx->is_enc = 1;
}

static void
sdrtrunk_json_decode_imbe_hex(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const char* value) {
    ctx->imbe_counter++;
    if (ctx->version == 1) {
        ctx->ks_idx_i =
            imbe_str_to_decode(opts, state, value, ctx->ks_i, ctx->ks_idx_i, ctx->is_enc, ctx->ks_available);
    } else {
        ctx->ks_idx = imbe_str_to_decode(opts, state, value, ctx->ks, ctx->ks_idx, ctx->is_enc, ctx->ks_available);
    }

    if (ctx->imbe_counter == 8 || ctx->imbe_counter == 17) {
        ctx->ks_idx_i += 16;
    }
    if (ctx->imbe_counter == 9 && ctx->version == 1) {
        DSD_MEMCPY(ctx->ks_i, ctx->ks, sizeof(ctx->ks_i));
        ctx->ks_idx_i = 0;
    } else if (ctx->imbe_counter == 18 && ctx->version == 2) {
        ctx->ks_idx = 0;
    }
}

static void
sdrtrunk_json_prepare_dmr_aes(const dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx) {
    if (!ctx->dmra_le) {
        ctx->ambe2_counter = 0;
        ctx->ks_idx = 0;
        DSD_MEMSET(state->late_entry_mi_fragment[0], 0, sizeof(state->late_entry_mi_fragment[0]));
    }
    ctx->is_dmra = 1;
    ctx->dmra_le = 1;
    state->payload_algid = ctx->alg_id;
    uint16_t kid = ctx->key_id;
    if (state->keyloader == 1) {
        kid = (uint16_t)keyring_dmr_effective_kid(state, ctx->target_id, sdrtrunk_json_target_is_group(ctx),
                                                  dsd_dmr_alg_key_need(ctx->alg_id), ctx->key_id, NULL);
    }
    if (!ctx->mi_seen) {
        ctx->ks_available = 0;
    } else if (!ctx->ks_built || ctx->ks_key_id != kid) {
        ctx->ks_available = sdrtrunk_json_build_keystreams(opts, state, ctx, kid);
    }
}

/* The superframe's verified late-entry MI, when @p complete (sdrtrunk_dmr_process_late_entry_mi()), else the last one
   carried on. */
static void
sdrtrunk_json_finish_dmr_aes(dsd_state* state, sdrtrunk_json_context* ctx, int complete) {
    dsd_dmr_late_entry_result result = {0};
    if (complete && dsd_dmr_late_entry_decode(&state->late_entry_mi_fragment[0][0][0], &result) && result.crc_ok) {
        // A verified late-entry MI belongs to the following 18-frame superframe.
        state->payload_mi = result.mi;
        ctx->mi_seen = 1;
    } else if (ctx->mi_seen) {
        uint8_t iv[16];
        state->payload_mi = dmr_aes_expand_iv((uint32_t)state->payload_mi, iv);
    }
    for (unsigned i = 0; i < 8U; i++) {
        ctx->mi_iv[i] = (uint8_t)(state->payload_mi >> (56U - i * 8U));
    }
    ctx->ks_built = 0;
}

/* The DMR late-entry fragments of all 18 frames of a superframe (sdrtrunk_json_context::le_fragments). */
#define SDRTRUNK_LE_ALL_FRAGMENTS 0x3FFFFU

/* Notes whether the frame at the superframe position ctx->ambe2_counter gave its late-entry MI fragment (@p received: it
   was decoded, not lost). Position 0 starts the superframe's set over, so only this superframe's fragments count, as
   the live decoder's dmr_late_entry_mi() takes an MI only from all six bursts of one superframe (issue #888). */
static void
sdrtrunk_json_note_fragment(sdrtrunk_json_context* ctx, int received) {
    const int position = ctx->ambe2_counter;
    if (position == 0) {
        ctx->le_fragments = 0U;
    }
    if (received && ctx->dmra_le != 0 && position >= 0 && position < 18) {
        ctx->le_fragments |= (uint32_t)1U << (unsigned)position;
    }
}

static void
sdrtrunk_json_decode_ambe_hex(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const char* value) {
    const int dmr_aes = DSD_SYNC_IS_DMR(state->synctype) && (ctx->alg_id == 0x24 || ctx->alg_id == 0x25);
    if (dmr_aes) {
        sdrtrunk_json_prepare_dmr_aes(opts, state, ctx);
    }
    ctx->ks_idx = ambe2_str_to_decode(opts, state, value, ctx->ks, ctx->ks_idx, ctx->is_dmra, ctx->dmra_le,
                                      &ctx->ambe2_counter, ctx->is_enc, ctx->ks_available);
    sdrtrunk_json_note_fragment(ctx, value != NULL);
    ctx->ambe2_counter++;
    if (ctx->dmra_le != 0 && ctx->ambe2_counter == 18) {
        const int complete = ctx->le_fragments == SDRTRUNK_LE_ALL_FRAGMENTS;
        if (dmr_aes) {
            sdrtrunk_json_finish_dmr_aes(state, ctx, complete);
        } else {
            sdrtrunk_dmr_process_late_entry_mi(state, complete);
        }
        ctx->ambe2_counter = 0;
        ctx->ks_idx = 0;
    }
}

static void
sdrtrunk_json_handle_nxdn_tag(const char* value, sdrtrunk_json_context* ctx) {
    /* "SACCH <n>", one quoted value: the frame's place in the SACCH superframe. */
    if (!value || strncmp(value, "SACCH ", 6) != 0) {
        return;
    }
    const char* position = value + 6 + strspn(value + 6, " ");
    uint8_t part = 0;
    if (dsd_parse_uint8_strict(position, 10, 4U, &part) == 0 && part != 0U) {
        ctx->nxdn_sacch = part;
    }
}

static void
sdrtrunk_json_decode_nxdn_hex(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const char* value) {
    // NXDN EHR transports 72 bits per 49-bit vocoder frame (sdrtrunk_json_frame_is_valid()): EFR is not read as EHR.
    if (ctx->nxdn_sacch != 0U) {
        unsigned position = (ctx->ks_idx / (16U * 49U)) * (16U * 49U) + (ctx->nxdn_sacch - 1U) * (4U * 49U);
        if (position < ctx->ks_idx) {
            position += 16U * 49U;
        }
        ctx->ks_idx = (uint16_t)position;
        ctx->nxdn_sacch = 0U;
    }
    // Scrambling restarts each superframe. DES/AES sessions span two superframes;
    // advance the transmitted MI only when the next session actually begins.
    const unsigned session_bits = (ctx->alg_id == 1 ? 16U : 32U) * 49U;
    if (ctx->ks_idx >= session_bits) {
        if (ctx->alg_id != 1 && ctx->mi_seen) {
            uint8_t iv[16];
            nxdn_lfsr128_expand_iv_from_mi64(sdrtrunk_u64_from_be8(ctx->mi_iv), iv);
            DSD_MEMCPY(ctx->mi_iv, iv + 8, sizeof(ctx->mi_iv));
            ctx->ks_built = 0;
        }
        ctx->ks_idx %= session_bits;
    }
    if (!ctx->is_enc) {
        DSD_MEMSET(ctx->ks, 0, sizeof(ctx->ks));
        ctx->ks_available = 0;
        ctx->ks_built = 0;
    } else if (!ctx->ks_built || ctx->ks_key_id != ctx->key_id) {
        ctx->ks_available = sdrtrunk_json_build_keystreams(opts, state, ctx, ctx->key_id);
    }
    state->payload_algid = ctx->alg_id;
    state->payload_keyid = ctx->key_id;
    state->payload_mi = sdrtrunk_u64_from_be8(ctx->mi_iv);
    ctx->ks_idx =
        ambe2_str_to_decode(opts, state, value, ctx->ks, ctx->ks_idx, 0, 0, NULL, ctx->is_enc, ctx->ks_available);
}

/* The vocoder frame a "hex" holds. */
typedef enum {
    SDRTRUNK_CODEC_NONE = 0,
    SDRTRUNK_CODEC_IMBE_7200, /* 144 bits: P25 Phase 1, YSF full rate */
    SDRTRUNK_CODEC_AMBE_2450, /* 72 bits: DMR, P25 Phase 2, NXDN EHR, YSF V/D modes */
    SDRTRUNK_CODEC_IMBE_7100, /* a 7 by 24 bit grid: ProVoice */
} sdrtrunk_codec;

/* The codec of a @p len digit frame under the reader's protocol number @p protocol, or none: the one rule by which the
   check pass takes a frame and the walk plays it. A YSF call's frames are each told by their own length, whatever its
   "call_type" says. */
static sdrtrunk_codec
sdrtrunk_json_codec_of(int protocol, size_t len) {
    switch (protocol) {
        case 1: return len == 36U ? SDRTRUNK_CODEC_IMBE_7200 : SDRTRUNK_CODEC_NONE;
        case 2:
        case 3: return len == 18U ? SDRTRUNK_CODEC_AMBE_2450 : SDRTRUNK_CODEC_NONE;
        case SDRTRUNK_NUMBER_PROVOICE: return len == 42U ? SDRTRUNK_CODEC_IMBE_7100 : SDRTRUNK_CODEC_NONE;
        case SDRTRUNK_NUMBER_YSF:
            if (len == 18U) {
                return SDRTRUNK_CODEC_AMBE_2450;
            }
            return len == 36U ? SDRTRUNK_CODEC_IMBE_7200 : SDRTRUNK_CODEC_NONE;
        default: return SDRTRUNK_CODEC_NONE;
    }
}

/* Whether @p value is a voice frame as SDRTrunk writes one (BinaryMessage.toHexString()): the frame's bits as hex
   digits, as many as a frame of its protocol has (sdrtrunk_json_codec_of()). The decoders read that many digits, so
   any other value (empty, short, long, or with a character that is no hex digit) is a lost frame: it plays nothing
   but keeps its place (sdrtrunk_json_handle_hex()). */
static int
sdrtrunk_json_frame_is_valid(int protocol, const char* value, size_t len) {
    if (sdrtrunk_json_codec_of(protocol, len) == SDRTRUNK_CODEC_NONE) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)value[i];
        const unsigned char lower = (unsigned char)(c | 0x20U);
        if (!(c >= '0' && c <= '9') && !(lower >= 'a' && lower <= 'f')) {
            return 0;
        }
    }
    return 1;
}

/* Whether a "hex" member's value (@p len characters at @p value, NULL for none) is a frame the reader plays under its
   protocol number @p protocol (sdrtrunk_json_frame_is_valid()). */
static int
sdrtrunk_json_frame_plays(int protocol, const char* value, size_t len) {
    return value != NULL && sdrtrunk_json_frame_is_valid(protocol, value, len);
}

/* The first 32 bits of a clear ProVoice message's vector field, and how many of them must differ for the field to be
   an encryption vector. */
#define SDRTRUNK_PROVOICE_CLEAR_FIELD 0x69696969U

enum { SDRTRUNK_PROVOICE_VECTOR_MIN_BITS = 8 };

/* Whether a ProVoice frame's "encryption_mi" (@p len characters at @p value, NULL for none) is a clear message's
   field. SDRTrunk writes the 64 bits from bit 64 of the message whenever 18 of them differ from 0x69 repeated. On a
   standard system those are the second half of the vector field, then a link ID and other bits that change in a clear
   call too, so clear messages are written as well; on an Extended Addressing one they are the whole vector. Their
   first half belongs to the vector on both: a clear message's is 0x69696969 but for bit errors (0 to 3 on air), an
   encrypted one's is random, and random bits fall under the limit about once in a thousand (0.105 %, a decided limit:
   a short encrypted call SDRTrunk did not mark can pass such a group). Anything but 16 hex digits says nothing of a
   clear message. */
static int
sdrtrunk_json_provoice_field_is_clear(const char* value, size_t len) {
    if (value == NULL || len != 16U) {
        return 0;
    }
    uint32_t first = 0U;
    for (size_t i = 0U; i < 16U; i++) {
        const int nibble = dsd_hex_nibble_value((unsigned char)value[i]);
        if (nibble < 0) {
            return 0;
        }
        if (i < 8U) {
            first = (first << 4U) | (uint32_t)nibble;
        }
    }
    return dsd_popcount64((uint64_t)(first ^ SDRTRUNK_PROVOICE_CLEAR_FIELD)) < SDRTRUNK_PROVOICE_VECTOR_MIN_BITS;
}

/* A ProVoice or YSF frame carries an encryption mark (sdrtrunk_json_encryption_member()). SDRTrunk writes a ProVoice
   message's vector on the first of its four frames, so the mark covers those four, counted as sent, and nothing after
   them. YSF has no encryption for a mark to describe: it is taken as the call's. */
static void
sdrtrunk_json_mark_group(sdrtrunk_json_context* ctx) {
    if (ctx->protocol == SDRTRUNK_NUMBER_PROVOICE) {
        ctx->mute_left = 4U;
    } else {
        ctx->is_enc = 1U;
    }
}

/* A ProVoice or YSF frame @p value (NULL: a lost one, which plays nothing but counts in its message), of @p len
   digits, that no keystream touches. A muted one is not decoded: its bits are noise, and mbelib-neo would predict the
   frames after it from them, or repeat it in place of a damaged one, on every output. The next frame heard starts
   afresh, as a file's first does; so does the first of another rate in a YSF call, since the two share one speech
   decoder, whose errors and model of one say nothing of the other. */
static void
sdrtrunk_json_decode_unkeyed_hex(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const char* value,
                                 size_t len) {
    if (ctx->is_enc != 0U || ctx->mute_left != 0U) {
        ctx->group_muted += ctx->is_enc == 0U && value != NULL ? 1U : 0U;
        ctx->mute_left = ctx->mute_left != 0U ? (uint8_t)(ctx->mute_left - 1U) : 0U;
        ctx->heard_codec = (uint8_t)SDRTRUNK_CODEC_NONE;
        return;
    }
    if (value == NULL) {
        return;
    }
    const sdrtrunk_codec codec = sdrtrunk_json_codec_of(ctx->protocol, len);
    if (ctx->heard_codec != (uint8_t)codec) {
        ctx->heard_codec = (uint8_t)codec;
        mbe_file_start_speech(state);
        /* -r starts each capture afresh, so the capture restarts with the speech, or replayed it would conceal a
           damaged frame from what was heard before. A handle a caller attached stays. */
        if (opts->mbe_out_owner != 0) {
            closeMbeOutFile(opts, state);
        }
    }
    if (codec == SDRTRUNK_CODEC_IMBE_7100) {
        provoice_str_to_decode(opts, state, value);
        return;
    }
    s_sdrtrunk_ysf_frame = 1;
    if (codec == SDRTRUNK_CODEC_IMBE_7200) {
        (void)imbe_str_to_decode(opts, state, value, NULL, 0U, 0U, 0U);
    } else {
        (void)ambe2_str_to_decode(opts, state, value, NULL, 0U, 0U, 0U, NULL, 0U, 0U);
    }
    s_sdrtrunk_ysf_frame = 0;
}

static void
sdrtrunk_json_handle_hex(dsd_opts* opts, dsd_state* state, const char* value, size_t len, int64_t offset,
                         sdrtrunk_json_context* ctx) {
    if (ctx->protocol < 1) {
        return;
    }
    /* A malformed frame (a value that is no frame's, a missing one, an array, an object) is a lost one: it plays
       nothing, but it keeps its place in the frame count and the keystream, so the frames after it decrypt with their
       own bits. */
    if (!sdrtrunk_json_frame_plays(ctx->protocol, value, len)) {
        LOG_WARN("Skipping malformed SDRTrunk MBE voice frame\n");
        value = NULL;
    } else {
        dsd_input_processing_note_started(); /* a voice frame plays: the run processed its input (issue #1024) */
        if (ctx->frames_played++ == 0U) {
            /* The first frame played, at its "hex", under the protocol read so far (issue #1037 part 2). */
            ctx->first_offset = offset;
            ctx->first_protocol = ctx->proto_id;
        }
    }
    if (ctx->protocol == 1) {
        sdrtrunk_json_decode_imbe_hex(opts, state, ctx, value);
    } else if (ctx->protocol == 2) {
        sdrtrunk_json_decode_ambe_hex(opts, state, ctx, value);
    } else if (ctx->protocol == 3) {
        sdrtrunk_json_decode_nxdn_hex(opts, state, ctx, value);
    } else {
        sdrtrunk_json_decode_unkeyed_hex(opts, state, ctx, value, len);
    }
}

/* A frame's "time": when SDRTrunk heard it, in Unix milliseconds (VoiceFrame), as a whole decimal integer. Returns 0
   with the second it falls in, or -1 for a value that is not one, names no second after the epoch, or does not fit.
   Only decimal digits are one: strtoull() would skip a quoted value's leading space and take its sign, so " -1" would
   wrap to UINT64_MAX. */
static int
sdrtrunk_json_parse_time(const char* value, time_t* out) {
    uint64_t ms = 0;
    if (value[0] == '\0' || value[strspn(value, "0123456789")] != '\0'
        || dsd_parse_uint64_strict(value, 10, UINT64_MAX, &ms) != 0) {
        return -1;
    }
    const uint64_t seconds = ms / 1000U;
    const time_t stamp = (time_t)seconds;
    if (seconds == 0U || (uint64_t)stamp != seconds) {
        return -1;
    }
    *out = stamp;
    return 0;
}

/* The record's "frames" member, its key just read: when its value is an array, the objects directly inside it are the
   voice frames. */
static void
sdrtrunk_json_mark_frames(sdrtrunk_json_cursor* cursor) {
    if (cursor->depth != cursor->record_depth) {
        return;
    }
    const char* value = cursor->p + strspn(cursor->p, " \t\r\n:");
    if (*value == '[') {
        cursor->frames_depth = cursor->depth + 1U;
    }
}

/* The row of a played call is stamped once, from its first frame's "time" that parses: the recording's start, on the
   recording's own clock. Later frames of the call leave it, so the recording is not filed at its last frame (issue #888
   B21); the row of a --playfiles call keeps no end (see dsd_rdio_recording_start()). Another call in the same file is
   stamped afresh from its own first valid frame. Only a voice frame's own "time" counts, a member of an object directly
   inside the record's "frames": a "time" of the record or of any other object is not when the call was heard. */
static void
sdrtrunk_json_handle_time(const char* value, dsd_state* state, sdrtrunk_json_context* ctx) {
    // The key exactly, not a "timestamp", and its value whole: "1700000000000 junk" is not a time.
    if (!value || ctx->time_stamped != 0U) {
        return;
    }
    // Until one parses, a value that does not clears the stamp, as it always has: the row keeps no earlier file's.
    time_t event_time = 0;
    ctx->time_stamped = sdrtrunk_json_parse_time(value, &event_time) == 0 ? 1U : 0U;
    dsd_event_history_transaction transaction;
    dsd_event_history_transaction_begin(state, &transaction);
    state->event_history_s[0].Event_History_Items[0].event_time = event_time;
    dsd_event_history_mark_dirty(&state->event_history_s[0]);
    dsd_event_history_transaction_end(&transaction);
    if (ctx->time_stamped == 0U) {
        return;
    }

    char timestr[9];
    char datestr[11];
    (void)dsd_format_local_datetime(event_time, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(event_time, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    DSD_FPRINTF(stderr, " Date: %s Time: %s", datestr, timestr);
}

/* The staged row's stamp cleared, so a call with no valid "time" is filed on the decode clock. */
static void
sdrtrunk_json_clear_staged_stamp(dsd_state* state) {
    if (state->event_history_s == NULL) {
        return;
    }
    dsd_event_history_transaction transaction;
    dsd_event_history_transaction_begin(state, &transaction);
    state->event_history_s[0].Event_History_Items[0].event_time = 0;
    dsd_event_history_mark_dirty(&state->event_history_s[0]);
    dsd_event_history_transaction_end(&transaction);
}

/* The call-state layer opened another call while the file is read, the first being the file's own. Its row takes its
   own first frame's stamp: the latch goes, and from the second call on the staged row's stamp too, so a call with no
   valid "time" is filed on the decode clock, not at the last call's (issue #888). */
static void
sdrtrunk_json_call_opened(dsd_state* state, sdrtrunk_json_context* ctx) {
    ctx->time_stamped = 0U;
    if (ctx->calls_opened < UINT8_MAX) {
        ctx->calls_opened++;
    }
    if (ctx->calls_opened >= 2U) {
        sdrtrunk_json_clear_staged_stamp(state);
    }
}

/* The key ID evidence the voice frame being read names (sdrtrunk_json_context::key_named). */
static uint8_t
sdrtrunk_json_kid_evidence(const dsd_state* state, const sdrtrunk_json_context* ctx) {
    if (ctx->frame_now == 0U) {
        return (uint8_t)DSD_CALL_KID_EVIDENCE_NONE; // a member outside a voice frame names nothing
    }
    if (ctx->clear_named && ctx->clear_frame == ctx->frame_now && DSD_SYNC_IS_P25(state->synctype)) {
        return (uint8_t)DSD_CALL_KID_EVIDENCE_WITHDRAWN;
    }
    if (ctx->key_named && ctx->key_frame == ctx->frame_now) {
        return (uint8_t)DSD_CALL_KID_EVIDENCE_METADATA;
    }
    return (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
}

/* A ProVoice or YSF call published: from the record's own members alone, with no algorithm, key ID or vector, since the
   file names none that means anything to a key.
   ProVoice: numeric IDs, and the service options of a digital voice call, without which its row would say "Analog".
   Group or individual is the call's kind alone: as an option it would state the target in full, as a grant does, so
   that a "to" the file leaves out would be group 0 (dsd_call_edacs_options_name_target()), and one read after
   "call_type" another call's. The file names no site, channel or addressing mode (DSD_CALL_REPLAY_PLAYED).
   YSF: "from" and "to" as text, of no kind but voice, and never the fallback talkgroup: a played call has no terminator
   of its own.
   Once a voice frame of either played, its row is kept, whoever it names (DSD_CALL_REPLAY_VOICE). */
static void
sdrtrunk_json_publish_unkeyed(dsd_state* state, sdrtrunk_json_context* ctx) {
    dsd_call_observation observation = {
        .protocol = state->synctype,
        .slot = 0U,
        .replay = (uint8_t)(DSD_CALL_REPLAY_PLAYED | (ctx->frames_played != 0U ? DSD_CALL_REPLAY_VOICE : 0)),
    };
    if (ctx->protocol == SDRTRUNK_NUMBER_YSF) {
        observation.kind = DSD_CALL_KIND_VOICE;
        observation.identity_unread = 1U;
        DSD_MEMCPY(observation.source_text, ctx->source_text, sizeof(observation.source_text));
        DSD_MEMCPY(observation.target_text, ctx->target_text, sizeof(observation.target_text));
    } else {
        observation.kind = ctx->kind;
        observation.ota_target_id = ctx->target_id;
        observation.policy_target_id = ctx->target_id;
        observation.ota_source_id = ctx->source_id;
        observation.identity_unread = ctx->id_unread;
        observation.has_service_metadata = 1U;
        observation.service_options = EDACS_IS_VOICE | EDACS_IS_DIGITAL;
    }
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) > 0) {
        sdrtrunk_json_call_opened(state, ctx);
    }
    const dsd_call_crypto_update crypto = {
        .classification = ctx->is_enc != 0U ? DSD_CALL_CRYPTO_ENCRYPTED : DSD_CALL_CRYPTO_CLEAR,
        .audio_permitted = (uint8_t)(ctx->is_enc == 0U),
    };
    (void)dsd_call_state_update_crypto(state, 0U, state->synctype, &crypto);
}

static void
sdrtrunk_json_publish_call(dsd_state* state, sdrtrunk_json_context* ctx) {
    if (!state || !ctx || state->synctype == DSD_SYNC_NONE) {
        return;
    }
    if (sdrtrunk_json_unkeyed(ctx)) {
        sdrtrunk_json_publish_unkeyed(state, ctx);
        return;
    }
    const dsd_call_observation observation = {
        .protocol = state->synctype,
        .slot = 0U,
        .kind = ctx->kind,
        .ota_target_id = ctx->target_id,
        .policy_target_id = ctx->target_id,
        /* A P25 special address ($FFFFFC-$FFFFFF) names no radio: the source is unknown, as a live call's (issue #1041). */
        .ota_source_id = dsd_position_source_names_radio(state->synctype, ctx->source_id) ? ctx->source_id : 0U,
        .identity_unread = ctx->id_unread,
    };
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) > 0) {
        sdrtrunk_json_call_opened(state, ctx);
    }
    const dsd_call_crypto_update crypto = {
        .classification = ctx->is_enc == 0U         ? DSD_CALL_CRYPTO_CLEAR
                          : ctx->ks_available != 0U ? DSD_CALL_CRYPTO_DECRYPTABLE
                                                    : DSD_CALL_CRYPTO_ENCRYPTED_PENDING,
        .algid = ctx->alg_id,
        .kid = ctx->key_id,
        .mi = state->payload_mi,
        .audio_permitted = (uint8_t)(ctx->is_enc == 0U || ctx->ks_available != 0U),
        .kid_evidence = sdrtrunk_json_kid_evidence(state, ctx),
        /* The frame's own pair: its algorithm when it named one, else none (its key ID stands alone). */
        .evidence_alg = ctx->alg_frame == ctx->frame_now ? ctx->frame_alg : 0U,
        .evidence_kid = ctx->frame_kid,
    };
    (void)dsd_call_state_update_crypto(state, 0U, state->synctype, &crypto);
}

/* What a member the reader reads is (sdrtrunk_json_next_member()). */
typedef enum {
    SDRTRUNK_MEMBER_NONE = 0, /* a token that is no key: a value no member took, passed over */
    SDRTRUNK_MEMBER_OTHER,    /* a key the reader takes no value for here: unknown, or one whose place is not its own */
    SDRTRUNK_MEMBER_VERSION,  /* "version" */
    SDRTRUNK_MEMBER_PROTOCOL, /* a record's "protocol" */
    SDRTRUNK_MEMBER_CALL_TYPE, /* a record's "call_type" */
    SDRTRUNK_MEMBER_ENCRYPTED, /* "encrypted" */
    SDRTRUNK_MEMBER_TO,        /* a record's "to" */
    SDRTRUNK_MEMBER_FROM,      /* a record's "from" */
    SDRTRUNK_MEMBER_ALG,       /* "encryption_algorithm" */
    SDRTRUNK_MEMBER_KEY_ID,    /* "encryption_key_id" */
    SDRTRUNK_MEMBER_MI,        /* "encryption_mi" */
    SDRTRUNK_MEMBER_TAG,       /* "tag", in an NXDN record */
    SDRTRUNK_MEMBER_HEX,       /* "hex": a frame's bits, anywhere */
    SDRTRUNK_MEMBER_TIME,      /* a voice frame's "time" */
    SDRTRUNK_MEMBER_FRAMES,    /* "frames", which takes no value: a record's marks the voice frames */
} sdrtrunk_member_kind;

/* Where a member's value is taken: always, at a record's own depth, in an NXDN record, in a voice frame, never. */
typedef enum {
    SDRTRUNK_TAKE_ALWAYS = 0,
    SDRTRUNK_TAKE_AT_RECORD,
    SDRTRUNK_TAKE_IN_NXDN,
    SDRTRUNK_TAKE_IN_FRAME,
    SDRTRUNK_TAKE_NEVER,
} sdrtrunk_member_take;

typedef struct {
    const char* name;
    uint8_t len;
    uint8_t kind; /* sdrtrunk_member_kind */
    uint8_t take; /* sdrtrunk_member_take */
} sdrtrunk_member_spec;

#define SDRTRUNK_MEMBER_SPEC(name, kind, take) {name, (uint8_t)(sizeof(name) - 1U), kind, take}

/* Each member the reader knows, and where it takes the member's value (else the key is SDRTRUNK_MEMBER_OTHER). */
static const sdrtrunk_member_spec k_sdrtrunk_member_specs[] = {
    SDRTRUNK_MEMBER_SPEC("version", SDRTRUNK_MEMBER_VERSION, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("protocol", SDRTRUNK_MEMBER_PROTOCOL, SDRTRUNK_TAKE_AT_RECORD),
    SDRTRUNK_MEMBER_SPEC("call_type", SDRTRUNK_MEMBER_CALL_TYPE, SDRTRUNK_TAKE_AT_RECORD),
    SDRTRUNK_MEMBER_SPEC("encrypted", SDRTRUNK_MEMBER_ENCRYPTED, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("to", SDRTRUNK_MEMBER_TO, SDRTRUNK_TAKE_AT_RECORD),
    SDRTRUNK_MEMBER_SPEC("from", SDRTRUNK_MEMBER_FROM, SDRTRUNK_TAKE_AT_RECORD),
    SDRTRUNK_MEMBER_SPEC("encryption_algorithm", SDRTRUNK_MEMBER_ALG, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("encryption_key_id", SDRTRUNK_MEMBER_KEY_ID, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("encryption_mi", SDRTRUNK_MEMBER_MI, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("tag", SDRTRUNK_MEMBER_TAG, SDRTRUNK_TAKE_IN_NXDN),
    SDRTRUNK_MEMBER_SPEC("hex", SDRTRUNK_MEMBER_HEX, SDRTRUNK_TAKE_ALWAYS),
    SDRTRUNK_MEMBER_SPEC("time", SDRTRUNK_MEMBER_TIME, SDRTRUNK_TAKE_IN_FRAME),
    SDRTRUNK_MEMBER_SPEC("frames", SDRTRUNK_MEMBER_FRAMES, SDRTRUNK_TAKE_NEVER),
};

/* One member as read: its kind, its key's offset in the text, the voice frame it belongs to (0: none, taken at its
   key), and its value (@c value_len characters; NULL when none was taken, or it was an object or array). */
typedef struct {
    sdrtrunk_member_kind kind;
    int64_t offset;
    unsigned frame_now;
    char* value;
    size_t value_len;
} sdrtrunk_json_member;

/* The spec of the key of @p len characters at @p key, or NULL. */
static const sdrtrunk_member_spec*
sdrtrunk_json_member_spec(const char* key, size_t len) {
    for (size_t i = 0; i < sizeof k_sdrtrunk_member_specs / sizeof k_sdrtrunk_member_specs[0]; i++) {
        const sdrtrunk_member_spec* spec = &k_sdrtrunk_member_specs[i];
        if (spec->len == len && memcmp(spec->name, key, len) == 0) {
            return spec;
        }
    }
    return NULL;
}

/* Whether a member of @p take takes its value at @p cursor (its key just read) under the reader's protocol number. */
static int
sdrtrunk_json_member_takes(sdrtrunk_member_take take, const sdrtrunk_json_cursor* cursor, int protocol) {
    switch (take) {
        case SDRTRUNK_TAKE_ALWAYS: return 1;
        case SDRTRUNK_TAKE_AT_RECORD: return sdrtrunk_json_at_record(cursor);
        case SDRTRUNK_TAKE_IN_NXDN: return protocol == 3;
        case SDRTRUNK_TAKE_IN_FRAME: return sdrtrunk_json_in_frame(cursor);
        default: return 0;
    }
}

/* The one member reader both passes over an export use (issue #1037 part 2): the next token at @p cursor; for a key,
   its kind, the frame it belongs to and its value, taken exactly where the reader takes it (k_sdrtrunk_member_specs),
   @p protocol (the reader's protocol number so far) deciding an NXDN tag's. A "hex" whose value is an object or array
   passes it whole, so none of its members is a key; a record's "frames" marks the voice frames when an array follows.
   @p terminate as sdrtrunk_json_token(): the walk's values are NUL-terminated, the check pass writes nothing. 0 at the
   end of the text. */
static int
sdrtrunk_json_next_member(sdrtrunk_json_cursor* cursor, int protocol, int terminate, sdrtrunk_json_member* m) {
    int is_key = 0;
    size_t len = 0U;
    const char* token = sdrtrunk_json_token(cursor, &is_key, terminate, &len);
    m->kind = SDRTRUNK_MEMBER_NONE;
    m->value = NULL;
    m->value_len = 0U;
    m->frame_now = 0U;
    if (token == NULL) {
        return 0;
    }
    m->offset = (int64_t)(token - cursor->text);
    if (!is_key) {
        return 1;
    }
    m->frame_now = sdrtrunk_json_in_frame(cursor) ? cursor->frame_seq : 0U;
    const sdrtrunk_member_spec* spec = sdrtrunk_json_member_spec(token, len);
    m->kind = spec != NULL ? (sdrtrunk_member_kind)spec->kind : SDRTRUNK_MEMBER_OTHER;
    if (m->kind == SDRTRUNK_MEMBER_FRAMES) {
        sdrtrunk_json_mark_frames(cursor);
    } else if (spec != NULL && !sdrtrunk_json_member_takes((sdrtrunk_member_take)spec->take, cursor, protocol)) {
        m->kind = SDRTRUNK_MEMBER_OTHER;
    } else if (spec != NULL) {
        m->value = sdrtrunk_json_next_value(cursor, terminate, &m->value_len);
        if (m->value == NULL && m->kind == SDRTRUNK_MEMBER_HEX) {
            /* An array or an object is no frame, and none of its members is a key of the call's. */
            sdrtrunk_json_skip_container(cursor);
        }
    }
    return 1;
}

/* The members read before the forced algorithm and the key map. */
static void
sdrtrunk_json_early_member(const dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx,
                           const sdrtrunk_json_member* m) {
    switch (m->kind) {
        case SDRTRUNK_MEMBER_VERSION: sdrtrunk_json_handle_version(opts, m->value, ctx); break;
        case SDRTRUNK_MEMBER_PROTOCOL: sdrtrunk_json_handle_protocol(state, m->value, m->value_len, ctx); break;
        case SDRTRUNK_MEMBER_CALL_TYPE: sdrtrunk_json_handle_call_type(m->value, ctx); break;
        case SDRTRUNK_MEMBER_ENCRYPTED: sdrtrunk_json_handle_encrypted(m->value, ctx); break;
        default: break;
    }
}

/* An "encryption_algorithm", "encryption_key_id" or "encryption_mi". Each marks a ProVoice or YSF frame, also an
   algorithm or a key ID, which SDRTrunk writes on neither; but a ProVoice "encryption_mi" that is a clear message's
   field (sdrtrunk_json_provoice_field_is_clear()) is no mark, and lifts none. */
static void
sdrtrunk_json_encryption_member(const dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx,
                                const sdrtrunk_json_member* m) {
    if (sdrtrunk_json_unkeyed(ctx)) {
        if (ctx->protocol != SDRTRUNK_NUMBER_PROVOICE || m->kind != SDRTRUNK_MEMBER_MI
            || !sdrtrunk_json_provoice_field_is_clear(m->value, m->value_len)) {
            sdrtrunk_json_mark_group(ctx);
        }
    } else if (m->kind == SDRTRUNK_MEMBER_ALG) {
        sdrtrunk_json_handle_alg(opts, m->value, ctx);
    } else if (m->kind == SDRTRUNK_MEMBER_KEY_ID) {
        sdrtrunk_json_handle_key_id(opts, m->value, ctx);
    } else {
        sdrtrunk_json_handle_mi(opts, state, m->value, ctx);
    }
}

/* The members read after the forced algorithm and the key map. */
static void
sdrtrunk_json_late_member(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const sdrtrunk_json_member* m) {
    switch (m->kind) {
        case SDRTRUNK_MEMBER_TO:
        case SDRTRUNK_MEMBER_FROM: sdrtrunk_json_handle_to_from(ctx, m->kind == SDRTRUNK_MEMBER_TO, m->value); break;
        case SDRTRUNK_MEMBER_ALG:
        case SDRTRUNK_MEMBER_KEY_ID:
        case SDRTRUNK_MEMBER_MI: sdrtrunk_json_encryption_member(opts, state, ctx, m); break;
        case SDRTRUNK_MEMBER_TAG: sdrtrunk_json_handle_nxdn_tag(m->value, ctx); break;
        case SDRTRUNK_MEMBER_HEX: sdrtrunk_json_handle_hex(opts, state, m->value, m->value_len, m->offset, ctx); break;
        case SDRTRUNK_MEMBER_TIME: sdrtrunk_json_handle_time(m->value, state, ctx); break;
        default: break;
    }
}

/* One key the walk read (@p m), in the order the reader has always taken a key's steps: the record's own members, the
   forced algorithm and the key map (neither for ProVoice or YSF, sdrtrunk_json_unkeyed()), the frame's members, then
   the call's publication. */
static void
sdrtrunk_json_process_member(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx,
                             const sdrtrunk_json_member* m) {
    // The voice frame this member belongs to (0: none), taken at its key, before its value was read: the key ID
    // evidence it names, and its publication, are that frame's only (issue #995).
    ctx->frame_now = m->frame_now;
    sdrtrunk_json_early_member(opts, state, ctx, m);
    if (ctx->protocol == 3) {
        sdrtrunk_json_apply_forced_nxdn(state, ctx);
    } else if (!sdrtrunk_json_unkeyed(ctx)) {
        sdrtrunk_json_apply_forced_algid(state, ctx);
    }
    sdrtrunk_json_apply_dmr_tg_key_map(opts, state, ctx); /* a DMR record's alone */
    sdrtrunk_json_late_member(opts, state, ctx, m);
    sdrtrunk_json_publish_call(state, ctx);
}

/* What a member of the JSON SDRTrunk writes for a call holds (issue #888). */
typedef enum {
    SDRTRUNK_SHAPE_TEXT = 0, /* a String the reader passes over (a system's or site's name): any JSON string */
    SDRTRUNK_SHAPE_WORD,     /* a String the reader reads (a protocol, call type, ID, MI) or a member's name: as the
                                writer writes it, with no escape */
    SDRTRUNK_SHAPE_PARTY,    /* a "from" or "to": a WORD, but in a YSF record, where it is a callsign of any printable
                                ASCII, with the writer's escapes of a quote and a backslash */
    SDRTRUNK_SHAPE_PROTOCOL, /* the record's protocol: a WORD, which says whether its frames' tags are NXDN's */
    SDRTRUNK_SHAPE_TAG,      /* a frame's tag: free text as TEXT, but in an NXDN record with no escape when it names
                                a SACCH place the reader reads (sdrtrunk_shape_tag()) */
    SDRTRUNK_SHAPE_UINT8,    /* a JSON whole number with no sign the reader takes as 8 bits (an ALG ID) */
    SDRTRUNK_SHAPE_UINT16,   /* ... as 16 bits (the record's version, a key id) */
    SDRTRUNK_SHAPE_INT64,    /* ... within Java's long (a frame's time) */
    SDRTRUNK_SHAPE_BOOLEAN,  /* a boolean: true or false */
    SDRTRUNK_SHAPE_HEX,      /* a frame's bits: a quoted string of hex digits, not empty */
    SDRTRUNK_SHAPE_FRAMES,   /* the call's List<VoiceFrame>: an array of frame objects */
} sdrtrunk_shape_type;

/* Where a member stands in the two layouts SDRTrunk's writer has had: the current one (since 2025-11) and the one
   before it. */
enum {
    SDRTRUNK_SHAPE_ANY = 0,  /* in either, at its place in the table */
    SDRTRUNK_SHAPE_CURRENT,  /* only in the current one, whose records it names ("version") */
    SDRTRUNK_SHAPE_LOCATION, /* in the current one at its place, before "frames"; in the older one after "frames", in
                                either order ("system", "site") */
    SDRTRUNK_SHAPE_LATER,    /* only in a frame of a record that named the current layout, which the writer wrote
                                some time after it ("tag") */
};

/* A member SDRTrunk's writer writes, what it holds, and where it stands in each layout. */
typedef struct {
    const char* name;
    uint8_t type;   /* sdrtrunk_shape_type */
    uint8_t layout; /* SDRTRUNK_SHAPE_ANY, _CURRENT, _LOCATION or _LATER */
} sdrtrunk_shape_member;

/* The call record, in its writer's order: MBECallSequence's @JsonPropertyOrder({"protocol", "version", "call_type",
   "from", "to", "encrypted", "system", "site", "frames"}). Before 2025-11 the order was {"protocol", "call_type",
   "from", "to", "encrypted", "frames"}, with no "version", and "system" and "site", which it did not name, after
   "frames"; "version" and the move of "system" and "site" came in one change, so a record is in one layout or the
   other. @JsonInclude(NON_NULL): a member with no value is left out. */
static const sdrtrunk_shape_member k_sdrtrunk_record_members[] = {
    {"protocol", SDRTRUNK_SHAPE_PROTOCOL, SDRTRUNK_SHAPE_ANY},
    {"version", SDRTRUNK_SHAPE_UINT16, SDRTRUNK_SHAPE_CURRENT},
    {"call_type", SDRTRUNK_SHAPE_WORD, SDRTRUNK_SHAPE_ANY},
    {"from", SDRTRUNK_SHAPE_PARTY, SDRTRUNK_SHAPE_ANY},
    {"to", SDRTRUNK_SHAPE_PARTY, SDRTRUNK_SHAPE_ANY},
    {"encrypted", SDRTRUNK_SHAPE_BOOLEAN, SDRTRUNK_SHAPE_ANY},
    {"system", SDRTRUNK_SHAPE_TEXT, SDRTRUNK_SHAPE_LOCATION},
    {"site", SDRTRUNK_SHAPE_TEXT, SDRTRUNK_SHAPE_LOCATION},
    {"frames", SDRTRUNK_SHAPE_FRAMES, SDRTRUNK_SHAPE_ANY},
};

/* A voice frame, in its writer's order: VoiceFrame's @JsonPropertyOrder({"tag", "encryption_algorithm",
   "encryption_key_id", "encryption_mi", "time", "hex"}), NON_NULL as the record. "tag" came in 2026-07, after the
   current record layout, so a record in the older one has no tagged frame. "hex" is the one member every frame has. */
static const sdrtrunk_shape_member k_sdrtrunk_frame_members[] = {
    {"tag", SDRTRUNK_SHAPE_TAG, SDRTRUNK_SHAPE_LATER},
    {"encryption_algorithm", SDRTRUNK_SHAPE_UINT8, SDRTRUNK_SHAPE_ANY},
    {"encryption_key_id", SDRTRUNK_SHAPE_UINT16, SDRTRUNK_SHAPE_ANY},
    {"encryption_mi", SDRTRUNK_SHAPE_WORD, SDRTRUNK_SHAPE_ANY},
    {"time", SDRTRUNK_SHAPE_INT64, SDRTRUNK_SHAPE_ANY},
    {"hex", SDRTRUNK_SHAPE_HEX, SDRTRUNK_SHAPE_ANY},
};

enum {
    SDRTRUNK_SHAPE_RECORD_MEMBERS = sizeof k_sdrtrunk_record_members / sizeof k_sdrtrunk_record_members[0],
    SDRTRUNK_SHAPE_FRAME_MEMBERS = sizeof k_sdrtrunk_frame_members / sizeof k_sdrtrunk_frame_members[0],
    SDRTRUNK_SHAPE_FRAME_HEX = SDRTRUNK_SHAPE_FRAME_MEMBERS - 1,
    SDRTRUNK_SHAPE_POLL_BYTES = 0x100000, /* the most of the text the check passes from one look at Stop to the next */
};

/* The shape check's place in the text (from its start, @c text), where it next looks at the exit flag (@c poll_at, an
   offset), and whether Stop ended it; whether the record is NXDN's (@c nxdn), ProVoice's or YSF's, whether its
   "encrypted" was read (@c enc_known), and for the string read last, how far it is a SACCH place (@c tag_at,
   sdrtrunk_shape_tag_place_next()) and whether it held an escape (@c tag_escaped), both kept only for a tag. */
typedef struct {
    const char* text;
    const char* p;
    size_t poll_at;
    int stopped;
    uint8_t nxdn;
    uint8_t tag_at;
    uint8_t tag_escaped;
    uint8_t provoice;
    uint8_t ysf;
    uint8_t enc_known;
} sdrtrunk_shape_scan;

/* One object's members read so far: bit i of @c seen for members[i], @c last the latest of them in the writer's order
   (-1 for none), @c current set once one named the current layout (for a frame: once its record's did). */
typedef struct {
    const sdrtrunk_shape_member* members;
    int count;
    uint32_t seen;
    int last;
    uint8_t current;
} sdrtrunk_shape_level;

static dsd_sdrtrunk_test_poll_fn s_sdrtrunk_test_poll_hook;

void
dsd_sdrtrunk_test_set_shape_poll_hook(dsd_sdrtrunk_test_poll_fn hook) {
    s_sdrtrunk_test_poll_hook = hook;
}

/* Whether Stop has come, the check at @p p about to pass the @p n bytes there: every step of the check comes here
   first, and the exit flag is looked at before a step that would end past SDRTRUNK_SHAPE_POLL_BYTES since the last
   look (at once for @c poll_at 0), so two looks are never further apart, a multi-byte character or a number's digits
   included. Stop, once seen, is kept. */
static int
sdrtrunk_shape_stopped(sdrtrunk_shape_scan* scan, const char* p, size_t n) {
    const size_t offset = (size_t)(p - scan->text);
    if (scan->stopped == 0 && (scan->poll_at == 0U || offset + n > scan->poll_at)) {
        scan->poll_at = offset + SDRTRUNK_SHAPE_POLL_BYTES;
        if (s_sdrtrunk_test_poll_hook != NULL) {
            s_sdrtrunk_test_poll_hook(offset);
        }
        scan->stopped = dsd_exitflag_load() == 1;
    }
    return scan->stopped;
}

/* Passes the white space next; 0 when Stop came during it. */
static int
sdrtrunk_shape_space(sdrtrunk_shape_scan* scan) {
    const char* p = scan->p;
    while ((*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') && !sdrtrunk_shape_stopped(scan, p, 1U)) {
        p++;
    }
    scan->p = p;
    return !scan->stopped;
}

/* Whether @p c comes next, after any white space; passed when it does. */
static int
sdrtrunk_shape_take(sdrtrunk_shape_scan* scan, char c) {
    if (!sdrtrunk_shape_space(scan) || *scan->p != c || sdrtrunk_shape_stopped(scan, scan->p, 1U)) {
        return 0;
    }
    scan->p++;
    return 1;
}

/* The length of the escape at @p p (its '\'): one JSON has (\" \\ \/ \b \f \n \r \t, or \u and four hex digits); 0
   for any other. */
static size_t
sdrtrunk_shape_escape_len(const char* p) {
    if (p[1] != '\0' && strchr("\"\\/bfnrt", p[1]) != NULL) {
        return 2;
    }
    if (p[1] != 'u') {
        return 0;
    }
    for (int i = 2; i < 6; i++) {
        if (dsd_hex_nibble_value((unsigned char)p[i]) < 0) {
            return 0;
        }
    }
    return 6;
}

/* The length of the character at @p p in a quoted string of @p type (SDRTRUNK_SHAPE_TEXT, _WORD, _PARTY, _TAG or
   _HEX), an escape or a UTF-8 character whole; 0 when the writer writes no such character there: a raw control
   character or the text's end (the writer escapes both), a byte that starts no well-formed UTF-8 character, an escape
   outside free text (TEXT, TAG; PARTY, a YSF call's "from" or "to", has \" and \\ alone) or one JSON has not, or in a
   frame's bits anything but a hex digit. */
static size_t
sdrtrunk_shape_char_len(const char* p, uint8_t type) {
    const unsigned char c = (unsigned char)*p;
    if (c < 0x20U) {
        return 0;
    }
    if (type == SDRTRUNK_SHAPE_HEX) {
        return dsd_hex_nibble_value(c) >= 0 ? 1U : 0U;
    }
    if (c == '\\' && type == SDRTRUNK_SHAPE_PARTY) {
        return p[1] == '"' || p[1] == '\\' ? 2U : 0U;
    }
    if (c == '\\') {
        return type == SDRTRUNK_SHAPE_TEXT || type == SDRTRUNK_SHAPE_TAG ? sdrtrunk_shape_escape_len(p) : 0U;
    }
    return dsd_utf8_sequence_len(p, 4U);
}

/* How far a tag's text is a SACCH place the NXDN reader reads (sdrtrunk_json_handle_nxdn_tag(): "SACCH ", then what
   dsd_parse_uint8_strict() takes as 1 to 4 after the spaces it passes: strtoull()'s white space, a '+', zeros and one
   digit 1 to 4, and the end). */
enum {
    SDRTRUNK_TAG_SPACE = 6, /* "SACCH " read (0 to 5: that many of its characters) */
    SDRTRUNK_TAG_ZEROS,     /* then a '+' or a zero */
    SDRTRUNK_TAG_PLACE,     /* then the digit: a place, if the tag ends here */
    SDRTRUNK_TAG_OTHER,     /* no place */
};

/* The ASCII character the JSON escape at @p p (its '\', one sdrtrunk_shape_escape_len() passed) stands for, as far as a
   SACCH place reads it: the white space of \t \n \f \r, or a \u escape of an ASCII character; 0 for any other (\" \\
   \/ \b, a character not ASCII), which no place holds. */
static unsigned
sdrtrunk_shape_escaped_ascii(const char* p) {
    switch (p[1]) {
        case 't': return '\t';
        case 'n': return '\n';
        case 'f': return '\f';
        case 'r': return '\r';
        case 'u': break;
        default: return 0U;
    }
    if (p[2] != '0' || p[3] != '0' || dsd_hex_nibble_value((unsigned char)p[4]) > 7) {
        return 0U;
    }
    return (unsigned)(dsd_hex_nibble_value((unsigned char)p[4]) * 16 + dsd_hex_nibble_value((unsigned char)p[5]));
}

/* The SACCH-place state (SDRTRUNK_TAG_SPACE and after) once character @p c follows state @p at. */
static uint8_t
sdrtrunk_shape_tag_place_next(uint8_t at, unsigned c) {
    static const char k_sacch[] = "SACCH ";
    if (at < SDRTRUNK_TAG_SPACE) {
        return c == (unsigned char)k_sacch[at] ? (uint8_t)(at + 1U) : (uint8_t)SDRTRUNK_TAG_OTHER;
    }
    const int lead = at == SDRTRUNK_TAG_SPACE || at == SDRTRUNK_TAG_ZEROS;
    if (at == SDRTRUNK_TAG_SPACE && (c == ' ' || (c >= '\t' && c <= '\r'))) {
        return SDRTRUNK_TAG_SPACE;
    }
    if ((at == SDRTRUNK_TAG_SPACE && c == '+') || (lead && c == '0')) {
        return SDRTRUNK_TAG_ZEROS;
    }
    return lead && c >= '1' && c <= '4' ? (uint8_t)SDRTRUNK_TAG_PLACE : (uint8_t)SDRTRUNK_TAG_OTHER;
}

/* Notes the tag character at @p p (an escape or a character whole) in @p scan's SACCH-place state. */
static void
sdrtrunk_shape_tag_char(sdrtrunk_shape_scan* scan, const char* p) {
    const int escape = *p == '\\';
    if (escape) {
        scan->tag_escaped = 1U;
    }
    if (scan->tag_at != SDRTRUNK_TAG_OTHER) {
        scan->tag_at =
            sdrtrunk_shape_tag_place_next(scan->tag_at, escape ? sdrtrunk_shape_escaped_ascii(p) : (unsigned char)*p);
    }
}

/* A quoted string of @p type (SDRTRUNK_SHAPE_TEXT, _WORD, _TAG or _HEX, sdrtrunk_shape_char_len()) next: passed, its
   text (between the quotes, as written) at *@p text, @p len long, and a tag's SACCH-place state in @p scan, read in the
   same pass. A frame's bits are never empty. */
static int
sdrtrunk_shape_string(sdrtrunk_shape_scan* scan, uint8_t type, const char** text, size_t* len) {
    if (!sdrtrunk_shape_take(scan, '"')) {
        return 0;
    }
    scan->tag_at = 0U;
    scan->tag_escaped = 0U;
    const char* p = scan->p;
    while (*p != '"') {
        const size_t n = sdrtrunk_shape_char_len(p, type);
        if (n == 0U || sdrtrunk_shape_stopped(scan, p, n)) {
            return 0;
        }
        if (type == SDRTRUNK_SHAPE_TAG) {
            sdrtrunk_shape_tag_char(scan, p);
        }
        p += n;
    }
    if ((type == SDRTRUNK_SHAPE_HEX && p == scan->p) || sdrtrunk_shape_stopped(scan, p, 1U)) {
        return 0;
    }
    *text = scan->p;
    *len = (size_t)(p - scan->p);
    scan->p = p + 1;
    return 1;
}

/* @p word next (true, false). */
static int
sdrtrunk_shape_word(sdrtrunk_shape_scan* scan, const char* word) {
    if (!sdrtrunk_shape_space(scan)) {
        return 0;
    }
    const size_t n = strlen(word);
    if (strncmp(scan->p, word, n) != 0 || sdrtrunk_shape_stopped(scan, scan->p, n)) {
        return 0;
    }
    scan->p += n;
    return 1;
}

/* A whole number next of @p type (SDRTRUNK_SHAPE_UINT8, _UINT16 or _INT64): JSON's integer form with no sign and no
   leading zero, as the writer writes it, and a value the reader's handler takes (sdrtrunk_json_handle_version(),
   _alg(), _key_id(), _time()), read with the strict parser, so a value the playback would pass over is not in the
   shape. No member the writer writes is ever negative: "version" is the constant 2 (MBECallSequence.getVersion()),
   "time" a message's epoch milliseconds, and the key fields an 8-bit ALG ID and a 16-bit key id, unsigned (only the
   P25 writers set them, from their HDU, LDU2 ESP, MAC PTT and ESS fields). */
static int
sdrtrunk_shape_integer(sdrtrunk_shape_scan* scan, uint8_t type) {
    enum { LONG_DIGITS = 19 }; /* Long.MAX_VALUE, 9223372036854775807 */

    if (!sdrtrunk_shape_space(scan)) {
        return 0;
    }
    const char* digits = scan->p;
    char number[LONG_DIGITS + 1];
    size_t n = 0;
    while (n <= LONG_DIGITS && digits[n] >= '0' && digits[n] <= '9') {
        n++;
    }
    if (n == 0U || n > LONG_DIGITS || (digits[0] == '0' && n > 1U)) {
        return 0;
    }
    DSD_MEMCPY(number, digits, n);
    number[n] = '\0';
    uint64_t max = (uint64_t)INT64_MAX;
    if (type == SDRTRUNK_SHAPE_UINT8) {
        max = UINT8_MAX;
    } else if (type == SDRTRUNK_SHAPE_UINT16) {
        max = UINT16_MAX;
    }
    uint64_t value = 0;
    if (dsd_parse_uint64_strict(number, 10, max, &value) != 0 || sdrtrunk_shape_stopped(scan, digits, n)) {
        return 0;
    }
    scan->p = digits + n;
    return 1;
}

/* Whether @p member, index @p i of @p level's table, may come next in the layout the object's members so far are in:
   after the last one read, in the table's order; but "system" and "site" in a record that has not named the current
   layout only after the table's last member ("frames"), as the older writer put them, and a frame's "tag" only in a
   record that has. */
static int
sdrtrunk_shape_in_layout(const sdrtrunk_shape_level* level, const sdrtrunk_shape_member* member, int i) {
    if (member->layout == SDRTRUNK_SHAPE_LOCATION && level->current == 0U) {
        return level->last == level->count - 1;
    }
    if (member->layout == SDRTRUNK_SHAPE_LATER && level->current == 0U) {
        return 0;
    }
    return i > level->last;
}

/* The member named next, with the ':' after its name: its index in @p level's table when it is one of them, read for
   the first time, and in one writer layout's order (sdrtrunk_shape_in_layout()). -1 for any other. */
static int
sdrtrunk_shape_member_next(sdrtrunk_shape_scan* scan, sdrtrunk_shape_level* level) {
    const char* name = NULL;
    size_t len = 0;
    if (!sdrtrunk_shape_string(scan, SDRTRUNK_SHAPE_WORD, &name, &len) || !sdrtrunk_shape_take(scan, ':')) {
        return -1;
    }
    for (int i = 0; i < level->count; i++) {
        const sdrtrunk_shape_member* member = &level->members[i];
        if (strlen(member->name) != len || strncmp(member->name, name, len) != 0) {
            continue;
        }
        if ((level->seen & (1U << (unsigned)i)) != 0U || !sdrtrunk_shape_in_layout(level, member, i)) {
            return -1;
        }
        level->seen |= 1U << (unsigned)i;
        level->last = i > level->last ? i : level->last;
        if (member->layout == SDRTRUNK_SHAPE_CURRENT) {
            level->current = 1U;
        }
        return i;
    }
    return -1;
}

static int sdrtrunk_shape_frames(sdrtrunk_shape_scan* scan, uint8_t current);

/* The record's protocol next, a WORD: whether it is NXDN's, ProVoice's or YSF's noted in @p scan, as the reader reads
   it (sdrtrunk_json_protocol_of()). */
static int
sdrtrunk_shape_protocol(sdrtrunk_shape_scan* scan) {
    const char* text = NULL;
    size_t len = 0;
    if (!sdrtrunk_shape_string(scan, SDRTRUNK_SHAPE_WORD, &text, &len)) {
        return 0;
    }
    const dsd_sdrtrunk_proto_id id = sdrtrunk_json_protocol_of(text, len);
    scan->nxdn = id == DSD_SDRTRUNK_PROTO_NXDN ? 1U : 0U;
    scan->provoice = id == DSD_SDRTRUNK_PROTO_PROVOICE ? 1U : 0U;
    scan->ysf = id == DSD_SDRTRUNK_PROTO_YSF ? 1U : 0U;
    return 1;
}

/* A frame's tag next: free text, as TEXT, but in an NXDN record not one written with an escape whose text, its escapes
   read, is a SACCH place the reader reads: the reader takes the tag as written, escapes and all, so it would read no
   place. Any other tag, a DMR or P25 record's included, is free text the reader passes over. */
static int
sdrtrunk_shape_tag(sdrtrunk_shape_scan* scan) {
    const char* text = NULL;
    size_t len = 0;
    return sdrtrunk_shape_string(scan, SDRTRUNK_SHAPE_TAG, &text, &len)
           && !(scan->nxdn != 0U && scan->tag_escaped != 0U && scan->tag_at == SDRTRUNK_TAG_PLACE);
}

/* A value of @p type next, in an object whose layout @p current names (sdrtrunk_shape_level::current). */
static int
sdrtrunk_shape_value(sdrtrunk_shape_scan* scan, uint8_t type, uint8_t current) {
    const char* text = NULL;
    size_t len = 0;
    switch (type) {
        case SDRTRUNK_SHAPE_TEXT:
        case SDRTRUNK_SHAPE_WORD:
        case SDRTRUNK_SHAPE_HEX: return sdrtrunk_shape_string(scan, type, &text, &len);
        case SDRTRUNK_SHAPE_PARTY:
            return sdrtrunk_shape_string(scan, scan->ysf != 0U ? SDRTRUNK_SHAPE_PARTY : SDRTRUNK_SHAPE_WORD, &text,
                                         &len);
        case SDRTRUNK_SHAPE_PROTOCOL: return sdrtrunk_shape_protocol(scan);
        case SDRTRUNK_SHAPE_TAG: return sdrtrunk_shape_tag(scan);
        case SDRTRUNK_SHAPE_UINT8:
        case SDRTRUNK_SHAPE_UINT16:
        case SDRTRUNK_SHAPE_INT64: return sdrtrunk_shape_integer(scan, type);
        case SDRTRUNK_SHAPE_BOOLEAN: /* "encrypted", the one there is */
            scan->enc_known = 1U;
            return sdrtrunk_shape_word(scan, "true") || sdrtrunk_shape_word(scan, "false");
        default:
            /* SDRTrunk always writes "encrypted", before the frames. A ProVoice call whose frames came without it could
               be encrypted with nothing to say so. */
            return (scan->provoice == 0U || scan->enc_known != 0U) && sdrtrunk_shape_frames(scan, current);
    }
}

/* An object next whose members are all @p level's, each with a value of its type. */
static int
sdrtrunk_shape_object(sdrtrunk_shape_scan* scan, sdrtrunk_shape_level* level) {
    if (!sdrtrunk_shape_take(scan, '{')) {
        return 0;
    }
    if (sdrtrunk_shape_take(scan, '}')) {
        return 1;
    }
    do {
        const int i = sdrtrunk_shape_member_next(scan, level);
        if (i < 0 || !sdrtrunk_shape_value(scan, level->members[i].type, level->current)) {
            return 0;
        }
    } while (sdrtrunk_shape_take(scan, ','));
    return sdrtrunk_shape_take(scan, '}');
}

/* The record's "frames" next: an array of voice frames, each with its "hex", in the layout the record's @p current
   names. */
static int
sdrtrunk_shape_frames(sdrtrunk_shape_scan* scan, uint8_t current) {
    if (!sdrtrunk_shape_take(scan, '[')) {
        return 0;
    }
    if (sdrtrunk_shape_take(scan, ']')) {
        return 1;
    }
    do {
        sdrtrunk_shape_level frame = {k_sdrtrunk_frame_members, SDRTRUNK_SHAPE_FRAME_MEMBERS, 0U, -1, current};
        if (!sdrtrunk_shape_object(scan, &frame) || (frame.seen & (1U << SDRTRUNK_SHAPE_FRAME_HEX)) == 0U) {
            return 0;
        }
    } while (sdrtrunk_shape_take(scan, ','));
    return sdrtrunk_shape_take(scan, ']');
}

/* What a played file's shape check found (sdrtrunk_json_shape()). */
enum { SDRTRUNK_JSON_STOPPED = -1, SDRTRUNK_JSON_NONSTANDARD = 0, SDRTRUNK_JSON_STANDARD = 1 };

/* Whether the @p size bytes at @p text are a call as SDRTrunk's writer writes one (MBECallSequenceRecorder's
   writeCallSequence(): Jackson's pretty printer over one MBECallSequence): one record object and only white space
   after it; members only from the record's table, each at most once, in the order of one of the writer's two layouts
   (sdrtrunk_shape_in_layout()), each of its type; "frames" an array of frame objects, their members from the frame's
   table the same way, each with a "hex" of hex digits; strings as the writer writes them (sdrtrunk_shape_char_len())
   and numbers as it writes them (sdrtrunk_shape_integer()); no other object or array; and in a ProVoice record an
   "encrypted" ahead of the frames (sdrtrunk_shape_value()). Read once, before the file plays, and changes nothing
   (issue #888). The exit flag is looked at as it starts and ends, and never more than a MiB of the text after the
   last look (sdrtrunk_shape_stopped()): SDRTRUNK_JSON_STOPPED when Stop came during it. */
static int
sdrtrunk_json_shape(const char* text, size_t size) {
    sdrtrunk_shape_scan scan = {text, text, 0U, 0, 0U, 0U, 0U, 0U, 0U, 0U};
    sdrtrunk_shape_level record = {k_sdrtrunk_record_members, SDRTRUNK_SHAPE_RECORD_MEMBERS, 0U, -1, 0U};
    const int whole = !sdrtrunk_shape_stopped(&scan, text, 0U) && sdrtrunk_shape_object(&scan, &record)
                      && sdrtrunk_shape_space(&scan) && scan.p == text + size;
    scan.poll_at = 0U;
    if (sdrtrunk_shape_stopped(&scan, scan.p, 0U)) {
        return SDRTRUNK_JSON_STOPPED;
    }
    return whole ? SDRTRUNK_JSON_STANDARD : SDRTRUNK_JSON_NONSTANDARD;
}

/* A played file not in SDRTrunk's own shape (sdrtrunk_json_shape()) plays, but gets no per-call recording and no
   export: its audio could be judged by IDs read after it, or by none of the file's. Said once a run while per-call
   recording is on. */
static void
sdrtrunk_json_note_unrecorded(const dsd_opts* opts, const char* name) {
    if (opts->dmr_stereo_wav == 1 && wav_recording_played_file_unrecorded_first_this_run()) {
        LOG_WARN(
            "Played file %s is not in the shape SDRTrunk writes (one call record, its members in SDRTrunk's order): "
            "it plays, but it is not recorded per call or exported; later such files are not logged\n",
            mbe_input_name(name));
    }
}

enum { SDRTRUNK_JSON_READ_CHUNK = 0x100000 };

static dsd_sdrtrunk_test_poll_fn s_sdrtrunk_test_read_hook;
static dsd_sdrtrunk_test_poll_fn s_sdrtrunk_test_check_hook;

void
dsd_sdrtrunk_test_set_read_hook(dsd_sdrtrunk_test_poll_fn hook) {
    s_sdrtrunk_test_read_hook = hook;
}

void
dsd_sdrtrunk_test_set_check_hook(dsd_sdrtrunk_test_poll_fn hook) {
    s_sdrtrunk_test_check_hook = hook;
}

/* What reading an export whole found (sdrtrunk_json_read_whole()). */
typedef enum {
    SDRTRUNK_READ_OK = 0,
    SDRTRUNK_READ_STOPPED,       /* Stop came during the read, or as one of its calls failed */
    SDRTRUNK_READ_TOO_LARGE,     /* larger than DSD_SDRTRUNK_JSON_MAX_BYTES */
    SDRTRUNK_READ_ERROR,         /* a read failed (ferror()) */
    SDRTRUNK_READ_REWIND_FAILED, /* the rewind to its start failed */
    SDRTRUNK_READ_NO_MEMORY,     /* its buffer could not be allocated */
} sdrtrunk_read_status;

/* A call of the read that failed, errno saved in *@p err right after it (by the caller): Stop when the exit flag is
   set as it fails, else @p failure, which then stays a failure whatever comes after (issue #1037 part 2). */
static sdrtrunk_read_status
sdrtrunk_json_read_failed(sdrtrunk_read_status failure) {
    return dsd_exitflag_load() == 1 ? SDRTRUNK_READ_STOPPED : failure;
}

/* Reads @p f into @p text from *@p size until *@p size is @p cap or the file ends, one SDRTRUNK_JSON_READ_CHUNK at most
   at a time, Stop looked at after each whole chunk (the read hook first). */
static sdrtrunk_read_status
sdrtrunk_json_read_chunks(FILE* f, char* text, size_t cap, size_t* size, int* err) {
    while (*size < cap) {
        const size_t n = cap - *size < SDRTRUNK_JSON_READ_CHUNK ? cap - *size : SDRTRUNK_JSON_READ_CHUNK;
        const size_t r = fread(text + *size, 1, n, f);
        *err = errno;
        *size += r;
        if (r < n) {
            return ferror(f) ? sdrtrunk_json_read_failed(SDRTRUNK_READ_ERROR) : SDRTRUNK_READ_OK;
        }
        if (s_sdrtrunk_test_read_hook != NULL) {
            s_sdrtrunk_test_read_hook(*size);
        }
        if (dsd_exitflag_load() == 1) {
            return SDRTRUNK_READ_STOPPED;
        }
    }
    return SDRTRUNK_READ_OK;
}

/* The whole SDRTrunk export at @p f, read from its start through EOF into one NUL-terminated buffer the caller frees
   (*@p out_text, its length in *@p out_size), or why not, with errno after the failing call in *@p err. The exit flag
   is looked at after each MiB, and sampled as any call fails (sdrtrunk_json_read_failed()). A file is one call (issue
   #888), so it is parsed with one state: a long call's text is not cut at a buffer's end and read again from the
   start. */
static sdrtrunk_read_status
sdrtrunk_json_read_whole(FILE* f, char** out_text, size_t* out_size, int* err) {
    *out_text = NULL;
    *out_size = 0U;
    *err = 0;
    // The cookie probe read up to four bytes even of a JSON export: rewind so compact JSON keeps its first property.
    if (fseek(f, 0L, SEEK_SET) != 0) {
        *err = errno;
        return sdrtrunk_json_read_failed(SDRTRUNK_READ_REWIND_FAILED);
    }
    size_t cap = SDRTRUNK_JSON_READ_CHUNK;
    size_t size = 0;
    char* text = NULL;
    sdrtrunk_read_status st = SDRTRUNK_READ_OK;
    for (;;) {
        char* grown = (char*)realloc(text, cap + 1U);
        if (grown == NULL) {
            *err = errno;
            /* Sampled before the cleanup: a Stop during it cannot turn the failure into one. */
            const sdrtrunk_read_status failed = sdrtrunk_json_read_failed(SDRTRUNK_READ_NO_MEMORY);
            free(text);
            return failed;
        }
        text = grown;
        st = sdrtrunk_json_read_chunks(f, text, cap, &size, err);
        if (st != SDRTRUNK_READ_OK || size < cap || cap >= DSD_SDRTRUNK_JSON_MAX_BYTES) {
            break;
        }
        cap = cap * 2U < DSD_SDRTRUNK_JSON_MAX_BYTES ? cap * 2U : DSD_SDRTRUNK_JSON_MAX_BYTES;
    }
    if (st == SDRTRUNK_READ_OK && size == cap) {
        const int c = fgetc(f);
        *err = errno;
        const int stopped = dsd_exitflag_load() == 1;
        if (c != EOF) {
            /* A byte past the cap is a refusal, unless Stop came while it was read. */
            st = stopped ? SDRTRUNK_READ_STOPPED : SDRTRUNK_READ_TOO_LARGE;
        } else if (ferror(f)) {
            st = stopped ? SDRTRUNK_READ_STOPPED : SDRTRUNK_READ_ERROR;
        }
    }
    if (st != SDRTRUNK_READ_OK) {
        free(text);
        return st;
    }
    text[size] = '\0';
    *out_text = text;
    *out_size = size;
    return SDRTRUNK_READ_OK;
}

/* "SDRTrunk MBE file <name>", or "the MBE input" for a direct call that names none, into @p buf. */
static const char*
sdrtrunk_json_label(const char* name, char* buf, size_t cap) {
    if (name == NULL || name[0] == '\0') {
        return "the MBE input";
    }
    DSD_SNPRINTF(buf, cap, "SDRTrunk MBE file %s", name);
    return buf;
}

/* The outcome of a read that did not end in a text, logged (a Stop silently). */
static dsd_mbe_file_outcome
sdrtrunk_json_read_outcome(sdrtrunk_read_status st, const char* name) {
    char buf[1100];
    const char* label = sdrtrunk_json_label(name, buf, sizeof buf);
    switch (st) {
        case SDRTRUNK_READ_STOPPED: return DSD_MBE_FILE_STOPPED;
        case SDRTRUNK_READ_TOO_LARGE:
            LOG_ERROR("%s is larger than %lu MiB: not played\n", label,
                      DSD_SDRTRUNK_JSON_MAX_BYTES / (1024UL * 1024UL));
            break;
        case SDRTRUNK_READ_REWIND_FAILED: LOG_ERROR("Failed to rewind %s\n", label); break;
        case SDRTRUNK_READ_NO_MEMORY: LOG_ERROR("Failed to allocate memory to read %s\n", label); break;
        default: LOG_ERROR("Failed to read %s\n", label); break;
    }
    return DSD_MBE_FILE_UNREADABLE;
}

/* The check pass (issue #1037 part 2): the export's members, from its start, through the same member reader as the
   walk with a protocol of its own, until the first "hex" whose value is a frame the walk plays (its key's offset and
   the protocol it is read under) or the end of the text. It writes nothing (not the text, a context, opts or state),
   runs no handler and prints nothing. It looks at Stop after each member read (the check hook first, with the offset
   reached, or with the text's size at its end), the eligible member's and the last included: each read can pass a whole
   skipped container, separator run or string. */
static dsd_sdrtrunk_check_result
sdrtrunk_json_check(char* text, size_t size) {
    dsd_sdrtrunk_check_result result = {DSD_SDRTRUNK_CHECK_NO_CONTENT, -1, DSD_SDRTRUNK_PROTO_NONE};
    sdrtrunk_json_cursor cursor;
    sdrtrunk_json_cursor_init(&cursor, text);
    dsd_sdrtrunk_proto_id protocol = DSD_SDRTRUNK_PROTO_NONE;
    for (;;) {
        sdrtrunk_json_member m;
        const int more = sdrtrunk_json_next_member(&cursor, sdrtrunk_json_protocol_number(protocol), 0, &m);
        if (s_sdrtrunk_test_check_hook != NULL) {
            s_sdrtrunk_test_check_hook(more ? (size_t)(cursor.p - text) : size);
        }
        if (dsd_exitflag_load() == 1) {
            result.status = DSD_SDRTRUNK_CHECK_STOPPED;
            return result;
        }
        if (!more) {
            return result;
        }
        if (m.kind == SDRTRUNK_MEMBER_PROTOCOL && m.value != NULL) {
            const dsd_sdrtrunk_proto_id named = sdrtrunk_json_protocol_of(m.value, m.value_len);
            protocol = named != DSD_SDRTRUNK_PROTO_NONE ? named : protocol;
        } else if (m.kind == SDRTRUNK_MEMBER_HEX
                   && sdrtrunk_json_frame_plays(sdrtrunk_json_protocol_number(protocol), m.value, m.value_len)) {
            result.status = DSD_SDRTRUNK_CHECK_ELIGIBLE;
            result.offset = m.offset;
            result.protocol = protocol;
            return result;
        }
    }
}

dsd_sdrtrunk_check_result
dsd_sdrtrunk_json_check_text(char* text, size_t size) {
    return sdrtrunk_json_check(text, size);
}

/* sdrtrunk_json_judge()'s verdict on a file that names ProVoice or YSF and is not in SDRTrunk's shape. */
enum { SDRTRUNK_JSON_REFUSED = 2 };

/* The file's verdict before its check pass: sdrtrunk_json_shape()'s, but SDRTRUNK_JSON_REFUSED for a NONSTANDARD file
   any record of which names ProVoice or YSF. SDRTrunk writes one call a file, so none of its own is one. In another
   shape a ProVoice frame may come before the mark that mutes it, and a member ahead of its record's protocol is read
   as the last record's: refused whole, so neither shares a file with another record. A file of other protocols keeps
   its verdict. Reads as the walk does (the same member reader) and writes nothing; Stop is looked at after each
   member. */
static int
sdrtrunk_json_judge(char* text, size_t size) {
    int verdict = sdrtrunk_json_shape(text, size);
    if (verdict != SDRTRUNK_JSON_NONSTANDARD) {
        return verdict;
    }
    sdrtrunk_json_cursor cursor;
    sdrtrunk_json_cursor_init(&cursor, text);
    int protocol = -1;
    sdrtrunk_json_member m;
    while (verdict == SDRTRUNK_JSON_NONSTANDARD && sdrtrunk_json_next_member(&cursor, protocol, 0, &m)) {
        if (dsd_exitflag_load() == 1) {
            verdict = SDRTRUNK_JSON_STOPPED;
        } else if (m.kind == SDRTRUNK_MEMBER_PROTOCOL && m.value != NULL) {
            const dsd_sdrtrunk_proto_id named = sdrtrunk_json_protocol_of(m.value, m.value_len);
            protocol = named != DSD_SDRTRUNK_PROTO_NONE ? sdrtrunk_json_protocol_number(named) : protocol;
            if (named == DSD_SDRTRUNK_PROTO_PROVOICE || named == DSD_SDRTRUNK_PROTO_YSF) {
                verdict = SDRTRUNK_JSON_REFUSED;
            }
        }
    }
    return verdict;
}

/* The outcome of a file that does not commit, logged (a Stop silently). */
static dsd_mbe_file_outcome
sdrtrunk_json_refusal_outcome(int shape, dsd_sdrtrunk_check_status check, const char* name) {
    char buf[1100];
    const char* label = sdrtrunk_json_label(name, buf, sizeof buf);
    if (shape == SDRTRUNK_JSON_REFUSED) {
        LOG_ERROR(
            "%s names a ProVoice or YSF call but is not in the shape SDRTrunk writes (one call record, its members "
            "in SDRTrunk's order, \"encrypted\" before a ProVoice call's frames): not played\n",
            label);
    } else if (check == DSD_SDRTRUNK_CHECK_STOPPED) {
        return DSD_MBE_FILE_STOPPED;
    } else {
        LOG_ERROR("%s holds no voice frame this reader plays: not played\n", label);
    }
    return DSD_MBE_FILE_NO_CONTENT;
}

/* How many frames of a ProVoice call not marked encrypted were muted, said once for the file. An encrypted call's own
   row says it is. */
static void
sdrtrunk_json_note_muted(const sdrtrunk_json_context* ctx, const char* name) {
    if (ctx->group_muted != 0U) {
        char buf[1100];
        LOG_WARN("%s: %llu of %llu ProVoice frames are in messages marked encrypted and are muted\n",
                 sdrtrunk_json_label(name, buf, sizeof buf), (unsigned long long)ctx->group_muted,
                 (unsigned long long)ctx->frames_played);
    }
}

// Each file replays its own traffic. An SDRTrunk JSON export leaves its last
// call open and its protocol set at EOF, and a raw .imb/.amb/.dmb that follows
// publishes neither, so the output gates would judge it on the previous file's
// talkgroup, or as an unclassified live P25 call. Start each file as a fresh
// -r run does: no call and no protocol. Nor does a file record into another's
// recording (issue #888): a raw file plays with no call, so the audio it left
// in the slot file closes here, unexported and as no row's (or as the ended
// call's whose row has yet to commit), instead of joining the next file's, or
// a named call's commit publishing it as that call's. An SDRTrunk JSON file's
// reader ends the earlier file here itself, once the file is read and checked
// (read_sdrtrunk_json_format()), so a Stop before then, or a file it refuses,
// leaves that call as it was, its speech decoder included.
void
dsd_mbe_file_end_replayed_call(dsd_opts* opts, dsd_state* state) {
    if (dsd_call_state_end(state, 0U, 0.0) > 0) {
        dsd_event_sync_slot(opts, state, 0U);
    }
    dsd_event_flush_orphan_recordings(opts, state);
    state->synctype = DSD_SYNC_NONE;
    state->lastsynctype = DSD_SYNC_NONE;
    // A file is a reception of its own: its first frame starts from a fresh speech decoder, clear high-pass state
    // (issue #653) and the start gain (issue #518).
    mbe_file_start_speech(state);
    dsd_voice_level_reset(state, -1);
}

/* A voice frame of the export played, its call published: a DMR call that names no party is shown while its voice is
   fresh (dsd_call_snapshot_anonymous_voice()), so its media is marked; then what @p list does between frames. No other
   protocol's call is shown by its media, and this reader leaves theirs unmarked. */
static void
sdrtrunk_json_frame_played(dsd_opts* opts, dsd_state* state, dsd_mbe_playlist* list) {
    if (DSD_SYNC_IS_DMR(state->synctype)) {
        (void)dsd_call_state_update_media(state, 0U, 1, 0.0);
    }
    dsd_mbe_playlist_frame_played(list, opts, state);
}

/* One member the walk read (@p m) taken, and what follows it: the row staged as the frames begin, and a frame played,
   or a ProVoice or YSF one lost. */
static void
sdrtrunk_json_walk_member(dsd_opts* opts, dsd_state* state, sdrtrunk_json_context* ctx, const sdrtrunk_json_member* m,
                          int shape, dsd_mbe_playlist* list) {
    const uint64_t frames_before = ctx->frames_played;
    sdrtrunk_json_process_member(opts, state, ctx, m);
    if (ctx->is_enc == 0) {
        ctx->ks_idx = 0;
    }
    if (m->kind == SDRTRUNK_MEMBER_FRAMES && shape == SDRTRUNK_JSON_STANDARD) {
        /* SDRTrunk names the call's parties before its frames: the row is staged with them, and the start alert
           sounds, before the first frame plays (issue #1093). */
        dsd_event_sync_slot(opts, state, 0);
    }
    if (ctx->frames_played != frames_before) {
        sdrtrunk_json_frame_played(opts, state, list);
    } else if (m->kind == SDRTRUNK_MEMBER_HEX && sdrtrunk_json_unkeyed(ctx)) {
        dsd_mbe_playlist_frame_lost(list, opts, state);
    }
}

/* The walk over a committed export's @p size bytes of @p text: the earlier file's call ended, the reader's state set up
   as for a fresh -r run, then every member read and taken in order (sdrtrunk_json_process_member()), Stop honoured at
   each, as it always has; the frames it played, the first one's offset and protocol, and the outcome into @p result. */
static void
sdrtrunk_json_walk(dsd_opts* opts, dsd_state* state, char* text, size_t size, int shape, const char* name,
                   dsd_mbe_playlist* list, dsd_mbe_file_result* result) {
    dsd_mbe_file_end_replayed_call(opts, state);
    dsd_mbe_playlist_begin_file(list);
    sdrtrunk_json_context ctx;
    sdrtrunk_json_context_init(&ctx);
    sdrtrunk_json_reset_event_state(state);
    sdrtrunk_json_reset_crypto_state(state);
    dsd_event_sync_slot(opts, state, 0);
    /* A stamp staged before the file (an earlier file's frame, with no call to commit it) is not this file's; a row
       still waiting on its verdict keeps its own. */
    if (dsd_call_state_pending_row_epoch(state, 0U) == 0U) {
        sdrtrunk_json_clear_staged_stamp(state);
    }

    if (shape != SDRTRUNK_JSON_STANDARD) {
        sdrtrunk_json_note_unrecorded(opts, name);
    }
    s_sdrtrunk_per_call_off = shape != SDRTRUNK_JSON_STANDARD;

    /* Members are read by name: a token that is no key (a value no member took) is passed over. */
    sdrtrunk_json_cursor cursor;
    sdrtrunk_json_cursor_init(&cursor, text);
    int stopped = 0;
    for (size_t i = 0; i < size; i++) {
        if (dsd_exitflag_load() == 1) {
            stopped = 1;
            break;
        }
        sdrtrunk_json_member m;
        if (!sdrtrunk_json_next_member(&cursor, ctx.protocol, 1, &m)) {
            break;
        }
        if (m.kind == SDRTRUNK_MEMBER_NONE) {
            continue;
        }
        sdrtrunk_json_walk_member(opts, state, &ctx, &m, shape, list);
    }
    s_sdrtrunk_per_call_off = 0;

    dsd_event_sync_slot(opts, state, 0);
    if (shape == SDRTRUNK_JSON_STANDARD && ctx.frames_played > 0U) {
        /* A call of which nothing played is not shown as the one heard: a Stop can come before the first frame, and any
           other file can end on a record with none. */
        dsd_mbe_playlist_end_file(list, opts, state);
    }
    if (opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
    DSD_FPRINTF(stderr, "\n");
    sdrtrunk_json_note_muted(&ctx, name);

    result->frames_played = ctx.frames_played;
    result->first_offset = ctx.first_offset;
    result->first_protocol = (int)ctx.first_protocol;
    if (stopped) {
        result->outcome = DSD_MBE_FILE_STOPPED;
    } else if (ctx.frames_played == 0U) {
        result->outcome = DSD_MBE_FILE_NO_CONTENT; /* excluded by the check pass, which found a frame it plays */
    } else {
        result->outcome = shape == SDRTRUNK_JSON_STANDARD ? DSD_MBE_FILE_PLAYED : DSD_MBE_FILE_PLAYED_NONSTANDARD;
    }
}

dsd_mbe_file_result
dsd_sdrtrunk_json_play(dsd_opts* opts, dsd_state* state, FILE* f, const char* name, dsd_sdrtrunk_caller caller,
                       dsd_mbe_playlist* list) {
    dsd_mbe_file_result result = {DSD_MBE_FILE_NO_CONTENT, 0U, -1, (int)DSD_SDRTRUNK_PROTO_NONE};
    char* text = NULL;
    size_t size = 0;
    int err = 0;
    const sdrtrunk_read_status st = sdrtrunk_json_read_whole(f, &text, &size, &err);
    if (st != SDRTRUNK_READ_OK) {
        /* Unread (refused, cut by Stop, or a read error): it plays nothing and changes nothing, so the earlier file's
           call goes on as it was. */
        result.outcome = sdrtrunk_json_read_outcome(st, name);
        return result;
    }

    /* Checked before it plays, with nothing changed: its shape, then whether it holds a frame the reader plays. A Stop
       during either leaves the call and the recordings as they were, the earlier file's included, and a Stop part-way
       through the playback leaves the verdict on the whole file. Only then does the earlier file end
       (dsd_mbe_file_end_replayed_call()). */
    const int shape = sdrtrunk_json_judge(text, size);
    dsd_sdrtrunk_check_result check = {DSD_SDRTRUNK_CHECK_STOPPED, -1, DSD_SDRTRUNK_PROTO_NONE};
    if (shape == SDRTRUNK_JSON_STANDARD || shape == SDRTRUNK_JSON_NONSTANDARD) {
        check = sdrtrunk_json_check(text, size);
    }
    if (check.status != DSD_SDRTRUNK_CHECK_ELIGIBLE) {
        result.outcome = sdrtrunk_json_refusal_outcome(shape, check.status, name);
        free(text);
        return result;
    }
    /* The playlist's readiness, before anything of the file is committed (issue #1023): a run that stops there leaves
       the earlier file's call as it was. */
    if (!dsd_mbe_playlist_ready(list, opts, state)) {
        result.outcome = DSD_MBE_FILE_STOPPED;
        free(text);
        return result;
    }

    /* The commit: a playlist's file becomes the run's, and is announced. */
    if (caller == DSD_SDRTRUNK_CALLER_PLAYLIST) {
        if (opts->mbe_in_file != name) {
            DSD_SNPRINTF(opts->mbe_in_file, sizeof(opts->mbe_in_file), "%s", name);
        }
        opts->mbe_in_f = f;
        state->mbe_file_type = 3;
        DSD_FPRINTF(stderr, "\n playing %s\n", mbe_input_name(name));
    }
    sdrtrunk_json_walk(opts, state, text, size, shape, name, list, &result);
    free(text);
    return result;
}

void
read_sdrtrunk_json_format(dsd_opts* opts, dsd_state* state) {
    (void)dsd_sdrtrunk_json_play(opts, state, opts->mbe_in_f, opts->mbe_in_file, DSD_SDRTRUNK_CALLER_DIRECT, NULL);
}
