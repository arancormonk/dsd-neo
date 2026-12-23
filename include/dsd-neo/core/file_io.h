// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Core file I/O helpers used by CLI/UI orchestration.
 *
 * Declares file-related helpers implemented in core.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_FILE_IO_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_FILE_IO_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sndfile_fwd.h>

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mbe_process_result;

/* One legacy .imb record (12 bytes: state->errs2 as the error byte, then the frame's 88 bits) into opts->mbe_out_f:
   the format of older captures and other tools, which -r still plays. The capture writes .imc records. */
void saveImbe4400Data(dsd_opts* opts, const dsd_state* state, const char* imbe_d);
/* IMBE capture records (.imc, issue #1127): 13 bytes, the frame's total error count (a whole byte), its 88 bits, and
   a context byte that says what else mbelib-neo judged the frame by, so that -r hands the synthesis what the live
   decode handed it. An .imb record keeps the total alone, and its replay falls back to mbelib-neo's rule for a frame
   without context (repeat above 5 errors in all), which drops frames the live decode played. The byte:
   DSD_MBE_IMC_CONTEXT, the synthesis had the C0 and C4 counts (it has none of a frame whose bits a keystream changed,
   which is judged by its total live too); then bits 3 to 0 the C0 count, to DSD_MBE_IMC_C0_MAX, and DSD_MBE_IMC_C4
   that C4 had errors (mbelib-neo reads the two only as "C0 of 2 or more" and "C4 not 0"). DSD_MBE_IMC_SOFT, decoded
   from soft decisions. DSD_MBE_IMC_PROVOICE, a ProVoice (IMBE 7100x4400) frame, which mbelib-neo plays with another
   pitch grid, without the P25 tone model and with other mute noise (MBE_PROCESS_FLAG_PROVOICE): P25 Phase 1, YSF
   full rate and ProVoice captures share the format, as they shared .imb. */
#define DSD_MBE_IMC_CONTEXT       0x80U
#define DSD_MBE_IMC_SOFT          0x40U
#define DSD_MBE_IMC_PROVOICE      0x20U
#define DSD_MBE_IMC_C4            0x10U
#define DSD_MBE_IMC_C0_MAX        15
/* The largest total an .imc record holds: the cells of an IMBE frame (8 words of 23), which is also the largest count
   mbelib-neo takes (it refuses a result with more, and the frame would play silent). The writer bounds the byte, and
   a record read with more (a damaged file) plays as one with this many and no context, which the library conceals. */
#define DSD_MBE_IMC_TOTAL_MAX     184
/* AMBE 2450 records (.amb): the error byte packs the frame's C0 and total error counts behind DSD_MBE_AMB_ERR_FLAG,
   which -r replay restores as C0 context and error rate. A byte without the flag is a total alone: a frame that was
   decoded without C0 context (YSF V/D type 2, whose total is 0: its vocoder is told of no errors, issue #1122), older
   captures, other tools. */
#define DSD_MBE_AMB_ERR_FLAG      0x80U
#define DSD_MBE_AMB_ERR_C0_SHIFT  4
#define DSD_MBE_AMB_ERR_C0_MAX    7
#define DSD_MBE_AMB_ERR_TOTAL_MAX 15
/* The last byte of an AMBE record (.amb and .dmb) holds the frame's 49th bit in bit 0, which is all any reader takes
   of it (DSD, dsd-fme and this one mask the rest). A record the capture writes (dsd_mbe_out_write_result()) says more
   in the bits above: DSD_MBE_AMB_TAIL_MARKED, that the two marks beside it are the frame's; DSD_MBE_AMB_TAIL_SOFT,
   that it was decoded from soft decisions; DSD_MBE_AMB_TAIL_REJECTED, that the frame decoder did not trust its code
   words (mbelib-neo's MBE_PROCESS_FLAG_SOFT_REJECTED, or MBE_PROCESS_FLAG_C0_UNCORRECTABLE of a hard D-STAR decode),
   so the frame played as a lost one. -r replay hands them back to mbelib-neo, which the counts alone cannot tell: a
   rejected frame repeats as it did live, and a D-STAR frame mutes on its error level only if it was decoded hard.
   Bits 4 to 1 are written 0 and not read. A record without DSD_MBE_AMB_TAIL_MARKED (older captures, other tools,
   saveAmbe2450Data()) replays as it always has: its other bits are not read, and a .dmb frame plays as soft input. */
