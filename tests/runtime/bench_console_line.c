// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Opt-in micro-benchmark of a print to stderr (issue #1037, console line starts).
 *
 * Times DSD_FPRINTF(stderr, ...) and LOG_INFO() into a sink that stands in for stderr: short -Z payload fragments
 * (13 a raw IMBE record, 8 an AMBE one), whole short lines, logger diagnostics, 1023-, 1024- and 2048-byte prints
 * (either side of the 1 KiB stack buffer), and four threads printing fragments at once. It uses only those two
 * macros, so the same source builds on a tree with and without the stderr line state, and one run on each compares
 * them. Build and run it as docs/dsp-benchmarking.md does the others:
 *   cmake --preset perf-bench
 *   cmake --build --preset perf-bench --target dsd-neo_bench_console_line
 *   build/perf-bench/tests/dsd-neo_bench_console_line [--sink PATH] [--prints N] [--repeat N]
 * The sink is the null device unless --sink names a file, which is truncated first (opened in binary mode, so a newline
 * is one byte on Windows too); with a file the bytes it holds after each case (its 64-bit size, dsd_fstat()) are checked
 * against what the prints returned. A print that fails, a failed flush, an error on the stream or a byte count that does
 * not match makes the run exit 1. One line per case: the median over the repeats of the CPU time per print (process
 * CPU, all threads: clock() on POSIX, GetProcessTimes() on Windows), the elapsed time per print, and the throughput.
 */

#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#define BENCH_REPEAT_MAX 32
#define BENCH_THREADS    4
#define BENCH_PRINTS_MAX 100000000L

typedef enum { CASE_FRAGMENT, CASE_LINE, CASE_LOG, CASE_1023, CASE_1024, CASE_2048, CASE_THREADS } bench_kind;

static const char* const k_case_names[] = {"-Z fragment",         "short line",      "LOG_INFO line",
                                           "1023-byte print",     "1024-byte print", "2048-byte print",
                                           "4 threads, fragments"};

static char g_big[2049];
static long g_prints = 200000L;

static long long
print_one(bench_kind kind, long i) {
    switch (kind) {
        case CASE_FRAGMENT: return DSD_FPRINTF(stderr, " AMBE %014llX err = [%X] [%X] ", (unsigned long long)i, 0U, 0U);
        case CASE_LINE: return DSD_FPRINTF(stderr, "Sync: +DMR  [slot1]  slot2  | VLC %ld\n", i);
        case CASE_LOG: LOG_INFO("NOTICE: Closing MBE out file %ld.\n", i); return -2;
        case CASE_1023: return DSD_FPRINTF(stderr, "%.1022s\n", g_big);
        case CASE_1024: return DSD_FPRINTF(stderr, "%.1023s\n", g_big);
        case CASE_2048: return DSD_FPRINTF(stderr, "%.2047s\n", g_big);
        default: return 0;
    }
}

typedef struct {
    long count;
    long long bytes;
    long failed; /* prints that returned an error */
} bench_worker;

static DSD_THREAD_RETURN_TYPE
fragment_worker(void* arg) {
    bench_worker* w = (bench_worker*)arg;
    for (long i = 0; i < w->count; i++) {
        const long long n = print_one(CASE_FRAGMENT, i);
        if (n < 0) {
            w->failed++;
        } else {
            w->bytes += n;
        }
    }
    DSD_THREAD_RETURN;
}

