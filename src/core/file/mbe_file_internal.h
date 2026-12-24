// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The outcome of one played MBE file (issue #1037 part 2), shared by the readers (dsd_file.c) and the playlist
   (dsd_mbe_play_files(), dsd_mbe.c); not part of any public header. A file is opened and its cookie read with nothing
   of the run changed, then staged (a raw file's first record read; an SDRTrunk export read, its shape checked and
   checked for a frame it plays) and only then committed: its name, stream and type become the run's
   (opts->mbe_in_file, opts->mbe_in_f, state->mbe_file_type), the earlier file's call ends and the file plays. A file
   that never commits changes nothing. */

#ifndef DSD_NEO_SRC_CORE_FILE_MBE_FILE_INTERNAL_H_
#define DSD_NEO_SRC_CORE_FILE_MBE_FILE_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/vocoder.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A raw file's record layout. */
typedef enum {
    DSD_MBE_RECORD_IMBE_4400 = 0,    /**< 12 bytes: the error byte and 11 of the frame (.imb) */
    DSD_MBE_RECORD_AMBE_2450 = 1,    /**< 8 bytes: the error byte, 6 of the frame and its last bit (.amb, .dmb) */
    DSD_MBE_RECORD_IMBE_CONTEXT = 2, /**< 13 bytes: the error byte, 11 of the frame and the context byte (.imc) */
} dsd_mbe_record_format;

/** The most bytes a raw record holds. */
#define DSD_MBE_RECORD_MAX_BYTES 13U

/** The record layout of a raw file of @p type (one of the DSD_MBE_FILE_* raw types, <dsd-neo/core/file_io.h>). */
dsd_mbe_record_format dsd_mbe_file_record_format(int type);

/** What one record read found (dsd_mbe_file_read_record()). */
typedef enum {
    DSD_MBE_READ_OK = 0, /**< a whole record */
    DSD_MBE_READ_END,    /**< no byte: the end of the file */
    DSD_MBE_READ_SHORT,  /**< part of a record, then the end of the file */
    DSD_MBE_READ_ERROR,  /**< the stream failed (ferror()), whatever was read before */
} dsd_mbe_read_status;

/** One raw record as read: its bytes (the part read on DSD_MBE_READ_SHORT), how many, and errno after a failed read. */
typedef struct {
    unsigned char bytes[DSD_MBE_RECORD_MAX_BYTES];
    size_t len;
    int err;
} dsd_mbe_file_record;

/** The record size of @p format: 12, 8 or 13 bytes. */
size_t dsd_mbe_record_size(dsd_mbe_record_format format);

/**
 * One fread() of a whole record of @p format from @p f into @p rec, nothing else read or written: DSD_MBE_READ_OK for
 * a whole one; else, the stream's error first (DSD_MBE_READ_ERROR, errno saved in rec->err right after the read), no
 * byte (DSD_MBE_READ_END) or part of one (DSD_MBE_READ_SHORT). Never looks at the exit flag.
 */
dsd_mbe_read_status dsd_mbe_file_read_record(FILE* f, dsd_mbe_record_format format, dsd_mbe_file_record* rec);

/** What a record keeps of its frame's decode beside the frame: what -r hands back to mbelib-neo with it. */
typedef struct {
    int total;         /**< bit errors in all the frame's code words */
    int c0;            /**< those of the first code word, when @c c0_valid */
    uint8_t c0_valid;  /**< the record keeps the C0 count: an .amb error byte behind DSD_MBE_AMB_ERR_FLAG, or an .imc
                            record whose synthesis had C0 and C4 context (DSD_MBE_IMC_CONTEXT) */
    uint8_t c4_errors; /**< .imc with @c c0_valid: 1 when the frame's C4 word had errors, else 0 */
    uint8_t marked;    /**< the record says how its frame was decoded (DSD_MBE_AMB_TAIL_MARKED; every .imc record);
                            else the three below are 0 */
    uint8_t soft;      /**< decoded from soft decisions */
    uint8_t rejected;  /**< AMBE: the frame decoder did not trust the frame's code words, it played as a lost frame */
    uint8_t provoice;  /**< .imc: a ProVoice (IMBE 7100x4400) frame */
} dsd_mbe_record_context;

/** A whole IMBE record's frame into @p imbe_d (88 bits) and its error counts into state, printed under -Z and written to
 *  the frame log as readImbe4400Data() always has; into @p context (NULL: not wanted) what the record keeps of the
 *  decode: the total alone of a 12-byte .imb record, the context byte of a 13-byte .imc one (rec->len tells them
 *  apart), whose C0 count then shows as the first error count as it did live. */
void dsd_mbe_file_take_imbe(dsd_opts* opts, dsd_state* state, const dsd_mbe_file_record* rec, char* imbe_d,
                            dsd_mbe_record_context* context);

