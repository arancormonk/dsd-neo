// SPDX-License-Identifier: GPL-3.0-or-later
// Intentional rule fixtures; run with semgrep --test, never compile.

struct clock_fixture {
    int time;
    double started_s;
};

struct clock_hooks {
    time_t (*time)(time_t* out);
};

// A prototype names a clock function without reading it.
// ok: dsd-neo.no-direct-clock-read
time_t time(time_t* out);
// ok: dsd-neo.no-direct-clock-read
uint64_t dsd_time_monotonic_ns(void);

void
c_platform_clock_reads(void) {
    time_t stamp = 0;
    struct timespec ts;
    struct timeval tv;
    // ruleid: dsd-neo.no-direct-clock-read
    stamp = time(NULL);
    // ruleid: dsd-neo.no-direct-clock-read
    (void)time(&stamp);
    // ruleid: dsd-neo.no-direct-clock-read
    clock_gettime(CLOCK_MONOTONIC, &ts);
    // ruleid: dsd-neo.no-direct-clock-read
    gettimeofday(&tv, NULL);
    // ruleid: dsd-neo.no-direct-clock-read
    timespec_get(&ts, TIME_UTC);
    // ruleid: dsd-neo.no-direct-clock-read
    uint64_t mono_ns = dsd_time_monotonic_ns();
    // ruleid: dsd-neo.no-direct-clock-read
    uint64_t mono_ms = dsd_time_monotonic_ms();
    // ruleid: dsd-neo.no-direct-clock-read
    uint64_t wall_ns = dsd_time_realtime_ns();
    // ruleid: dsd-neo.no-direct-clock-read
    uint64_t deadline_ns = dsd_time_deadline_ns(10U);
    // ruleid: dsd-neo.no-direct-clock-read
    double mono_s = dsd_time_now_monotonic_s();
    // ruleid: dsd-neo.no-direct-clock-read
    double wall_s = dsd_time_now_realtime_s();
    consume(stamp, mono_ns, mono_ms, wall_ns, deadline_ns, mono_s, wall_s);
}

void
c_os_clock_reads(void) {
    LARGE_INTEGER counter;
    FILETIME file_time;
    // ruleid: dsd-neo.no-direct-clock-read
    QueryPerformanceCounter(&counter);
    // ruleid: dsd-neo.no-direct-clock-read
    ULONGLONG ticks = GetTickCount64();
    // ruleid: dsd-neo.no-direct-clock-read
    DWORD short_ticks = GetTickCount();
    // ruleid: dsd-neo.no-direct-clock-read
    GetSystemTimeAsFileTime(&file_time);
    // ruleid: dsd-neo.no-direct-clock-read
    GetSystemTimePreciseAsFileTime(&file_time);
    // ruleid: dsd-neo.no-direct-clock-read
    uint64_t absolute = mach_absolute_time();
    consume(ticks, short_ticks, absolute);
}

void
c_named_domain_reads(struct clock_fixture* fixture, struct clock_fixture copy, const struct clock_hooks* hooks,
                     char* text, size_t text_size, const struct tm* calendar) {
    // The decode-clock and real-time wrappers name their domain.
    // ok: dsd-neo.no-direct-clock-read
    time_t decoded = dsd_decode_time();
    // ok: dsd-neo.no-direct-clock-read
    time_t real = dsd_realtime_time();
    // ok: dsd-neo.no-direct-clock-read
    fixture->started_s = dsd_decode_now_mono_s();
    // ok: dsd-neo.no-direct-clock-read
    uint64_t decoded_ms = dsd_decode_now_mono_ms();
    // ok: dsd-neo.no-direct-clock-read
    uint64_t real_ms = dsd_realtime_mono_ms();
    // ok: dsd-neo.no-direct-clock-read
    double real_wall_s = dsd_realtime_now_s();
    // Other identifiers that contain "time", and members named time, are not the C library call.
    // ok: dsd-neo.no-direct-clock-read
    strftime(text, text_size, "%H:%M", calendar);
    // ok: dsd-neo.no-direct-clock-read
    int field = fixture->time + copy.time;
    // ok: dsd-neo.no-direct-clock-read
    time_t hooked = hooks->time(NULL);
    // ok: dsd-neo.no-direct-clock-read
    (void)dsd_localtime(&decoded, &(struct tm){0});
    // ok: dsd-neo.no-direct-clock-read
    const char* spelled = "time(NULL)";
    consume(real, decoded_ms, real_ms, real_wall_s, field, hooked, spelled);
}

