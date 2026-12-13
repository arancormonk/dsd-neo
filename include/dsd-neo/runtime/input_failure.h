// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_RUNTIME_INPUT_FAILURE_H
#define DSD_NEO_RUNTIME_INPUT_FAILURE_H
#ifdef __cplusplus
extern "C" {
#endif
/** Session input failure facts, retained independently of decoder snapshots.
 * No credentials, key material, paths, or log parsing enter this interface. */
typedef enum {
    DSD_INPUT_FAILURE_NONE = 0,
    DSD_INPUT_FAILURE_REFUSED = 1,
    DSD_INPUT_FAILURE_TIMEOUT = 2,
    DSD_INPUT_FAILURE_RESOLVE = 3,
    DSD_INPUT_FAILURE_NETWORK = 4,
    DSD_INPUT_FAILURE_FILE = 5,
    DSD_INPUT_FAILURE_CONFIGURATION = 6,
    DSD_INPUT_FAILURE_DEVICE = 7
} dsd_input_failure_kind;

typedef struct {
    int kind;
    int native_code;
} dsd_input_failure;

/** The latch's whole record, read in one locked step (dsd_input_failure_get_record()). */
typedef struct {
    int kind;
    int native_code;
    int open_failure;        /**< 1 when a failed open reported it (dsd_input_failure_report_open()) */
    unsigned int generation; /**< the write count when it was read (dsd_input_failure_generation()) */
} dsd_input_failure_record;

/*
 * Which writes the latch accepts (issue #1027). A failure that a failed open reported (an open failure) is the one kind
 * of failure a later successful open takes back: it said only that an input did not open, which is no longer true once
 * one does. Every other failure (a non-open failure: a receiver that ended, a stream or reader that failed, a replay
 * that could not be read, a restore after a refused retune that did not take) ends or fails the run, so it holds until
 * the session's reset (dsd_input_failure_clear()): while the latch holds one, every later report, open report,
 * successful-open clear and restore is refused, the receiver's ending excepted (dsd_input_failure_report_receiver_end()
 * still commits the ending). A refused write changes nothing and does not count.
 */

/** The session's reset: clears the failure, its provenance and the committed receiver ending. Counts as a write. */
void dsd_input_failure_clear(void);
/** A failure that is not an open's (see above), NONE included. Refused while the latch holds a non-open failure. */
void dsd_input_failure_report(dsd_input_failure_kind kind, int code);
/** A failure a failed open reports (a device, server, file or stream that did not open). Refused while the latch holds
 * a non-open failure. */
void dsd_input_failure_report_open(dsd_input_failure_kind kind, int code);
/** An open that succeeded: clears the latch when it holds an open failure, in one locked step, and does nothing to a
 * clear latch or a non-open failure. Every successful device, server or stream open calls it. */
void dsd_input_failure_open_succeeded(void);
/** This run ended because its receiver ended: a USB, Airspy or SoapySDR receiver's reader or stream gave out and the
 * session is ending for it (raised with the exit flag). Publishes the failure (@p kind, @p code, a non-open one) and
 * commits the ending in one locked step, one write; a non-open failure latched before it keeps its kind and code
 * (the write is then refused and does not count), and the ending is committed all the same. Only
 * dsd_input_failure_clear() takes the ending back. */
void dsd_input_failure_report_receiver_end(dsd_input_failure_kind kind, int code);
void dsd_input_failure_get(dsd_input_failure* out);
/** The kind, code, provenance and write count, read together. */
void dsd_input_failure_get_record(dsd_input_failure_record* out);
/** Put @p record (its kind, code and provenance) back, as a rollback does, but only over the write it undoes: when the
 * write count is still @p expected_generation, or, with @p also_over_clear, when the latch reads NONE, and never over a
 * non-open failure. Returns 1 when it wrote, 0 when it was refused; @p out_generation (may be NULL) gets the write count
 * after the call, in the same locked step. */
int dsd_input_failure_restore_if_unchanged(unsigned int expected_generation, const dsd_input_failure_record* record,
                                           int also_over_clear, unsigned int* out_generation);
/** 1 once dsd_input_failure_report_receiver_end() committed this run's ending, else 0. */
int dsd_input_failure_receiver_ended(void);
/** The latch's write count: every write the latch accepts advances it by one under the latch's lock, whether or not the
 * value written differs from the one latched; a refused write and a read do not. It wraps, so compare two reads only
 * for equality: they differ when something wrote the latch in between, which a compare of the values read cannot tell
 * when the write repeats the failure latched. */
unsigned int dsd_input_failure_generation(void);
dsd_input_failure_kind dsd_input_failure_classify_socket(int code);
/** Whether this run got as far as processing its input (issue #1024): set where each mode starts work on it (the live
 * scanner's first pass, the M17 IP decoder's receive loop, an M17 encoder's loop, the first MBE frame played), never
 * by a setup or a frontend start that comes before. A run that ends without it changed nothing its config holds, so
 * the exit autosave writes nothing. Cleared at each run's start with dsd_input_processing_reset(); not by
 * dsd_input_failure_clear(). */
void dsd_input_processing_reset(void);
void dsd_input_processing_note_started(void);
int dsd_input_processing_started(void);
#ifdef __cplusplus
}
#endif
#endif
