// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// LLVM 22/GCC 16 misclassifies these runtime test oracles as compile-time assertions.
// NOLINTBEGIN(cert-dcl03-c,misc-static-assert)
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno,misc-use-internal-linkage)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "console_line_test_support.h"
#include "test_env.h"

typedef struct capture_stderr {
    FILE* file;
    int saved_fd;
    dsd_console_line_state saved_line_state;
} capture_stderr;

/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static int
stderr_to_fd(const void* ctx) {
    return dsd_dup2(*static_cast<const int*>(ctx), dsd_fileno(stderr)) < 0 ? -1 : 0;
}

static void
set_env_flag(const char* name, const char* value) {
    int rc = value != nullptr ? dsd_test_setenv(name, value, 1) : dsd_test_unsetenv(name);
    assert(rc == 0);
}

static capture_stderr
capture_stderr_begin(void) {
    capture_stderr capture;
    capture.file = tmpfile();
    capture.saved_fd = -1;
    capture.saved_line_state = DSD_CONSOLE_LINE_CLOSED;
    assert(capture.file != nullptr);

    capture.saved_fd = dsd_dup(dsd_fileno(stderr));
    assert(capture.saved_fd >= 0);
    int capture_fd = dsd_fileno(capture.file);
    /* The capture file starts on a fresh line; the end hands the terminal back the state it had. */
    int rc = dsd_console_redirect(stderr_to_fd, &capture_fd, DSD_CONSOLE_LINE_CLOSED, &capture.saved_line_state);
    assert(rc == 0);
    return capture;
}

static void
capture_stderr_end(capture_stderr* capture, char* out, size_t out_size) {
    assert(capture != nullptr);
    assert(capture->file != nullptr);
    assert(out != nullptr);
    assert(out_size > 0);
    out[0] = '\0';

    int flush_rc = fflush(stderr);
    assert(flush_rc == 0);
    if (flush_rc != 0) {
        fclose(capture->file);
        capture->file = nullptr;
        return;
    }
    int restore_rc = dsd_console_redirect(stderr_to_fd, &capture->saved_fd, capture->saved_line_state, nullptr);
    if (restore_rc < 0) {
        assert(restore_rc >= 0);
        fclose(capture->file);
        capture->file = nullptr;
        return;
    }
    int close_rc = dsd_close(capture->saved_fd);
    assert(close_rc == 0);
    if (close_rc != 0) {
        fclose(capture->file);
        capture->file = nullptr;
        return;
    }
    capture->saved_fd = -1;

    int seek_rc = fseek(capture->file, 0, SEEK_SET);
    assert(seek_rc == 0);
    if (seek_rc != 0) {
        out[0] = '\0';
        fclose(capture->file);
        capture->file = nullptr;
        return;
    }
    clearerr(capture->file);
    size_t nread = fread(out, 1, out_size - 1, capture->file);
    assert(ferror(capture->file) == 0);
    if (ferror(capture->file) != 0) {
        out[0] = '\0';
    } else {
        out[nread] = '\0';
    }
    fclose(capture->file);
    capture->file = nullptr;
}

static void
test_log_write_formats_and_preserves_utf8_when_supported(void) {
    char out[128];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_write(LOG_LEVEL_WARN, "Temp %s %d\n", "\xC2\xB0", 7);
    capture_stderr_end(&capture, out, sizeof(out));

    assert(strcmp(out, "Temp \xC2\xB0 7\n") == 0);
}

static void
test_log_write_applies_ascii_fallback_when_unicode_disabled(void) {
    char out[128];
    set_env_flag("DSD_FORCE_ASCII", "1");
    set_env_flag("DSD_FORCE_UTF8", nullptr);

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_write(LOG_LEVEL_INFO, "Glyphs %s %d\n", "\xC2\xB0 \xE2\x80\x93 \xE2\x98\x83", 3);
    capture_stderr_end(&capture, out, sizeof(out));

    assert(strcmp(out, "Glyphs  deg - ? 3\n") == 0);
}

/* Must run before anything else resolves the sink: the environment default is
   latched exactly once per process. */
