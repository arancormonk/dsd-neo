// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Line state of the process's stderr, so a diagnostic starts a line of its own.
 *
 * Every write the project makes to `stderr` through DSD_FPRINTF(), DSD_DIAG_FPRINTF(), the LOG_* macros and
 * dsd_unicode_fput_scalar() comes here. One process-wide state, under stderr's own stdio lock, remembers whether the
 * bytes accepted so far end a line (CLOSED), leave it open (OPEN), or leave a lead-in that the next output continues on
 * purpose (PREFIX). Three kinds of output use it:
 *
 * - a **diagnostic** (every LOG_* call, DSD_DIAG_FPRINTF()) on an OPEN line whose first byte, after any leading
 *   colour sequences, is not a newline gets one `\n` written before it;
 * - a **continuation** (LOG_*_CONT, every plain DSD_FPRINTF()) is written as it is;
 * - a **prefix** (LOG_*_PREFIX) is written as it is, and a line it leaves open is PREFIX, so the diagnostic that
 *   follows continues it.
 *
 * After a write the state comes from the bytes the stream accepted: a last byte `\n` closes the line, anything else
 * opens it. Complete ANSI colour sequences (`ESC [ digits/semicolons m`) do not count: a write made only of them
 * leaves the state as it was, and a trailing run of them is skipped when the end of a write is read.
 *
 * The guarantee covers bytes written through these functions to the `stderr` FILE*. Writes that bypass them (third
 * party libraries, another FILE* on descriptor 2, a raw write()) are outside it; docs/code_map.md lists the limits.
 */

#ifndef DSD_NEO_PLATFORM_CONSOLE_LINE_H
#define DSD_NEO_PLATFORM_CONSOLE_LINE_H

#include <stdarg.h>
#include <stddef.h>

#if defined(__GNUC__) || defined(__clang__)
#define DSD_CONSOLE_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(printf, fmt_index, first_arg)))
#else
#define DSD_CONSOLE_PRINTF_FORMAT(fmt_index, first_arg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief How a write relates to the line it lands on. */
typedef enum {
    DSD_CONSOLE_CONTINUATION = 0, /**< Written as it is. */
    DSD_CONSOLE_DIAGNOSTIC = 1,   /**< Starts a line: one `\n` first when the line is OPEN. */
    DSD_CONSOLE_PREFIX = 2        /**< Written as it is; an open line it leaves is continued by the next output. */
} dsd_console_kind;

/** @brief Where the bytes accepted so far leave the current stderr line. */
typedef enum {
    DSD_CONSOLE_LINE_CLOSED = 0, /**< The last byte was a newline (or nothing was written yet). */
    DSD_CONSOLE_LINE_OPEN = 1,   /**< The line holds text a diagnostic must not run into. */
    DSD_CONSOLE_LINE_PREFIX = 2  /**< The line holds a lead-in the next output continues. */
} dsd_console_line_state;

/**
 * @brief Format and write to stderr as @p kind.
 *
 * Formats first (a stack buffer below 1 KiB, else one allocation of the exact size), then under the console lock
 * writes the separator a diagnostic needs and the message, each with one fwrite(), and sets the state from the bytes
 * accepted. Nothing is written when formatting or the allocation fails, and the state is kept.
 *
 * @return the formatted length (the separator not counted) when every byte was accepted, 0 for empty output, -1
 *         otherwise.
 */
int dsd_console_vfprintf(dsd_console_kind kind, const char* fmt, va_list ap) DSD_CONSOLE_PRINTF_FORMAT(2, 0);

/**
 * @brief Write @p len bytes to stderr as @p kind (bytes already formatted).
 *
 * The same lock, separator and state rules as dsd_console_vfprintf(). @p len above INT_MAX is refused (-1, nothing
 * written).
 *
 * @return @p len when every byte was accepted, 0 for @p len 0, -1 otherwise.
 */
int dsd_console_write(dsd_console_kind kind, const char* bytes, size_t len);

/**
 * @brief dsd_console_write() for the logger's messages, which a tap (dsd_console_set_tap()) does not see: they have
 * one of their own, with their level (dsd_neo_log_set_tap()).
 */