#define DSD_MBE_AMB_TAIL_BIT      0x01U
#define DSD_MBE_AMB_TAIL_MARKED   0x80U
#define DSD_MBE_AMB_TAIL_SOFT     0x40U
#define DSD_MBE_AMB_TAIL_REJECTED 0x20U
/* One legacy .amb record from state's counts (slot 1: errs, errs2; slot 2: errsR, errs2R), its C0 count always behind
   DSD_MBE_AMB_ERR_FLAG and its last byte unmarked. The capture writes its records with dsd_mbe_out_write_result(). */
void saveAmbe2450Data(dsd_opts* opts, const dsd_state* state, const char* ambe_d);
void saveAmbe2450DataR(dsd_opts* opts, const dsd_state* state, const char* ambe_d);
int dsd_frame_log_enabled(const dsd_opts* opts);
int dsd_frame_detail_enabled(const dsd_opts* opts);
void dsd_frame_logf(dsd_opts* opts, const char* format, ...) DSD_ATTR_FORMAT(printf, 2, 3);
void dsd_frame_log_close(dsd_opts* opts);
int dsd_p25_sm_log_enabled(const dsd_opts* opts);
void dsd_p25_sm_logf(dsd_opts* opts, const char* format, ...) DSD_ATTR_FORMAT(printf, 2, 3);
void dsd_p25_sm_log_close(dsd_opts* opts);
/** The open of the SM log stream in use: a number no earlier open had (reopening the same path included), 0 with no
 *  stream open. A stream's FILE address can come back for another open, this number does not. */
unsigned int dsd_p25_sm_log_generation(const dsd_opts* opts);
void PrintAMBEData(dsd_opts* opts, const dsd_state* state, const char* ambe_d);
/** Under -Z only (never the frame log): one AMBE frame of a burst the decoder holds and does not decode, in
 *  PrintAMBEData()'s -Z layout with @p errs and @p errs2 as its error fields, on a line of its own. */
void dsd_print_held_ambe_data(const dsd_opts* opts, const char* ambe_d, int errs, int errs2);
void PrintIMBEData(dsd_opts* opts, const dsd_state* state, const char* imbe_d);
/** One whole .imb record (12 bytes: the total, then the frame) from opts->mbe_in_f, taken as playback takes it (error
 *  counts, -Z, the frame log): 0, or 1 when no whole record could be read (the end, a record cut short, a read
 *  error), with nothing written. The reader of a DSD_MBE_FILE_IMB file and of saveImbe4400Data()'s records. */
int readImbe4400Data(dsd_opts* opts, dsd_state* state, char* imbe_d);
/** One whole .imc record (13 bytes: the total, the frame, the context byte) from opts->mbe_in_f, as
 *  readImbe4400Data(): the reader of a DSD_MBE_FILE_IMC file and of the IMBE records the capture writes
 *  (dsd_mbe_out_write(), dsd_mbe_out_write_result()), a stream a caller attached included. The two record sizes
 *  differ, so each stream is read with the reader of what was written to it; neither looks at
 *  state->mbe_file_type. state->errs takes the record's C0 count when it has one, else its total. */