/** A whole AMBE record's frame into @p ambe_d (49 bits), its error counts (and C0, DSD_MBE_AMB_ERR_FLAG) into state,
 *  printed under -Z and written to the frame log as readAmbe2450Data() always has; into @p context (NULL: not wanted)
 *  what the record keeps of the decode, the marks of its last byte among it. */
void dsd_mbe_file_take_ambe(dsd_opts* opts, dsd_state* state, const dsd_mbe_file_record* rec, char* ambe_d,
                            dsd_mbe_record_context* context);

/** What opening a file and reading its cookie found. */
typedef enum {
    DSD_MBE_OPEN_OK = 0,     /**< open, its type known: the stream is handed over */
    DSD_MBE_OPEN_UNOPENED,   /**< it could not be opened */
    DSD_MBE_OPEN_UNREADABLE, /**< its cookie could not be read */
    DSD_MBE_OPEN_NO_CONTENT, /**< an incomplete cookie (not .mbe) or one no reader knows */
    DSD_MBE_OPEN_STOPPED,    /**< Stop came first (DSD_MBE_STOP_HONOURED only) */
} dsd_mbe_open_status;

/** Whether an operation reads the exit flag. */
typedef enum {
    DSD_MBE_STOP_IGNORED = 0,  /**< never (openMbeInFile(), which an embedder may call with the flag left set) */
    DSD_MBE_STOP_HONOURED = 1, /**< the playlist's: a failing call samples it at once, and it is looked at after one
                                    that succeeds */
} dsd_mbe_stop_policy;

/** A file opened and its cookie read. @c f is non-NULL only with DSD_MBE_OPEN_OK: a refused or failed candidate is
 *  closed inside. @c type: a DSD_MBE_FILE_* value (-1 when not OK). @c err: errno saved right after the
 *  failing call. */
typedef struct {
    FILE* f;
    int type;
    dsd_mbe_open_status status;
    int err;
} dsd_mbe_open;

/**
 * Opens @p path and reads its four-byte cookie, writing nothing to opts or state: the opener and cookie read of
 * openMbeInFile(), its failure logged with the file's name (an empty name as "the MBE input"). A cookie cut short
 * hands an .mbe file on as SDRTrunk (type 3); any other file with one is refused (DSD_MBE_OPEN_NO_CONTENT). With
 * DSD_MBE_STOP_HONOURED the exit flag is sampled right after a failing open or cookie read (set: DSD_MBE_OPEN_STOPPED,
 * nothing logged) and looked at after the cookie is read.
 */
dsd_mbe_open dsd_mbe_file_open_checked(const char* path, dsd_mbe_stop_policy stop);

/** The protocol an SDRTrunk record names, as the reader recognises it (not the reader's protocol number, which DMR and
 *  P25 Phase 2 share). */
typedef enum {
    DSD_SDRTRUNK_PROTO_NONE = 0,
    DSD_SDRTRUNK_PROTO_P25P1,
    DSD_SDRTRUNK_PROTO_P25P2,
    DSD_SDRTRUNK_PROTO_DMR,
    DSD_SDRTRUNK_PROTO_NXDN,
    DSD_SDRTRUNK_PROTO_PROVOICE, /**< EDACS-PROVOICE-IMBE7100 */
    DSD_SDRTRUNK_PROTO_YSF,
} dsd_sdrtrunk_proto_id;

/** How one file of a playlist ended. */
typedef enum {
    DSD_MBE_FILE_PLAYED = 0,         /**< it committed and played to its end */
    DSD_MBE_FILE_PLAYED_NONSTANDARD, /**< an SDRTrunk export not in SDRTrunk's shape that played */
    DSD_MBE_FILE_UNOPENED,           /**< a failure: it could not be opened */
    DSD_MBE_FILE_UNREADABLE,         /**< a failure: a read failed (before or after frames played) */
    DSD_MBE_FILE_NO_CONTENT,         /**< a failure: nothing in it this reader plays */
    DSD_MBE_FILE_STOPPED,            /**< Stop ended it (frames kept, or none): never a failure */
} dsd_mbe_file_outcome;

/** Whether @p outcome is one dsd_mbe_play_files() counts as a failed file. */
int dsd_mbe_file_outcome_failed(dsd_mbe_file_outcome outcome);

typedef struct {
    dsd_mbe_file_outcome outcome;
    uint64_t frames_played; /* raw inputs have no size cap: 32 bits would wrap at 32 GiB of AMBE records */
    int64_t first_offset;   /* byte offset of the first played frame (raw: its record; SDRTrunk: its "hex" key); -1 */
    int first_protocol;     /* SDRTrunk: the dsd_sdrtrunk_proto_id the first played frame was read under; raw: type */
} dsd_mbe_file_result;