void
c_console_line_writers(unsigned short unit) {
    // The stderr line-kind spellings are format strings like the others (issue #1037).
    // ruleid: dsd-neo.no-escaped-control-char-in-format-string
    DSD_DIAG_FPRINTF(stderr, "refused\\n");
    // ruleid: dsd-neo.no-escaped-control-char-in-format-string
    LOG_INFO_CONT(" Voice\\n");
    // ruleid: dsd-neo.no-escaped-control-char-in-format-string
    LOG_INFO_PREFIX("Hashed\\t");
    // ruleid: dsd-neo.no-wide-char-conversion-in-format-string
    DSD_DIAG_FPRINTF(stderr, "unit %lc\n", unit);
    // ruleid: dsd-neo.no-wide-char-conversion-in-format-string
    LOG_INFO_CONT(" %lc", unit);
    // ruleid: dsd-neo.no-wide-char-conversion-in-format-string
    LOG_INFO_PREFIX("%ls", L"Hashed ");
    // ok: dsd-neo.no-escaped-control-char-in-format-string
    DSD_DIAG_FPRINTF(stderr, "refused\n");
    // ok: dsd-neo.no-escaped-control-char-in-format-string
    LOG_INFO_CONT(" Voice (3200bps)");
    // ok: dsd-neo.no-wide-char-conversion-in-format-string
    LOG_INFO_PREFIX("NOTICE: %s", "");
}

void
c_environment_writes(char* entry, const char* name) {
    // ruleid: dsd-neo.no-environment-write
    setenv(name, "1", 1);
    // ruleid: dsd-neo.no-environment-write
    unsetenv(name);
    // ruleid: dsd-neo.no-environment-write
    putenv(entry);
    // ruleid: dsd-neo.no-environment-write
    clearenv();
    // ruleid: dsd-neo.no-environment-write
    _putenv_s(name, "1");
    // ruleid: dsd-neo.no-environment-write
    SetEnvironmentVariableA(name, "1");
    // ruleid: dsd-neo.no-environment-write
    dsd_setenv(name, "1", 1);
    // ruleid: dsd-neo.no-environment-write
    dsd_unsetenv(name);
    // An override in the store is not a write.
    // ok: dsd-neo.no-environment-write
    dsd_env_set(DSD_ENV_LAYER_SESSION, name, "1");
    // ok: dsd-neo.no-environment-write
    dsd_env_set(DSD_ENV_LAYER_SESSION, name, NULL);
    // ok: dsd-neo.no-environment-write
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
}

void
c_environment_reads(const char* name, char* out, size_t out_size) {
    size_t required = 0;
    char* copy = NULL;
    // ruleid: dsd-neo.env-read-through-store
    const char* a = getenv(name);
    // ruleid: dsd-neo.env-read-through-store
    const char* b = secure_getenv(name);
    // ruleid: dsd-neo.env-read-through-store
    (void)getenv_s(&required, out, out_size, name);
    // ruleid: dsd-neo.env-read-through-store
    (void)_dupenv_s(&copy, &required, name);
    // ruleid: dsd-neo.env-read-through-store
    (void)GetEnvironmentVariableA(name, out, (DWORD)out_size);
    // The store applies the overrides and copies the value out.
    // ok: dsd-neo.env-read-through-store
    const char* c = dsd_env_read(name, out, out_size);
    // ok: dsd-neo.env-read-through-store
    size_t d = dsd_env_copy(name, out, out_size);
    consume(a, b, c, d, copy);
}