int readImbeContextData(dsd_opts* opts, dsd_state* state, char* imbe_d);
/** One whole AMBE 2450 record from opts->mbe_in_f, as readImbe4400Data(). */
int readAmbe2450Data(dsd_opts* opts, dsd_state* state, char* ambe_d);
/** Replay an SDRTrunk JSON MBE file from the start of opts->mbe_in_f.
 * Supports P25, DMR, and NXDN enhanced-half-rate voice. Uses supplied keys;
 * encrypted NXDN DES/AES frames without an IV and DMR AES frames without
 * explicit or verified late-entry context remain muted. Caller initializes
 * FEC tables and allocates the vocoder state as for ordinary MBE playback.
 * The file is read whole before any of it plays; one larger than
 * DSD_SDRTRUNK_JSON_MAX_BYTES, one that cannot be read, and one with no voice
 * frame this reader plays are refused with one log line naming the file
 * (opts->mbe_in_file; "the MBE input" when empty) and play nothing. The call
 * an earlier file left ends, and the vocoder state is reset
 * (dsd_mbe_file_end_replayed_call()), once the file is read, its shape checked
 * and a frame it plays found (issue #1037 part 2); a refused file, or a Stop
 * before then, leaves that call, its recording and the vocoder state as they
 * were. The stream is borrowed: it stays open on every path.
 */
void read_sdrtrunk_json_format(dsd_opts* opts, dsd_state* state);
/**
 * The boundary between two played files (dsd_mbe_play_files()): ends the call the earlier file left on slot 0, closes
 * the audio no call owns in the slot files, unexported, and starts the next file with no protocol, a fresh speech
 * decoder (mbe_initMbeParms()) and fresh voice-chain state. It runs when a file commits: a raw file's first whole
 * record read, an SDRTrunk export read, checked and found to hold a frame the reader plays, with no Stop before then
 * (issue #1037 part 2). A file that does not commit leaves the earlier call as it was.
 */
void dsd_mbe_file_end_replayed_call(dsd_opts* opts, dsd_state* state);
/** The largest SDRTrunk JSON MBE file read_sdrtrunk_json_format() plays: 64 MiB, hours of one call's frames. */
#define DSD_SDRTRUNK_JSON_MAX_BYTES (64UL * 1024UL * 1024UL)

/** The file types state->mbe_file_type names, by the file's 4-byte cookie. */
enum {
    DSD_MBE_FILE_IMB = 0,      /**< .imb: IMBE records with the total alone (older captures, other tools) */
    DSD_MBE_FILE_AMB = 1,      /**< .amb: AMBE 2450 records */
    DSD_MBE_FILE_DMB = 2,      /**< .dmb: D-STAR AMBE 2400 frames in AMBE records */
    DSD_MBE_FILE_SDRTRUNK = 3, /**< an SDRTrunk export (named .mbe) */
    DSD_MBE_FILE_IMC = 4,      /**< .imc: IMBE records with their decode context */
};

/** Opens opts->mbe_in_file and reads its cookie: opts->mbe_in_f the stream (NULL when refused) and state->mbe_file_type
 *  its type, one of DSD_MBE_FILE_* (-1 first; a cookie cut short keeps an .mbe file open as SDRTrunk); a refusal is
 *  logged with the file's name. Never reads the exit flag. A caller that reads the records itself takes the reader of
 *  the type found: readImbe4400Data() for DSD_MBE_FILE_IMB, readImbeContextData() for DSD_MBE_FILE_IMC,
 *  readAmbe2450Data() for DSD_MBE_FILE_AMB and DSD_MBE_FILE_DMB. */
void openMbeInFile(dsd_opts* opts, dsd_state* state);

/** Record format of an MBE capture (-d) file; its 4-byte header and its extension name it. */
typedef enum {
    DSD_MBE_OUT_FORMAT_NONE = 0,
    DSD_MBE_OUT_FORMAT_IMBE = 1,  /**< .imc: IMBE 4400 records with their context (P25 Phase 1, ProVoice, YSF full
                                       rate) */
    DSD_MBE_OUT_FORMAT_AMBE = 2,  /**< .amb: AMBE 2450 records */
    DSD_MBE_OUT_FORMAT_DSTAR = 3, /**< .dmb: D-STAR AMBE 2400 frames in AMBE records */
} dsd_mbe_out_format;

/** Slot masks for dsd_mbe_out_close_protocol(): the slot 1 and slot 2 capture files. */
#define DSD_MBE_OUT_SLOT1 1
#define DSD_MBE_OUT_SLOT2 2
#define DSD_MBE_OUT_BOTH  3