static void
test_log_sink_resolves_from_environment_once(void) {
    set_env_flag("DSD_NEO_LOG_SINK", "platform");
    assert(dsd_neo_log_get_sink() == DSD_NEO_LOG_SINK_PLATFORM);

    /* Already resolved: a later environment change must not take effect. */
    set_env_flag("DSD_NEO_LOG_SINK", "stderr");
    assert(dsd_neo_log_get_sink() == DSD_NEO_LOG_SINK_PLATFORM);

    set_env_flag("DSD_NEO_LOG_SINK", nullptr);
}

static void
test_log_sink_setter_round_trips(void) {
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);
    assert(dsd_neo_log_get_sink() == DSD_NEO_LOG_SINK_STDERR);

    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_PLATFORM);
    assert(dsd_neo_log_get_sink() == DSD_NEO_LOG_SINK_PLATFORM);

    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);
    assert(dsd_neo_log_get_sink() == DSD_NEO_LOG_SINK_STDERR);
}

#ifndef __ANDROID__
static void
test_platform_sink_falls_back_to_stderr_off_android(void) {
    char out[128];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_PLATFORM);

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_write(LOG_LEVEL_ERROR, "Fallback %d\n", 5);
    capture_stderr_end(&capture, out, sizeof(out));

    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);
    assert(strcmp(out, "Fallback 5\n") == 0);
}
#endif

static void
test_log_write_ignores_null_format(void) {
    char out[16];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_write(LOG_LEVEL_ERROR, nullptr);
    capture_stderr_end(&capture, out, sizeof(out));

    assert(out[0] == '\0');
}

/* #832: a parser's reason, kept for the caller that ran it: this thread's first error only, still logged. */
static void
test_log_capture_keeps_this_threads_first_error(void) {
    char reason[32] = "stale";
    char logged[256];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_capture_error(reason, sizeof(reason));
    assert(reason[0] == '\0');
    dsd_neo_log_write(LOG_LEVEL_WARN, "a warning\n");
    std::thread other([] { dsd_neo_log_write(LOG_LEVEL_ERROR, "another thread\n"); });
    other.join();
    assert(reason[0] == '\0');
    dsd_neo_log_write(LOG_LEVEL_ERROR, "row %d: a reason far longer than the buffer\n", 3);
    dsd_neo_log_write(LOG_LEVEL_ERROR, "a later error\n");
    dsd_neo_log_capture_error(nullptr, 0);
    dsd_neo_log_write(LOG_LEVEL_ERROR, "after the capture\n");
    capture_stderr_end(&capture, logged, sizeof(logged));

    assert(std::strcmp(reason, "row 3: a reason far longer than") == 0);
    assert(std::strstr(logged, "row 3: a reason") != nullptr && std::strstr(logged, "a later error") != nullptr
           && std::strstr(logged, "after the capture") != nullptr);
}

/* #832 gate r3: the captured reason is the message as formatted, in UTF-8, even when the terminal output falls back to
   ASCII: a caller matches the paths it names. */
static void
test_log_capture_keeps_utf8_under_ascii_fallback(void) {
    char reason[64] = "stale";
    char logged[128];
    set_env_flag("DSD_FORCE_ASCII", "1");
    set_env_flag("DSD_FORCE_UTF8", nullptr);

    capture_stderr capture = capture_stderr_begin();
    dsd_neo_log_capture_error(reason, sizeof(reason));
    dsd_neo_log_write(LOG_LEVEL_ERROR, "file '%s' row %d: bad\n", "/data/caf\xC3\xA9/document", 2);
    dsd_neo_log_capture_error(nullptr, 0);
    capture_stderr_end(&capture, logged, sizeof(logged));

    assert(std::strcmp(reason, "file '/data/caf\xC3\xA9/document' row 2: bad\n") == 0);
    assert(std::strcmp(logged, "file '/data/caf?/document' row 2: bad\n") == 0);
}

/* ---- The stderr line state (console_line.h) ---- */

/* Every write the console makes while installed: the separator and the message arrive as separate entries. */
struct writer_record {
    std::mutex lock;
    std::vector<std::string> writes;
    /* Accepted byte count per write index (missing: everything). */
    std::vector<long> accept;
    /* A write whose text equals this blocks until released (the two-thread row). */
    std::string hold_text;
    bool held = false;
    bool released = false;
    std::condition_variable changed;
};