/** The SDRTrunk check pass's own result (sdrtrunk_json_check()), kept apart from the walk's. */
typedef enum {
    DSD_SDRTRUNK_CHECK_ELIGIBLE = 0, /**< a frame the walk plays: @c offset and @c protocol name it */
    DSD_SDRTRUNK_CHECK_NO_CONTENT,   /**< none */
    DSD_SDRTRUNK_CHECK_STOPPED,      /**< Stop came during the check */
} dsd_sdrtrunk_check_status;

typedef struct {
    dsd_sdrtrunk_check_status status;
    int64_t offset; /* the byte offset of the eligible frame's "hex" key; -1 */
    dsd_sdrtrunk_proto_id protocol;
} dsd_sdrtrunk_check_result;

/** One run of dsd_mbe_play_files_when_ready() as the readers carry it (mbe_playlist.c): its readiness function, when it
 *  last published and what the sound device had been given. dsd_mbe_playlist_start() sets it. */
typedef struct {
    dsd_mbe_play_ready_fn ready; /**< NULL when there is none, or once it answered DSD_MBE_PLAY_PROCEED */
    void* context;
    uint64_t published_ms;  /**< when the last publication went out, with @c published */
    uint64_t device_frames; /**< what the sound device had been given when the last frame had played */
    uint8_t published;      /**< the file playing has been published */
    uint8_t played;         /**< a frame of the file has played, whether a frontend was there or not */
} dsd_mbe_playlist;

/** Starts @p list for a run, with nothing published. What an earlier session gave the sound device is no frame of it. */
void dsd_mbe_playlist_start(dsd_mbe_playlist* list, dsd_mbe_play_ready_fn ready, void* context);

/**
 * A file's commit boundary: 1 when it may commit (no @p list, no readiness function, or the function answered
 * DSD_MBE_PLAY_PROCEED, after which it is cleared), 0 when the function answered DSD_MBE_PLAY_STOPPED.
 */
int dsd_mbe_playlist_ready(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state);

/** A file committed: its first played frame publishes at once. */
void dsd_mbe_playlist_begin_file(dsd_mbe_playlist* list);

/**
 * One frame of the committed file played, its call published to the call state. In order: slot 0's receive verdict is
 * refreshed while a frontend listens, the frontends' commands run (opts->playfiles == 1 only), the snapshots are
 * published when due, and a frame that was not heard, on a sound device or muted on another output but -o null, waits
 * its own 20 ms. Nothing without a @p list (a reader called directly).
 */
void dsd_mbe_playlist_frame_played(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state);

/**
 * One frame of the committed file was lost. Once a frame of the file has played it is what an unheard one is to
 * dsd_mbe_playlist_frame_played(). Before that it only takes its time, ended by a Stop: the call may yet be stopped
 * with nothing of it played and is not to be shown, and a command's handler publishes too, so the commands wait.
 */
void dsd_mbe_playlist_frame_lost(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state);

/** The committed file ended, its last members read and its row synced: published whatever the interval. For a raw file
 *  or one in SDRTrunk's shape, whose one call is then the one that played. */
void dsd_mbe_playlist_end_file(dsd_mbe_playlist* list, const dsd_opts* opts, dsd_state* state);

/** Whether a publication is due at @p now_ms: none yet for the file, or 50 ms since the last. */
int dsd_mbe_playlist_publish_due(const dsd_mbe_playlist* list, uint64_t now_ms);

/** Who plays an SDRTrunk export. */
typedef enum {
    DSD_SDRTRUNK_CALLER_DIRECT =
        0,                        /**< read_sdrtrunk_json_format(): the caller's stream and identity, no announcement */
    DSD_SDRTRUNK_CALLER_PLAYLIST, /**< dsd_mbe_play_files(): the commit makes the file the run's and announces it */
} dsd_sdrtrunk_caller;

/**
 * Plays the SDRTrunk export open at @p f, named @p name, from its start: read whole, its shape checked, then checked
 * for a frame the reader plays (each Stop-aware); then @p list's readiness (NULL: none; DSD_MBE_PLAY_STOPPED ends it
 * stopped there); then the commit (the identity, for the playlist; the "playing" line; the earlier file's call ended)
 * and the walk, Stop honoured at each member. Borrows @p f: never closes it. A file that does not commit changes nothing
 * and logs why (named; "the MBE input" for an empty name), except Stop.
 */
dsd_mbe_file_result dsd_sdrtrunk_json_play(dsd_opts* opts, dsd_state* state, FILE* f, const char* name,
                                           dsd_sdrtrunk_caller caller, dsd_mbe_playlist* list);

/** The check pass alone, on @p size bytes of NUL-terminated @p text, which it reads and never writes (tests). */
dsd_sdrtrunk_check_result dsd_sdrtrunk_json_check_text(char* text, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_CORE_FILE_MBE_FILE_INTERNAL_H_ */