// ruleid: dsd-neo.atomics-within-msvc-fallback
#include <stdatomic.h>
// ruleid: dsd-neo.atomics-within-msvc-fallback
#include "stdatomic.h"
// ok: dsd-neo.atomics-within-msvc-fallback
#include <dsd-neo/platform/atomic_compat.h>

// ruleid: dsd-neo.atomics-within-msvc-fallback
static atomic_uint fixture_generation;
// ruleid: dsd-neo.atomics-within-msvc-fallback
static atomic_bool fixture_flag;
// ruleid: dsd-neo.atomics-within-msvc-fallback
#define FIXTURE_WIDE_ATOMIC     _Atomic(uint32_t)
// ruleid: dsd-neo.atomics-within-msvc-fallback
#define FIXTURE_SPELLED_ATOMIC  _Atomic unsigned
// ruleid: dsd-neo.atomics-within-msvc-fallback
#define FIXTURE_TYPEDEF_ATOMIC  _Atomic fixture_generation_t
// ruleid: dsd-neo.atomics-within-msvc-fallback
#define FIXTURE_ENUM_ATOMIC     _Atomic enum fixture_kind
// ruleid: dsd-neo.atomics-within-msvc-fallback
#define FIXTURE_TRAILING_ATOMIC unsigned _Atomic
// ruleid: dsd-neo.atomics-within-msvc-fallback
static atomic_int fixture_seeded = ATOMIC_VAR_INIT(0);
// ok: dsd-neo.atomics-within-msvc-fallback
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "a lock-free mark");
// ok: dsd-neo.atomics-within-msvc-fallback
static atomic_int fixture_count;
// ok: dsd-neo.atomics-within-msvc-fallback
static dsd_atomic_u64 fixture_stamp;

void
c_atomics(void) {
    int expected = 0;
    // ok: dsd-neo.atomics-within-msvc-fallback
    atomic_init(&fixture_count, 0);
    // ok: dsd-neo.atomics-within-msvc-fallback
    atomic_store(&fixture_count, atomic_load(&fixture_count) + 1);
    // ok: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_exchange(&fixture_count, 2);
    // ok: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_fetch_add(&fixture_count, 1);
    // ok: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_fetch_sub(&fixture_count, 1);
    // ok: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_compare_exchange_strong(&fixture_count, &expected, 3);
    // ok: dsd-neo.atomics-within-msvc-fallback
    atomic_store_explicit(&fixture_count, atomic_load_explicit(&fixture_count, memory_order_relaxed),
                          memory_order_relaxed);
    // ok: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_fetch_add_explicit(&fixture_count, 1, memory_order_relaxed);
    // ok: dsd-neo.atomics-within-msvc-fallback
    dsd_atomic_u64_store_release(&fixture_stamp, dsd_atomic_u64_load_acquire(&fixture_stamp) + 1U);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_fetch_or(&fixture_count, 1);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_compare_exchange_weak(&fixture_count, &expected, 4);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    atomic_thread_fence(memory_order_seq_cst);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    (void)atomic_exchange_explicit(&fixture_count, 5, memory_order_relaxed);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    expected = 2 > atomic_fetch_or(&fixture_count, 1);
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    expected = expected ? 0 : atomic_fetch_xor(&fixture_count, 1);
    // A comment that names a banned form is flagged as well.
    // ruleid: dsd-neo.atomics-within-msvc-fallback
    (void)expected; // atomic_uint would not build on the fallback
}

struct symbol_timing_fixture {
    int samplesPerSymbol;
    int symbolCenter;
    int samples_per_symbol;
    int symbol_center;
};

