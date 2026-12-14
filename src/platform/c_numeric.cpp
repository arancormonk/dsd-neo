// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Numbers in the "C" locale (<dsd-neo/platform/c_numeric.h>): POSIX switches the calling thread to a "C" LC_NUMERIC
   locale for the call (uselocale(), which glibc, bionic, musl and macOS all have); Windows passes one to the _l
   functions. The locale is made once, on first use. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/platform.h>

#include <cerrno>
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
/* DSD_C_NUMERIC_TEST_FAIL_*: the setups that fail, as if the "C" locale could not be made or entered. */
std::atomic<int> g_test_fail_setup{0};
#endif

bool
c_numeric_setup_fails(int which) {
#ifdef DSD_NEO_TEST_HOOKS
    return (g_test_fail_setup.load(std::memory_order_relaxed) & which) != 0;
#else
    (void)which;
    return false;
#endif
}

#if DSD_PLATFORM_WIN_NATIVE
/* The "C" numeric locale, made once; NULL when it could not be. */
_locale_t
c_numeric_locale() {
    static const _locale_t loc = _create_locale(LC_NUMERIC, "C");
    return loc;
}
#else
/* The "C" numeric locale, made once; (locale_t)0 when it could not be. */
locale_t
c_numeric_locale() {
    static const locale_t loc = newlocale(LC_NUMERIC_MASK, "C", static_cast<locale_t>(0));
    return loc;
}

/* The calling thread in the "C" numeric locale for its lifetime, when entered() says so; errno is kept across the
   switch back. */
class c_numeric_scope {
  public:
    explicit c_numeric_scope(int which) : m_previous(static_cast<locale_t>(0)) {
        const locale_t loc = c_numeric_locale();
        if (loc != static_cast<locale_t>(0) && !c_numeric_setup_fails(which)) {
            m_previous = uselocale(loc);
        }
    }

    ~c_numeric_scope() {
        if (entered()) {
            const int saved_errno = errno;
            (void)uselocale(m_previous);
            errno = saved_errno;
        }
    }

    bool
    entered() const {
        return m_previous != static_cast<locale_t>(0);
    }

    c_numeric_scope(const c_numeric_scope&) = delete;
    c_numeric_scope& operator=(const c_numeric_scope&) = delete;

  private:
    locale_t m_previous;
};
#endif

} // namespace

#ifdef DSD_NEO_TEST_HOOKS
extern "C" void
dsd_c_numeric_test_fail_setup(int which) {
    g_test_fail_setup.store(which, std::memory_order_relaxed);
}
#endif

/* No "C" locale to read in: nothing is converted (as strtod() reports it, *end == text), never the host locale's
   reading of the text. */
static double
c_numeric_no_conversion(const char* text, char** end) {
    if (end != nullptr) {
        *end = const_cast<char*>(text);
    }
    errno = ENOMEM;
    return 0.0;
}

extern "C" double
dsd_strtod_c(const char* text, char** end) {
#if DSD_PLATFORM_WIN_NATIVE
    const _locale_t loc = c_numeric_locale();
    if (loc == nullptr || c_numeric_setup_fails(DSD_C_NUMERIC_SETUP_READ)) {
        return c_numeric_no_conversion(text, end);
    }
    return _strtod_l(text, end, loc);
#else
    const c_numeric_scope scope(DSD_C_NUMERIC_SETUP_READ);
    if (!scope.entered()) {
        return c_numeric_no_conversion(text, end);
    }
    return std::strtod(text, end);
#endif
}

/* @p value as "%.*g" in the "C" locale into @p buf: its length, or -1 when the locale cannot be entered. */
static int
c_numeric_format(char* buf, size_t buf_size, int significant_digits, double value) {
#if DSD_PLATFORM_WIN_NATIVE
    const _locale_t loc = c_numeric_locale();
    if (loc == nullptr || c_numeric_setup_fails(DSD_C_NUMERIC_SETUP_WRITE)) {
        return -1;
    }
    return _snprintf_s_l(buf, buf_size, _TRUNCATE, "%.*g", loc, significant_digits, value);
#else
    const c_numeric_scope scope(DSD_C_NUMERIC_SETUP_WRITE);
    if (!scope.entered()) {
        return -1;
    }
    return DSD_SNPRINTF(buf, buf_size, "%.*g", significant_digits, value);
#endif
}

extern "C" int
dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value) {
    if ((out == nullptr && out_size != 0U) || significant_digits < 1 || significant_digits > 40) {
        return -1;
    }
    /* Formatted whole first (40 digits, a sign, a point and an exponent fit), then copied as snprintf() would: the
       same return on every platform, a sizing call (NULL, 0) and a short buffer included. */
    char text[64];
    const int len = c_numeric_format(text, sizeof text, significant_digits, value);
    if (len < 0 || static_cast<size_t>(len) >= sizeof text) {
        if (out_size > 0U) {
            out[0] = '\0';
        }
        return -1;
    }
    if (out_size > 0U) {
        const size_t copied = static_cast<size_t>(len) < out_size ? static_cast<size_t>(len) : out_size - 1U;
        DSD_MEMCPY(out, text, copied);
        out[copied] = '\0';
    }
    return len;
}