/**
 * MBE capture (-d), issue #661. A capture file holds one owner's frames in one record format: the capture writer
 * creates it in opts->mbe_out_dir with the first frame written to it, and closes it for a frame of another owner or
 * format (on either slot) before it creates the next one. A handle a caller attached itself (owner 0) is written as it
 * is. The owner groups the synctypes of one protocol: P25 Phase 1 and 2 share one (their formats keep them apart) and
 * EDACS shares one with ProVoice.
 */
int dsd_mbe_out_owner_of(int synctype);
/** The protocol a frame belongs to: the synctype processFrame() is dispatching, else state->synctype. */
int dsd_mbe_out_frame_protocol(const dsd_state* state);
/** Whether slot (0 or 1) captures at all: -d is set, or a handle is open. Callers test it before any capture gate. */
int dsd_mbe_out_enabled(const dsd_opts* opts, int slot);
/**
 * Write one frame (bits as the vocoder holds them: 88 IMBE or 49 AMBE) to slot's capture, creating it if need be.
 * Refuses a frame read across a carrier boundary during its dispatch, and a YSF frame before a FICH has verified the
 * transmission on this carrier. The caller has already applied the frame's own output and record gates.
 */
void dsd_mbe_out_write(dsd_opts* opts, dsd_state* state, int slot, dsd_mbe_out_format format, const char* bits);
/** dsd_mbe_out_write() into file slot @p slot of a frame received on @p rx_slot, which the receive policy judges
 * (issue #637): X2-TDMA records both of its slots in the one slot-1 file. */
void dsd_mbe_out_write_rx(dsd_opts* opts, dsd_state* state, int slot, int rx_slot, dsd_mbe_out_format format,
                          const char* bits);
/**
 * dsd_mbe_out_write_rx() of a frame with the result it was synthesized with (issue #1127): @p result as the
 * mbe_process*Dataf() call that played @p bits left it, so its counts and context flags are the ones mbelib-neo
 * judged the frame by, whatever slot it came from and whatever state->errs holds by now. The record keeps what a
 * replay has to hand back: the total; for an .amb record the C0 count behind DSD_MBE_AMB_ERR_FLAG when the synthesis
 * had C0 context (the plain total when it had none); and the marks of DSD_MBE_AMB_TAIL_MARKED in the last byte of an
 * AMBE record; and for an .imc record the context byte (DSD_MBE_IMC_CONTEXT). dsd_mbe_out_write() and
 * dsd_mbe_out_write_rx() are for a caller with counts alone: they read state->errs/errs2 (slot 2: errsR/errs2R),
 * leave an AMBE record unmarked and give an .imc record no context.
 */
void dsd_mbe_out_write_result(dsd_opts* opts, dsd_state* state, int slot, int rx_slot, dsd_mbe_out_format format,
                              const char* bits, const struct mbe_process_result* result);
/** Close the captures in slot_mask that belong to synctype's owner, or that a caller attached (owner 0). */
void dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype);
void openWavOutFileLR(dsd_opts* opts, dsd_state* state);
/** Open the static (-w) WAV at @p path, appending to one that exists; NULL (logged) when it does not open. */
SNDFILE* open_static_wav_file(const char* path);
/** Open the raw (-6) WAV at @p path at the analog sink rate; NULL (logged) when it does not open. */
SNDFILE* open_raw_wav_file(const dsd_opts* opts, const char* path);
SNDFILE* open_wav_file(char* dir, char* temp_filename, size_t temp_filename_size, uint16_t sample_rate, uint8_t ext);
void openWavOutFileRaw(dsd_opts* opts, dsd_state* state);
/**
 * Open opts->symbol_out_file as a manual symbol capture, replacing any capture open (which closes first, as
 * closeSymbolOutFile() closes it). An existing file is overwritten. 0 once the capture's header is on disk; -1, with
 * the capture off and the reason logged here (callers do not log it again), when it is not. Either way automatic mode
 * (symbol_out_file_is_auto) is left off. Overwriting the file Replay last names (opts->symbol_capture_last) empties it,
 * so Replay last is cleared then (also when the stream over the emptied file could not be made), and names it again
 * only when this capture closes cleanly.
 */
