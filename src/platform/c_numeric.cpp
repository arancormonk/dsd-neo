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
#if DSD_PLATFORM_MACOS
#include <xlocale.h>
#endif

namespace {

#if DSD_PLATFORM_WIN_NATIVE
_locale_t
c_numeric_locale() {
    static const _locale_t loc = _create_locale(LC_NUMERIC, "C");
    return loc;
}
#else
locale_t
c_numeric_locale() {
    static const locale_t loc = newlocale(LC_NUMERIC_MASK, "C", static_cast<locale_t>(0));
    return loc;
}

/* The calling thread in the "C" numeric locale for its lifetime; errno is kept across the switch back. */
class c_numeric_scope {
  public:
    c_numeric_scope() : m_previous(static_cast<locale_t>(0)) {
        const locale_t loc = c_numeric_locale();
        if (loc != static_cast<locale_t>(0)) {
            m_previous = uselocale(loc);
        }
    }

    ~c_numeric_scope() {
        if (m_previous != static_cast<locale_t>(0)) {
            const int saved_errno = errno;
            (void)uselocale(m_previous);
            errno = saved_errno;
        }
    }

    c_numeric_scope(const c_numeric_scope&) = delete;
    c_numeric_scope& operator=(const c_numeric_scope&) = delete;

  private:
    locale_t m_previous;
};
#endif

} // namespace

extern "C" double
dsd_strtod_c(const char* text, char** end) {
#if DSD_PLATFORM_WIN_NATIVE
    const _locale_t loc = c_numeric_locale();
    return loc != nullptr ? _strtod_l(text, end, loc) : std::strtod(text, end);
#else
    const c_numeric_scope scope;
    return std::strtod(text, end);
#endif
}

extern "C" int
dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value) {
    if (out == nullptr || out_size == 0U) {
        return -1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    const _locale_t loc = c_numeric_locale();
    if (loc != nullptr) {
        return _snprintf_s_l(out, out_size, _TRUNCATE, "%.*g", loc, significant_digits, value);
    }
    return DSD_SNPRINTF(out, out_size, "%.*g", significant_digits, value);
#else
    const c_numeric_scope scope;
    return DSD_SNPRINTF(out, out_size, "%.*g", significant_digits, value);
#endif
}