// A macro may not name either field, whatever it does with it: a macro body is matched as text.
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_SPS(s)    ((s)->samplesPerSymbol = 5)
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_CENTRE(s) (((s)->symbolCenter) = 2)
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_OUT(s)    fixture_base_timing(&(s)->samplesPerSymbol, NULL)
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_READ(s)   ((s)->samplesPerSymbol * 2)
// ok: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_SET(s)    dsd_state_set_symbol_timing((s), 5, 2, 9600)
// A body on continuation lines: the field on its last line, which ends in no backslash, and on a middle line. The
// match starts at the line splice before it.
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_ON_THE_LAST_LINE_OF_A_CONTINUED_BODY(s)                                                  \
    ((s)->symbolCenter = fixture_centre_for_a_symbol_of_this_many_samples((s)->samples_per_symbol, 48000, 4800, 0))
// ruleid: dsd-neo.symbol-timing-through-setters
#define SYMBOL_TIMING_FIXTURE_ON_A_MIDDLE_LINE_OF_A_CONTINUED_BODY(s)                                                  \
    ((s)->samplesPerSymbol = fixture_samples_per_symbol_for_this_rate((s)->samples_per_symbol, 48000, 4800, 0),        \
     fixture_note_the_symbol_rate_this_timing_stands_for((s), 4800))

void
c_symbol_timing_writes(struct symbol_timing_fixture* s, struct symbol_timing_fixture v) {
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->samplesPerSymbol = 10;
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->symbolCenter = 4;
    // ruleid: dsd-neo.symbol-timing-through-setters
    v.samplesPerSymbol = 8;
    // ruleid: dsd-neo.symbol-timing-through-setters
    v.symbolCenter = 3;
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->samplesPerSymbol += 1;
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->symbolCenter -= 1;
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->samplesPerSymbol *= 2;
    // ruleid: dsd-neo.symbol-timing-through-setters
    s->symbolCenter++;
    // ruleid: dsd-neo.symbol-timing-through-setters
    --s->symbolCenter;
    // ruleid: dsd-neo.symbol-timing-through-setters
    v.symbolCenter--;
    // ruleid: dsd-neo.symbol-timing-through-setters
    ++v.samplesPerSymbol;
    // An output parameter writes the field: its address may not be handed out.
    // ruleid: dsd-neo.symbol-timing-through-setters
    fixture_base_timing(&s->samplesPerSymbol, NULL);
    // ruleid: dsd-neo.symbol-timing-through-setters
    fixture_base_timing(NULL, &v.symbolCenter);
    // A field name handed to a macro is pasted into whatever the macro does with it.
    // ruleid: dsd-neo.symbol-timing-through-setters
    FIXTURE_RESTORE_FIELD(samplesPerSymbol);
    // ruleid: dsd-neo.symbol-timing-through-setters
    FIXTURE_COPY_RANGE(s, &v, samplesPerSymbol, symbolCenter);
    // ok: dsd-neo.symbol-timing-through-setters
    fixture_log_timing(s->samplesPerSymbol, v.symbolCenter);
    // Reads, comparisons, a saved copy under its own names and the setters are fine.
    // ok: dsd-neo.symbol-timing-through-setters
    int sps = s->samplesPerSymbol;
    // ok: dsd-neo.symbol-timing-through-setters
    if (s->symbolCenter == sps || v.samplesPerSymbol >= 2) {
        // ok: dsd-neo.symbol-timing-through-setters
        s->samples_per_symbol = s->samplesPerSymbol;
        // ok: dsd-neo.symbol-timing-through-setters
        s->symbol_center = s->symbolCenter;
    }
    // ok: dsd-neo.symbol-timing-through-setters
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), 4800);
    // ok: dsd-neo.symbol-timing-through-setters
    dsd_state_set_symbol_span(state, 1, 0);
    // ok: dsd-neo.symbol-timing-through-setters
    dsd_state_set_symbol_center(state, s->symbolCenter + 1);
}