int openSymbolOutFile(dsd_opts* opts, dsd_state* state);
/**
 * Open an automatic symbol capture, named from the decode clock to the second (YYYYMMDD_HHMMSS_dibit_capture.bin, in
 * opts->symbol_out_file), as openSymbolOutFile() opens a manual one, except that a file that already has the name is
 * never overwritten: the open fails. On success it arms the hourly rotation (symbol_out_file_is_auto and
 * symbol_out_file_creation_time); on failure automatic mode is off.
 */
int open_auto_symbol_out_file(dsd_opts* opts, dsd_state* state);
SNDFILE* close_wav_file(SNDFILE* wav_file);
/**
 * Write @p count samples to @p file (issue #708). On a per-call segment (one open_wav_file() opened) the first short
 * write latches the segment failed: nothing more is written to it, the failure is counted
 * (<dsd-neo/core/wav_recording.h>) and logged once per run, and the segment is closed and published as usual. Any other
 * handle (static or raw WAV) logs each short write and goes on, as before.
 */
void dsd_wav_segment_write(SNDFILE* file, const short* samples, size_t count, const char* context);
/** The frames @p file holds so far (libsndfile's count, as a close reads it for the journal); 0 for NULL or unknown. */
int64_t dsd_wav_segment_frames(SNDFILE* file);

/** Whose recording a per-call WAV is when it is published, for the recording journal (<dsd-neo/core/wav_journal.h>). */
typedef enum {
    DSD_WAV_OWNER_NONE = 0,    /**< no history row claims it (a dropped epoch, a close after its call's row) */
    DSD_WAV_OWNER_ROW = 1,     /**< the committed row whose push stamp is @c stamp */
    DSD_WAV_OWNER_PENDING = 2, /**< the row epoch @c epoch has yet to commit: closed before its call's row */
} dsd_wav_owner_kind;

/** dsd_wav_owner::slot when no history slot is known. */
#define DSD_WAV_OWNER_SLOT_UNKNOWN 0xFFU

typedef struct {
    dsd_wav_owner_kind kind;
    uint8_t slot;   /**< history slot (0 or 1), or DSD_WAV_OWNER_SLOT_UNKNOWN */
    uint64_t stamp; /**< ROW: the row's push stamp (Event_History_I::push_seq when it was pushed) */
    uint64_t epoch; /**< PENDING: the call epoch whose row will claim it */
} dsd_wav_owner;

/**
 * Whether, and how, a per-call recording's close exports it to rdio-scanner (issue #888 D7). Only the export of a
 * digital voice row with no talkgroup number differs between the two export modes: such a row is exported under the
 * fallback number (dsd_rdio_call_talkgroup()) only when the event layer has kept it, or when an early close finds a row
 * that names a call. Analog rows follow their own rule (issue #668) in both.
 */
typedef enum {
    /** Not exported: the event layer's drop path and orphan flush, and a close with no row. */
    DSD_WAV_EXPORT_NONE = 0,
    /** A commit rotation: the event layer kept the row, so a voice row with no talkgroup takes the fallback. */
    DSD_WAV_EXPORT_COMMITTED = 1,
    /** A close before the row's keep verdict (a WAV stop, the EDACS rotation, the engine's last close, the NFM call's
        end): a voice row with no talkgroup takes the fallback only when it names a call (a target or source, as a
        number or text). */
    DSD_WAV_EXPORT_EARLY = 2,
} dsd_wav_export_mode;

/**
 * Close a per-call WAV, name it from @p event_struct's staged row (Items[0]) and export it to rdio-scanner as
 * `export_mode` (a dsd_wav_export_mode) says. `opened` is the decode time the file was opened (opts->wav_out_open_time
 * or wav_out_open_timeR), 0 when unknown; see dsd_rdio_export_call(). The recording journal records it as @p owner's
 * (NULL: no row's). The event layer's rotation passes the row it committed or merged into with
 * DSD_WAV_EXPORT_COMMITTED, and on its drop path, which rotates the recording of an epoch that gets no history row or
 * log line, DSD_WAV_EXPORT_NONE: that would upload audio tagged with all-zero metadata that the operator has nothing
 * local to correlate against.
 */
