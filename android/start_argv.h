// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The Android service's check of a start's arguments (issue #1037), free of JNI so the host tests run it.
 */

#ifndef DSD_NEO_ANDROID_START_ARGV_H
#define DSD_NEO_ANDROID_START_ARGV_H

#include <cstddef>
#include <cstdint>

namespace dsd_android {

/** One argument as the JVM holds it: @p length UTF-16 code units; @p units may be null only for a null argument. */
struct Utf16Arg {
    const uint16_t* units;
    size_t length;
    bool present; /* false for a null array element */
};

/**
 * @brief Checks a start's arguments as dsd_runtime_bootstrap() checks them first, before any receiver is taken.
 *
 * Each argument is converted to UTF-8 (dsd_utf16_to_utf8(): one with U+0000 in it, or a null element, cannot be read),
 * the program name is put first, and dsd_runtime_check_start_argv() judges the argv. Every native copy is erased before
 * it is freed, on every path; nothing throws.
 *
 * @param args The arguments, without a program name (null when @p count is 0).
 * @param count Number of arguments.
 * @param msg [out] The refusal's value-free message, or "" when the arguments are sound.
 * @param msg_size Size of @p msg.
 * @return 0 when the arguments pass every check dsd_runtime_check_start_argv() makes (structure, values, where a
 *         --profile reads from), 1 when they are refused or cannot be read.
 */
int check_start_argv_utf16(const Utf16Arg* args, size_t count, char* msg, size_t msg_size) noexcept;

} // namespace dsd_android

#endif /* DSD_NEO_ANDROID_START_ARGV_H */