static size_t
record_write(const char* bytes, size_t len, void* ctx) {
    auto* rec = static_cast<writer_record*>(ctx);
    std::unique_lock<std::mutex> guard(rec->lock);
    const size_t index = rec->writes.size();
    rec->writes.emplace_back(bytes, len);
    if (!rec->hold_text.empty() && rec->writes.back() == rec->hold_text) {
        rec->held = true;
        rec->changed.notify_all();
        rec->changed.wait(guard, [rec] { return rec->released; });
    }
    if (index < rec->accept.size() && rec->accept[index] >= 0) {
        return static_cast<size_t>(rec->accept[index]);
    }
    return len;
}

static std::string
joined(writer_record* rec) {
    std::lock_guard<std::mutex> guard(rec->lock);
    std::string all;
    for (const auto& w : rec->writes) {
        all += w;
    }
    return all;
}

static void
console_seam_begin(writer_record* rec, dsd_console_line_state seed) {
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);
    dsd_console_test_set_writer(record_write, rec);
    dsd_console_test_set_state(seed);
}

static void
console_seam_end(void) {
    dsd_console_test_set_writer(nullptr, nullptr);
    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
}

/* #1037: a diagnostic never starts on the end of a half-printed line; a continuation does on purpose. */
static void
test_diagnostic_starts_a_line_and_continuation_joins(void) {
    char out[256];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);

    capture_stderr capture = capture_stderr_begin();
    DSD_FPRINTF(stderr, " AMBE 0000 err = [0] [0] ");
    LOG_ERROR("Error: could not open %s\n", "missing.amb");
    DSD_FPRINTF(stderr, "Sync: +DMR  ");
    LOG_INFO("NOTICE: \nClosing MBE out file 1.\n");
    DSD_FPRINTF(stderr, "M17 LSF:");
    LOG_INFO_CONT(" Voice (3200bps)");
    LOG_INFO_CONT(" RS: %02X", 0x1F);
    LOG_INFO("\n");
    DSD_DIAG_FPRINTF(stderr, "NOTICE: Retune ignored.\n");
    DSD_FPRINTF(stderr, " 853.1 MHz");
    DSD_DIAG_FPRINTF(stderr, "NOTICE: Retune ignored.\n");
    capture_stderr_end(&capture, out, sizeof(out));

    assert(std::strcmp(out, " AMBE 0000 err = [0] [0] \nError: could not open missing.amb\n"
                            "Sync: +DMR  \nNOTICE: \nClosing MBE out file 1.\n"
                            "M17 LSF: Voice (3200bps) RS: 1F\n"
                            "NOTICE: Retune ignored.\n"
                            " 853.1 MHz\nNOTICE: Retune ignored.\n")
           == 0);
}

/* A prefix is a lead-in the next message continues (-F's colour fragments, "Hashed "): no separator after it. */
static void
test_prefix_is_continued_by_the_next_message(void) {
    char out[256];
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", "1");

    capture_stderr capture = capture_stderr_begin();
    LOG_INFO_PREFIX("NOTICE: %s", "\x1b[33m");
    LOG_INFO("NOTICE: Relax P25 Phase 2 MAC_SIGNAL CRC Checksum Pass/Fail\n");
    LOG_INFO_PREFIX("NOTICE: %s", "\x1b[0m");
    LOG_INFO("NOTICE: MBE/PDU payload logging enabled\n");
    LOG_INFO_PREFIX("NOTICE: %s", "");
    LOG_INFO("NOTICE: colours off\n");
    LOG_INFO_PREFIX("Hashed ");
    LOG_INFO_PREFIX("Hashed ");
    LOG_INFO("Key [%s] loaded: %s", "065536", "*****");
    LOG_INFO("\n");
    DSD_FPRINTF(stderr, "open");
    LOG_INFO_PREFIX("Hashed "); /* written as it is, like a continuation */
    LOG_INFO("Key [001]\n");
    capture_stderr_end(&capture, out, sizeof(out));

    assert(std::strcmp(out, "NOTICE: \x1b[33mNOTICE: Relax P25 Phase 2 MAC_SIGNAL CRC Checksum Pass/Fail\n"
                            "NOTICE: \x1b[0mNOTICE: MBE/PDU payload logging enabled\n"
                            "NOTICE: NOTICE: colours off\n"
                            "Hashed Hashed Key [065536] loaded: *****\n"
                            "openHashed Key [001]\n")
           == 0);
}