SNDFILE* close_and_rename_wav_file_ex(SNDFILE* wav_file, const dsd_opts* opts, const char* wav_out_filename,
                                      const char* dir, const Event_History_I* event_struct, time_t opened,
                                      int export_mode, const dsd_wav_owner* owner);
/**
 * Close and publish slot @p slot's per-call WAV before its call's row commits (the NFM call's end, a WAV stop
 * mid-call, the EDACS analog rotation, the engine's last close), named from the slot's staged row and exported as
 * DSD_WAV_EXPORT_EARLY.
 * The journal records it as pending on the slot's current call epoch, which that epoch's commit links to its row
 * (issue #708); with no call open on the slot, or its row already committed, as no row's. @p state may be NULL.
 */
SNDFILE* close_and_publish_call_wav(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                    const char* wav_out_filename, const char* dir, time_t opened);
/**
 * As close_and_publish_call_wav(), for a recorder that stamps its recording's first sample itself (the NFM call, issue
 * #668): @p started, that decode time, is the start the journal and the rdio-scanner sidecar record (0 when unknown:
 * then as close_and_publish_call_wav(); see dsd_rdio_recording_start()).
 */
SNDFILE* close_and_publish_call_wav_ex(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                       const char* wav_out_filename, const char* dir, time_t opened, time_t started);

/** What names a conventional analog call's recording when it closes without its history row (issue #668): the row's
    frequency in Hz (0 unknown), received tone and service label, as the call last wrote the file under them, and the
    dsd_analog_mode the call was heard in (issue #667; <dsd-neo/core/analog_mode.h>). */
typedef struct {
    int64_t freq_hz;
    dsd_receive_identity identity;
    char service[DSD_SERVICE_LABEL_SIZE];
    uint8_t mode;
} dsd_analog_wav_name;

/**
 * Close a conventional analog call's recording that no longer has its history row (a teardown that skipped the call's
 * own end) and publish it under the analog name @p name gives it (its mode, `NFM`, `AM` or `ANALOG` when unknown; NULL:
 * `ANALOG_FREQ_UNKNOWN`, no tone or service), as the row would have named it, without an rdio export or a journal line.
 * The call's own end exports it (issue #668, close_and_publish_call_wav_ex()).
 */
SNDFILE* close_and_rename_analog_wav_file(SNDFILE* wav_file, const char* wav_out_filename, const char* dir,
                                          const dsd_analog_wav_name* name);

/**
 * Discard a conventional analog reception's temporary recording that is never published (issue #667: it ended before
 * it counted as a call). It closes through the per-call segment table, so a short write's latch goes with it, and the
 * temp file is removed, even after a failed close: no rename, no journal record, no rdio export. What its open or a
 * write already reported (the log line, an open failure's journal error) stays. Returns NULL.
 */
SNDFILE* discard_analog_wav_file(SNDFILE* wav_file, const char* wav_out_filename);
void closeMbeOutFile(dsd_opts* opts, dsd_state* state);
void closeMbeOutFileR(dsd_opts* opts, dsd_state* state);
/**
 * Close the symbol capture, if one is open. A capture that closed cleanly becomes the one Replay last replays
 * (opts->symbol_capture_last); one whose close or record writes failed (the stream's error indicator) is logged once
 * and does not.
 */
void closeSymbolOutFile(dsd_opts* opts, dsd_state* state);
/**
 * Replace an automatic symbol capture an hour old with the next (open_auto_symbol_out_file()), with a system event
 * naming it. When the next does not open, the capture is off, rotation ends and a failure toast says so.
 */
void rotate_symbol_out_file(dsd_opts* opts, dsd_state* state);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_FILE_IO_H_H */