/* Process CPU time in ns (all threads), or -1 where it cannot be read. */
static double
process_cpu_ns(void) {
#if defined(_WIN32)
    FILETIME created;
    FILETIME exited;
    FILETIME kernel;
    FILETIME user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return -1.0;
    }
    const unsigned long long k = ((unsigned long long)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    const unsigned long long u = ((unsigned long long)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (double)(k + u) * 100.0; /* 100 ns units */
#else
    const clock_t now = clock();
    return now == (clock_t)-1 ? -1.0 : (double)now * 1e9 / (double)CLOCKS_PER_SEC;
#endif
}

/* One run of a case: CPU and elapsed ns, and the bytes the prints returned (-1 when the logger hides them). Returns 0,
   or -1 when a print, the flush or the stream reported an error. */
static int
run_case(bench_kind kind, long prints, double* cpu_ns, double* wall_ns, long long* bytes) {
    clearerr(stderr);
    const double cpu0 = process_cpu_ns();
    const uint64_t t0 = dsd_realtime_mono_ns();
    long long total = 0;
    long failed = 0;
    if (kind == CASE_THREADS) {
        dsd_thread_t threads[BENCH_THREADS];
        bench_worker workers[BENCH_THREADS];
        for (int t = 0; t < BENCH_THREADS; t++) {
            workers[t].count = prints / BENCH_THREADS;
            workers[t].bytes = 0;
            workers[t].failed = 0;
            if (dsd_thread_create(&threads[t], fragment_worker, &workers[t]) != 0) {
                DSD_FPRINTF(stdout, "thread start failed\n");
                exit(1);
            }
        }
        for (int t = 0; t < BENCH_THREADS; t++) {
            (void)dsd_thread_join(threads[t]);
            total += workers[t].bytes;
            failed += workers[t].failed;
        }
    } else {
        for (long i = 0; i < prints; i++) {
            const long long n = print_one(kind, i);
            if (n == -2) {
                total = -1;
            } else if (n < 0) {
                failed++;
            } else if (total >= 0) {
                total += n;
            }
        }
    }
    const int flushed = fflush(stderr) == 0;
    const int stream_ok = ferror(stderr) == 0;
    const uint64_t t1 = dsd_realtime_mono_ns();
    const double cpu1 = process_cpu_ns();
    *cpu_ns = cpu0 < 0.0 || cpu1 < 0.0 ? -1.0 : (cpu1 - cpu0) / (double)prints;
    *wall_ns = (double)(t1 - t0) / (double)prints;
    *bytes = total;
    return failed == 0 && flushed && stream_ok ? 0 : -1;
}

static int
cmp_double(const void* a, const void* b) {
    const double x = *(const double*)a;
    const double y = *(const double*)b;
    return (x > y) - (x < y);
}

/* The size of the file stderr now writes, in bytes, or -1 when it cannot be read. */
static long long
sink_size(void) {
    dsd_stat_t st;
    DSD_MEMSET(&st, 0, sizeof st);
    if (dsd_fstat(dsd_fileno(stderr), &st) != 0) {
        return -1;
    }
    return (long long)st.st_size;
}

static int
usage(const char* self) {
    DSD_FPRINTF(stdout, "usage: %s [--sink PATH] [--prints N (%d..%ld)] [--repeat N (1..%d)]\n", self, BENCH_THREADS,
                BENCH_PRINTS_MAX, BENCH_REPEAT_MAX);
    return 2;
}

int
main(int argc, char** argv) {
    const char* sink_path = NULL;
    int repeat = 7;
    if (argc % 2 == 0) {
        return usage(argv[0]);
    }
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--sink") == 0) {
            sink_path = argv[i + 1];
        } else if (strcmp(argv[i], "--prints") == 0) {
            if (dsd_parse_long_strict(argv[i + 1], 10, BENCH_THREADS, BENCH_PRINTS_MAX, &g_prints) != 0) {
                return usage(argv[0]);
            }
        } else if (strcmp(argv[i], "--repeat") == 0) {
            if (dsd_parse_int_strict(argv[i + 1], 10, 1, BENCH_REPEAT_MAX, &repeat) != 0) {
                return usage(argv[0]);
            }
        } else {
            return usage(argv[0]);
        }
    }
    g_prints -= g_prints % BENCH_THREADS;
    for (size_t i = 0; i + 1 < sizeof g_big; i++) {
        g_big[i] = (char)('a' + (char)(i % 26U));
    }
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_STDERR);

    FILE* sink = dsd_fopen_private(sink_path != NULL ? sink_path : dsd_null_device(), "wb");
    if (sink == NULL || dsd_dup2(dsd_fileno(sink), dsd_fileno(stderr)) < 0) {
        DSD_FPRINTF(stdout, "cannot open the sink\n");
        if (sink != NULL) {
            (void)fclose(sink);
        }
        return 1;
    }
    (void)fclose(sink);

    DSD_FPRINTF(stdout, "sink %s, %ld prints, %d repeats (median)\n", sink_path ? sink_path : "null device", g_prints,
                repeat);
    int failed = 0;
    for (int k = CASE_FRAGMENT; k <= CASE_THREADS; k++) {
        double cpu[BENCH_REPEAT_MAX];
        double wall[BENCH_REPEAT_MAX];
        long long bytes = 0;
        int verified = 1;
        int write_failed = 0;
        for (int r = 0; r < repeat; r++) {
            const long long before = sink_path != NULL ? sink_size() : 0;
            write_failed |= run_case((bench_kind)k, g_prints, &cpu[r], &wall[r], &bytes) != 0;
            const long long after = sink_path != NULL ? sink_size() : 0;
            if (sink_path != NULL && bytes >= 0 && (before < 0 || after < 0 || after - before != bytes)) {
                verified = 0;
            }
        }
        qsort(cpu, (size_t)repeat, sizeof cpu[0], cmp_double);
        qsort(wall, (size_t)repeat, sizeof wall[0], cmp_double);
        const double wall_med = wall[repeat / 2];
        const double mbps = bytes > 0 ? (double)bytes / ((double)g_prints * wall_med * 1e-9) / 1e6 : 0.0;
        const char* check = "";
        if (write_failed) {
            check = " (WRITE FAILED)";
        } else if (sink_path != NULL && bytes >= 0) {
            check = verified ? " (file checked)" : " (FILE MISMATCH)";
        }
        if (cpu[0] < 0.0) {
            DSD_FPRINTF(stdout, "%-22s cpu      n/a ns/print  elapsed %8.1f ns/print  %8.1f MB/s  bytes/run %lld%s\n",
                        k_case_names[k], wall_med, mbps, bytes, check);
        } else {
            DSD_FPRINTF(stdout, "%-22s cpu %8.1f ns/print  elapsed %8.1f ns/print  %8.1f MB/s  bytes/run %lld%s\n",
                        k_case_names[k], cpu[repeat / 2], wall_med, mbps, bytes, check);
        }
        failed |= write_failed || !verified;
    }
    return failed ? 1 : 0;
}