/* A prefix made only of colour sequences leaves the line as it found it: an open line stays open, so the diagnostic
   after it still starts a line of its own (the newline after the colour). */
static void
test_colour_only_prefix_keeps_an_open_line(void) {
    writer_record rec;
    console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
    DSD_FPRINTF(stderr, "open");
    LOG_INFO_PREFIX("%s", "\x1b[33m");
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
    LOG_ERROR("error\n");
    assert(joined(&rec) == "open\x1b[33m\nerror\n");
    /* from a closed line the colour-only prefix leaves it closed */
    LOG_INFO_PREFIX("%s", "\x1b[0m");
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
    console_seam_end();
}

/* Plain prints of each length around the stack buffer (1023, 1024, 1025, 2048) end in the state their last byte
   says, whatever the state they started from, and return their length. */
static void
test_print_lengths_around_the_stack_buffer(void) {
    static const size_t kLengths[] = {1023U, 1024U, 1025U, 2048U};
    for (size_t li = 0; li < sizeof kLengths / sizeof kLengths[0]; li++) {
        const size_t len = kLengths[li];
        const std::string body(len - 1U, 'x');
        for (int seed = 0; seed < 2; seed++) {
            const dsd_console_line_state start = seed == 0 ? DSD_CONSOLE_LINE_OPEN : DSD_CONSOLE_LINE_CLOSED;

            struct row {
                int ends_in_newline;
                int kind;
            };

            static const row kRows[] = {{1, 0}, {1, 1}, {0, 2}, {1, 3}};
            for (const row& r : kRows) {
                writer_record rec;
                console_seam_begin(&rec, start);
                int rc = -2;
                std::string expected;
                switch (r.kind) {
                    case 0: /* ends in LF through %s */
                        expected = body + "\n";
                        rc = DSD_FPRINTF(stderr, "%s", expected.c_str());
                        break;
                    case 1: /* ends in LF through %c */
                        expected = body + "\n";
                        rc = DSD_FPRINTF(stderr, "%s%c", body.c_str(), '\n');
                        break;
                    case 2: /* ends in another byte */
                        expected = body + "y";
                        rc = DSD_FPRINTF(stderr, "%s%c", body.c_str(), 'y');
                        break;
                    default: /* the last conversion is empty */
                        expected = body + "\n";
                        rc = DSD_FPRINTF(stderr, "%s%s", expected.c_str(), "");
                        break;
                }
                assert(rc == static_cast<int>(len));
                assert(dsd_console_test_state()
                       == (r.ends_in_newline ? DSD_CONSOLE_LINE_CLOSED : DSD_CONSOLE_LINE_OPEN));
                LOG_ERROR("next\n");
                const std::string all = joined(&rec);
                assert(all == expected + (r.ends_in_newline ? "" : "\n") + "next\n");
                console_seam_end();
            }
        }
    }
}