int dsd_console_write_log(dsd_console_kind kind, const char* bytes, size_t len);

/**
 * @brief Receives what is written to stderr through these functions, but the logger's messages.
 *
 * Called under the console lock with each write as it is made, whether or not stderr takes it (a window program on
 * Windows has none), so the text comes in order and whole. A diagnostic that starts a line of its own, the logger's
 * included, ends the tapped line first with a "\n". The tap must be quick, must not print through these functions and
 * must take no lock that a thread can hold while it prints.
 */
typedef void (*dsd_console_tap_fn)(const char* bytes, size_t len, void* ctx);

/** @brief Set the one tap, or none with NULL. Once this returns, the tap before is not called again. */
void dsd_console_set_tap(dsd_console_tap_fn fn, void* ctx);

/**
 * @brief Change where stderr goes, and the line state with it, as one step.
 *
 * Under the console lock: flushes stderr, calls @p change (which does the caller's descriptor work, a dup2() for
 * example, and returns 0 on success), and only when it succeeds stores the old state in @p saved_state (when not NULL)
 * and makes @p new_state current. A failing @p change leaves the state as it was and its result is returned. Other
 * threads printing to stderr wait for the whole transition. To undo a redirection call again with the saved state.
 * @p change must not print to stderr through these functions.
 *
 * @return the result of @p change, or -1 when @p change is NULL.
 */
int dsd_console_redirect(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state new_state,
                         dsd_console_line_state* saved_state);

/** The most error messages kept while stderr is hidden (dsd_console_hide()), and the most bytes they take together. */
#define DSD_CONSOLE_HELD_ERRORS_MAX      32U
#define DSD_CONSOLE_HELD_ERROR_BYTES_MAX 8192U

/**
 * @brief dsd_console_write() for an error message: while stderr is hidden (dsd_console_hide()), a copy is kept for
 * dsd_console_write_kept() as well.
 *
 * Whether to keep it is decided under the console lock with the write, so an error is either written where stderr
 * went before a hide or show, or kept and written after it: never lost to the hidden stream, never shown twice. The
 * first ::DSD_CONSOLE_HELD_ERRORS_MAX messages that fit in ::DSD_CONSOLE_HELD_ERROR_BYTES_MAX are kept as written;
 * later ones are only counted.
 *
 * @return as dsd_console_write().
 */
int dsd_console_write_error(dsd_console_kind kind, const char* bytes, size_t len);

/**
 * @brief dsd_console_redirect() to a place the user does not see (the terminal UI points stderr at the null device),
 * with the new state CLOSED: when @p change succeeds, keeping the errors written from then on starts in the same step.
 * A second hide keeps what is kept. A failing @p change changes nothing (stderr still reaches the user).
 *
 * @return the result of @p change, or -1 when @p change is NULL.
 */
int dsd_console_hide(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state* saved_state);

/**
 * @brief Undo dsd_console_hide(): dsd_console_redirect() back with @p state and, when @p change succeeds, stop keeping
 * in the same step. Errors written from then on reach stderr at once and are not kept; what was kept stays kept for
 * dsd_console_write_kept(), so a caller can give stderr back before a step that needs it (curses restores the
 * terminal's modes through it at endwin() when stdout is redirected) and write the kept errors after another (the
 * same endwin() leaving the alternate screen, which takes what was written to it along). A failing @p change keeps
 * stderr hidden and the errors kept, for a later show.
 *
 * @return the result of @p change, or -1 when @p change is NULL.
 */
int dsd_console_show(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state state);

/**
 * @brief Write what was kept while stderr was hidden, once: @p header (when not NULL and anything was kept), each
 * message as it was written and with its line kind, then how many were not kept. Nothing while stderr is still hidden
 * (a show that failed).
 */
void dsd_console_write_kept(const char* header);

/**
 * @brief Note that something outside the project's writers ended the stderr line.
 *
 * For a terminal that echoed the newline of an answer typed at a prompt: the screen line is closed, though no byte
 * the project wrote says so.
 */
void dsd_console_note_line_closed(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_PLATFORM_CONSOLE_LINE_H */
