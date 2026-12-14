// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Numbers in the "C" locale (<dsd-neo/platform/c_numeric.h>): POSIX switches the calling thread to a "C" LC_NUMERIC
   locale for the call (uselocale(), which glibc, bionic, musl and macOS all have); Windows passes one to the _l
   functions. The locale is made once (dsd_c_numeric_init(), or the first conversion). */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/platform.h>

#include <cerrno>
#include <cfenv>
#if defined(__SSE__) || defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define DSD_C_NUMERIC_HAVE_MXCSR 1
#else
#define DSD_C_NUMERIC_HAVE_MXCSR 0
#endif
#include <cstdint>
#include <cstdlib>
#include <locale.h>
#ifdef DSD_NEO_TEST_HOOKS
#include <atomic>
#endif
#if DSD_PLATFORM_MACOS
#include <xlocale.h>
#endif

namespace {

#ifdef DSD_NEO_TEST_HOOKS
std::atomic<int> g_test_fail_init{0};
#endif

#if DSD_PLATFORM_WIN_NATIVE
using c_locale_t = _locale_t;

c_locale_t
c_numeric_locale() {
    static const c_locale_t loc = _create_locale(LC_NUMERIC, "C");
#ifdef DSD_NEO_TEST_HOOKS
    if (g_test_fail_init.load(std::memory_order_relaxed) != 0) {
        return static_cast<c_locale_t>(0);
    }
#endif
    return loc;
}
#else
using c_locale_t = locale_t;

c_locale_t
c_numeric_locale() {
    static const c_locale_t loc = newlocale(LC_NUMERIC_MASK, "C", static_cast<locale_t>(0));
#ifdef DSD_NEO_TEST_HOOKS
    if (g_test_fail_init.load(std::memory_order_relaxed) != 0) {
        return static_cast<c_locale_t>(0); /* as if it could not be made: the init and every conversion fail */
    }
#endif
    return loc;
}

/* The calling thread in the "C" numeric locale @p loc (one that exists) for its lifetime; errno is kept across the
   switch back. uselocale() fails only for a locale that does not exist. */
class c_numeric_scope {
  public:
    explicit c_numeric_scope(locale_t loc) : m_previous(uselocale(loc)) {}

    ~c_numeric_scope() {
        const int saved_errno = errno;
        (void)uselocale(m_previous);
        errno = saved_errno;
    }

    c_numeric_scope(const c_numeric_scope&) = delete;
    c_numeric_scope& operator=(const c_numeric_scope&) = delete;

  private:
    locale_t m_previous;
};
#endif

bool
c_numeric_locale_exists(c_locale_t loc) {
    return loc != static_cast<c_locale_t>(0);
}

} // namespace

#ifdef DSD_NEO_TEST_HOOKS
extern "C" void
dsd_c_numeric_test_fail_init(int fail) {
    g_test_fail_init.store(fail, std::memory_order_relaxed);
}
#endif

extern "C" int
dsd_c_numeric_init(void) {
    if (!c_numeric_locale_exists(c_numeric_locale())) {
        return DSD_C_NUMERIC_NO_LOCALE;
    }
#if defined(FE_TONEAREST)
    if (fegetround() != FE_TONEAREST) {
        return DSD_C_NUMERIC_ROUNDING; /* a number would not read back as itself (issue #1037) */
    }
#endif
#if DSD_C_NUMERIC_HAVE_MXCSR
    /* SSE arithmetic rounds by MXCSR's own rounding control, which fegetround() need not report (glibc reads x87's
       on x86-64): a host can set it alone (_MM_SET_ROUNDING_MODE). */
    if ((_mm_getcsr() & 0x6000U) != 0U) {
        return DSD_C_NUMERIC_ROUNDING;
    }
#endif
    return 0;
}

extern "C" const char*
dsd_c_numeric_init_error(int rc) {
    if (rc == DSD_C_NUMERIC_ROUNDING) {
        return "the floating-point rounding mode is not round-to-nearest; no number can be read or written exactly";
    }
    return "the C numeric locale could not be set up; no number can be read";
}

extern "C" double
dsd_strtod_c(const char* text, char** end) {
    const c_locale_t loc = c_numeric_locale();
    if (!c_numeric_locale_exists(loc)) {
        if (end != nullptr) {
            *end = const_cast<char*>(text); /* nothing converted: the value is refused as no number */
        }
        return 0.0;
    }
#if DSD_PLATFORM_WIN_NATIVE
    return _strtod_l(text, end, loc);
#else
    const c_numeric_scope scope(loc);
    return std::strtod(text, end);
#endif
}