/* Each row of the counted write: what was attempted, the state left and the result. */
static void
test_counted_write_rows(void) {
    {
        /* zero-length output: nothing written, no separator, state kept */
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        assert(DSD_DIAG_FPRINTF(stderr, "%s", "") == 0);
        assert(rec.writes.empty());
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
    {
        /* the separator fails: the line stays open and the message is not attempted */
        writer_record rec;
        rec.accept = {0};
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        assert(DSD_DIAG_FPRINTF(stderr, "abc\n") == -1);
        assert(rec.writes.size() == 1U && rec.writes[0] == "\n");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
    {
        /* the separator is written and the message fails: the line is closed */
        writer_record rec;
        rec.accept = {-1, 0};
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        assert(DSD_DIAG_FPRINTF(stderr, "abc") == -1);
        assert(rec.writes.size() == 2U && rec.writes[0] == "\n" && rec.writes[1] == "abc");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
        console_seam_end();
    }
    {
        /* part of the message accepted: the state comes from those bytes */
        writer_record rec;
        rec.accept = {3};
        console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
        assert(DSD_DIAG_FPRINTF(stderr, "abc\n") == -1);
        assert(rec.writes.size() == 1U && rec.writes[0] == "abc\n");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
    {
        /* everything accepted: the length without the separator */
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        assert(DSD_DIAG_FPRINTF(stderr, "abc\n") == 4);
        assert(rec.writes.size() == 2U && rec.writes[0] == "\n" && rec.writes[1] == "abc\n");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
        console_seam_end();
    }
    {
        /* a print of 1 KiB or more whose allocation fails is dropped whole, the state kept */
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        dsd_console_test_fail_allocation(1);
        const std::string body(2048U, 'z');
        assert(DSD_DIAG_FPRINTF(stderr, "%s\n", body.c_str()) == -1);
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        assert(DSD_FPRINTF(stderr, "%s\n", body.c_str()) == -1);
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        assert(DSD_FPRINTF(stderr, "%s", body.c_str()) == -1);
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        assert(DSD_FPRINTF(stderr, "short\n") == 6); /* the stack buffer needs no allocation */
        dsd_console_test_fail_allocation(0);
        assert(rec.writes.size() == 1U && rec.writes[0] == "short\n");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
        console_seam_end();
    }
    {
        /* another stream gets the bytes as they are and leaves stderr's state alone */
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_OPEN);
        FILE* other = tmpfile();
        assert(other != nullptr);
        assert(DSD_DIAG_FPRINTF(other, "abc") == 3);
        assert(DSD_FPRINTF(other, "\n") == 1);
        char text[8] = {0};
        const int seek_rc = fseek(other, 0L, SEEK_SET);
        assert(seek_rc == 0);
        assert(fread(text, 1U, sizeof text - 1U, other) == 4U);
        (void)fclose(other);
        assert(std::strcmp(text, "abc\n") == 0);
        assert(rec.writes.empty());
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
}

/* An empty diagnostic writes nothing and does not count as the line start: the next real one still starts a line. */
static void
test_empty_diagnostic_keeps_the_line_open(void) {
    writer_record rec;
    console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
    DSD_FPRINTF(stderr, "half");
    LOG_INFO("%s", "");
    LOG_ERROR("real\n");
    assert(joined(&rec) == "half\nreal\n");
    console_seam_end();
}

/* Colour sequences alone change nothing; a trailing run of them is skipped when the end of a write is read, and a
   leading run when the start of a diagnostic is. */
static void
test_colour_sequences_do_not_count(void) {
    for (int seed = 0; seed < 2; seed++) {
        const dsd_console_line_state start = seed == 0 ? DSD_CONSOLE_LINE_OPEN : DSD_CONSOLE_LINE_CLOSED;
        writer_record rec;
        console_seam_begin(&rec, start);
        DSD_FPRINTF(stderr, "%s", "\x1b[0m");
        assert(dsd_console_test_state() == start);
        DSD_FPRINTF(stderr, "%s%s", "\x1b[31m", "\x1b[1;33m");
        assert(dsd_console_test_state() == start);
        console_seam_end();
    }
    {
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
        DSD_FPRINTF(stderr, "%s", "\x1b[31m*** SYNC ERROR\n");
        DSD_FPRINTF(stderr, "%s", "\x1b[0m");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
        LOG_ERROR("after\n"); /* the reset opened nothing */
        DSD_FPRINTF(stderr, "%s", "text\x1b[0m");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        LOG_ERROR("%s", "\x1b[31m\nstarts its own line\n"); /* colour, then a newline: no separator */
        DSD_FPRINTF(stderr, "open");
        LOG_ERROR("%s", "\x1b[31m"); /* a diagnostic that is only a colour still starts the line */
        DSD_FPRINTF(stderr, "*** SYNC ERROR\n");
        assert(joined(&rec)
               == "\x1b[31m*** SYNC ERROR\n\x1b[0mafter\ntext\x1b[0m\x1b[31m\nstarts its own line\nopen\n\x1b[31m*** "
                  "SYNC ERROR\n");
        /* an incomplete sequence is text */
        DSD_FPRINTF(stderr, "%s", "\x1b[31");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
}

/* The logger writes the message up to its first NUL (as fputs() did), and a message cut at the logger's 4096-byte
   buffer, which loses its newline, leaves the line open. */
static void
test_logger_truncation_and_embedded_nul(void) {
    {
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
        const std::string body(5000U, 'q');
        LOG_INFO("%s\n", body.c_str());
        LOG_ERROR("next\n");
        assert(joined(&rec) == std::string(4095U, 'q') + "\nnext\n");
        console_seam_end();
    }
    {
        writer_record rec;
        console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);
        LOG_INFO("ab%cde\n", '\0');
        assert(joined(&rec) == "ab");
        assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
        console_seam_end();
    }
}

/* Each capture starts CLOSED and hands back the state it found, so captures in a row do not see each other's ends. */
static void
test_captures_in_a_row_keep_their_own_state(void) {
    char out[64];
    dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);
    capture_stderr first = capture_stderr_begin();
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
    LOG_ERROR("one\n");
    DSD_FPRINTF(stderr, "left open");
    capture_stderr_end(&first, out, sizeof(out));
    assert(std::strcmp(out, "one\nleft open") == 0);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);

    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
    capture_stderr second = capture_stderr_begin();
    LOG_ERROR("two\n");
    capture_stderr_end(&second, out, sizeof(out));
    assert(std::strcmp(out, "two\n") == 0);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
}

static int g_failing_change_calls = 0;

static int
failing_change(const void* ctx) {
    (void)ctx;
    ++g_failing_change_calls;
    return -1;
}

/* A redirection whose descriptor change fails leaves the state as it was. */
static void
test_failed_redirect_keeps_the_state(void) {
    dsd_console_line_state saved = DSD_CONSOLE_LINE_PREFIX;
    dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);
    assert(dsd_console_redirect(failing_change, nullptr, DSD_CONSOLE_LINE_CLOSED, &saved) == -1);
    assert(g_failing_change_calls == 1);
    assert(saved == DSD_CONSOLE_LINE_PREFIX);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
    assert(dsd_console_redirect(nullptr, nullptr, DSD_CONSOLE_LINE_CLOSED, &saved) == -1);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
}

