// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/*
 * #963: the lines an RTL-SDR opened from an Android descriptor logs for a stop's steps (src/io/radio/rtl_device.cpp:
 * the stream's stop in rtl_usb_reader_cancel_and_join(), the handle's close in rtl_usb_close_retired() and
 * rtl_usb_close_swapped()), read back from a captured log for the IO_RTL_* tests.
 */
#ifndef DSD_NEO_TESTS_TEST_SUPPORT_RTL_STOP_STEPS_H
#define DSD_NEO_TESTS_TEST_SUPPORT_RTL_STOP_STEPS_H

#include <ctype.h>
#include <string>
#include <vector>

namespace rtl_stop_steps {

/* The step lines' fixed starts. */
inline const std::vector<std::string>&
starts(void) {
    static const std::vector<std::string> k = {
        "RTL-SDR: stopping the stream", "RTL-SDR: stream stopped in ",   "RTL-SDR: closing the receiver",
        "RTL-SDR: receiver closed in ", "RTL-SDR: receiver kept after ",
    };
    return k;
}

/* @p line with every run of digits written as N. */
inline std::string
shape(const std::string& line) {
    std::string out;
    for (size_t i = 0; i < line.size(); ++i) {
        if (isdigit((unsigned char)line[i]) == 0) {
            out += line[i];
            continue;
        }
        out += 'N';
        while (i + 1U < line.size() && isdigit((unsigned char)line[i + 1U]) != 0) {
            ++i;
        }
    }
    return out;
}

/* The step lines of @p log, in order, as they were written (without their newline). */
inline std::vector<std::string>
lines(const std::string& log) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < log.size()) {
        size_t end = log.find('\n', at);
        if (end == std::string::npos) {
            end = log.size();
        }
        const std::string line = log.substr(at, end - at);
        at = end + 1U;
        for (const std::string& start : starts()) {
            if (line.compare(0, start.size(), start) == 0) {
                out.push_back(line);
                break;
            }
        }
    }
    return out;
}

/* The step lines of @p log, in order, each in its shape(). */
inline std::vector<std::string>
shapes(const std::string& log) {
    const std::vector<std::string> steps = lines(log);
    std::vector<std::string> out;
    out.reserve(steps.size());
    for (const std::string& line : steps) {
        out.push_back(shape(line));
    }
    return out;
}

/* What a whole stop logs: the stream's two steps, then the close's two. */
inline std::vector<std::string>
whole_stop(void) {
    return {"RTL-SDR: stopping the stream", "RTL-SDR: stream stopped in N ms", "RTL-SDR: closing the receiver",
            "RTL-SDR: receiver closed in N ms"};
}

} // namespace rtl_stop_steps

#endif