namespace {

/* @p value as "%.*g" (@p fixed 0) or "%.*f" (@p fixed 1) with @p precision in the "C" locale, with snprintf()'s
   return: formatted whole first (a fixed 1e308 with 17 decimals fits), then copied as snprintf() would, a sizing call
   (NULL, 0) and a short buffer included (Windows' _snprintf_s_l returns -1 when it truncates). */
int
format_c(char* out, size_t out_size, int fixed, int precision, double value) {
    if (out == nullptr && out_size != 0U) {
        return -1;
    }
    if (out_size > 0U) {
        out[0] = '\0'; /* what a refusal leaves */
    }
    const c_locale_t loc = c_numeric_locale();
    if (!c_numeric_locale_exists(loc)) {
        return -1;
    }
    char text[352];
#if DSD_PLATFORM_WIN_NATIVE
    const int len = fixed ? _snprintf_s_l(text, sizeof text, _TRUNCATE, "%.*f", loc, precision, value)
                          : _snprintf_s_l(text, sizeof text, _TRUNCATE, "%.*g", loc, precision, value);
#else
    int len = -1;
    {
        const c_numeric_scope scope(loc);
        len = fixed ? DSD_SNPRINTF(text, sizeof text, "%.*f", precision, value)
                    : DSD_SNPRINTF(text, sizeof text, "%.*g", precision, value);
    }
#endif
    if (len < 0 || static_cast<size_t>(len) >= sizeof text) {
        return -1;
    }
    if (out_size > 0U) {
        const size_t copied = static_cast<size_t>(len) < out_size ? static_cast<size_t>(len) : out_size - 1U;
        DSD_MEMCPY(out, text, copied);
        out[copied] = '\0';
    }
    return len;
}

} // namespace

extern "C" int
dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value) {
    if (significant_digits < 1 || significant_digits > 40) {
        if (out != nullptr && out_size > 0U) {
            out[0] = '\0';
        }
        return -1;
    }
    return format_c(out, out_size, 0, significant_digits, value);
}

extern "C" int
dsd_format_fixed_c(char* out, size_t out_size, int decimals, double value) {
    if (decimals < 0 || decimals > 17) {
        if (out != nullptr && out_size > 0U) {
            out[0] = '\0';
        }
        return -1;
    }
    return format_c(out, out_size, 1, decimals, value);
}

extern "C" int
dsd_format_double_round_trip_c(char* out, size_t out_size, double value) {
    if (out == nullptr && out_size != 0U) {
        return -1;
    }
    if (out_size > 0U) {
        out[0] = '\0';
    }
    for (int digits = 15; digits <= 17; digits++) {
        char text[64];
        const int len = dsd_format_double_c(text, sizeof text, digits, value);
        if (len < 0) {
            return -1;
        }
        char* end = nullptr;
        errno = 0;
        const double back = dsd_strtod_c(text, &end);
        if (end != text && *end == '\0' && errno == 0 && dsd_double_same_bits(back, value)) {
            return dsd_format_double_c(out, out_size, digits, value);
        }
    }
    return -1;
}

extern "C" dsd_double_kind
dsd_double_kind_of(double value, int* negative) {
    uint64_t bits = 0;
    DSD_MEMCPY(&bits, &value, sizeof bits);
    if (negative != nullptr) {
        *negative = (bits >> 63U) != 0U ? 1 : 0;
    }
    const uint64_t exponent = (bits >> 52U) & 0x7FFU;
    const uint64_t significand = bits & 0x000FFFFFFFFFFFFFULL;
    if (exponent == 0x7FFU) {
        return significand != 0U ? DSD_DOUBLE_NAN : DSD_DOUBLE_INFINITE;
    }
    if (exponent == 0U) {
        return significand != 0U ? DSD_DOUBLE_SUBNORMAL : DSD_DOUBLE_ZERO;
    }
    return DSD_DOUBLE_NORMAL;
}

extern "C" int
dsd_double_same_bits(double a, double b) {
    uint64_t abits = 0;
    uint64_t bbits = 0;
    DSD_MEMCPY(&abits, &a, sizeof abits);
    DSD_MEMCPY(&bbits, &b, sizeof bbits);
    return abits == bbits ? 1 : 0;
}