/* Two threads: A is held inside a write the stream accepted; B's diagnostic waits for it, then starts a line. */
static void
test_diagnostic_from_another_thread_waits_and_starts_a_line(void) {
    writer_record rec;
    rec.hold_text = "A: half";
    console_seam_begin(&rec, DSD_CONSOLE_LINE_CLOSED);

    std::thread a([] { DSD_FPRINTF(stderr, "A: half"); });
    {
        std::unique_lock<std::mutex> guard(rec.lock);
        rec.changed.wait(guard, [&rec] { return rec.held; });
    }
    std::thread b([] { LOG_ERROR("B: diagnostic\n"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
        std::lock_guard<std::mutex> guard(rec.lock);
        assert(rec.writes.size() == 1U); /* B waits on the console lock */
        rec.released = true;
    }
    rec.changed.notify_all();
    a.join();
    b.join();
    assert(joined(&rec) == "A: half\nB: diagnostic\n");
    console_seam_end();
}

int
main(void) {
    test_log_sink_resolves_from_environment_once();
    test_log_sink_setter_round_trips();
#ifndef __ANDROID__
    test_platform_sink_falls_back_to_stderr_off_android();
#endif
    test_log_write_formats_and_preserves_utf8_when_supported();
    test_log_write_applies_ascii_fallback_when_unicode_disabled();
    test_log_write_ignores_null_format();
    test_log_capture_keeps_this_threads_first_error();
    test_log_capture_keeps_utf8_under_ascii_fallback();
    test_diagnostic_starts_a_line_and_continuation_joins();
    test_prefix_is_continued_by_the_next_message();
    test_colour_only_prefix_keeps_an_open_line();
    test_print_lengths_around_the_stack_buffer();
    test_counted_write_rows();
    test_empty_diagnostic_keeps_the_line_open();
    test_colour_sequences_do_not_count();
    test_logger_truncation_and_embedded_nul();
    test_captures_in_a_row_keep_their_own_state();
    test_failed_redirect_keeps_the_state();
    test_diagnostic_from_another_thread_waits_and_starts_a_line();
    set_env_flag("DSD_FORCE_ASCII", nullptr);
    set_env_flag("DSD_FORCE_UTF8", nullptr);

    std::puts("RUNTIME_LOG: OK");
    return 0;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno,misc-use-internal-linkage)
// NOLINTEND(cert-dcl03-c,misc-static-assert)
