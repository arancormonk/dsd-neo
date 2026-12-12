// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "start_argv.h"

#include <cstdlib>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/bootstrap.h>

namespace dsd_android {

namespace {

const char k_unreadable[] = "the start's arguments could not be read";

/** The argv's owned buffers, erased and freed on every way out. */
struct OwnedArgv {
    char** argv = nullptr;
    size_t* sizes = nullptr;
    size_t count = 0; /* argv elements, the program name included */

    OwnedArgv(const OwnedArgv&) = delete;
    OwnedArgv& operator=(const OwnedArgv&) = delete;
    OwnedArgv() = default;

    ~OwnedArgv() {
        for (size_t i = 0; argv != nullptr && sizes != nullptr && i < count; i++) {
            if (argv[i] != nullptr) {
                DSD_SECURE_ZERO(argv[i], sizes[i]);
                free(argv[i]);
            }
        }
        free(static_cast<void*>(argv));
        free(sizes);
    }
};

void
set_unreadable(char* msg, size_t msg_size) {
    if (msg != nullptr && msg_size > 0U) {
        DSD_SNPRINTF(msg, msg_size, "%s", k_unreadable);
    }
}

/** Fills @p owned from @p args; false when an argument cannot be read or memory runs out. */
bool
convert_args(const Utf16Arg* args, size_t count, OwnedArgv& owned) {
    /* One extra slot for the NULL terminator a C argv carries. */
    owned.argv = static_cast<char**>(calloc(count + 2U, sizeof(char*)));
    owned.sizes = static_cast<size_t*>(calloc(count + 1U, sizeof(size_t)));
    if (owned.argv == nullptr || owned.sizes == nullptr) {
        return false;
    }
    owned.count = count + 1U;
    static const char k_program[] = "dsd-neo";
    owned.sizes[0] = sizeof k_program;
    owned.argv[0] = static_cast<char*>(malloc(sizeof k_program));
    if (owned.argv[0] == nullptr) {
        return false;
    }
    DSD_MEMCPY(owned.argv[0], k_program, sizeof k_program);
    for (size_t i = 0; i < count; i++) {
        const Utf16Arg& arg = args[i];
        if (!arg.present || (arg.units == nullptr && arg.length > 0U) || arg.length > (SIZE_MAX - 1U) / 3U) {
            return false;
        }
        const size_t size = arg.length * 3U + 1U;
        owned.sizes[i + 1U] = size;
        owned.argv[i + 1U] = static_cast<char*>(calloc(size, 1U));
        if (owned.argv[i + 1U] == nullptr) {
            return false;
        }
        static const uint16_t k_empty = 0;
        const uint16_t* units = arg.length > 0U ? arg.units : &k_empty;
        if (dsd_utf16_to_utf8(units, arg.length, owned.argv[i + 1U], size) == DSD_UTF16_TO_UTF8_FAILED) {
            return false;
        }
    }
    return true;
}

} // namespace

int
check_start_argv_utf16(const Utf16Arg* args, size_t count, char* msg, size_t msg_size) noexcept {
    if (msg != nullptr && msg_size > 0U) {
        msg[0] = '\0';
    }
    if ((args == nullptr && count > 0U) || count > static_cast<size_t>(INT32_MAX) - 1U) {
        set_unreadable(msg, msg_size);
        return 1;
    }
    OwnedArgv owned;
    if (!convert_args(args, count, owned)) {
        set_unreadable(msg, msg_size);
        return 1;
    }
    return dsd_runtime_check_start_argv(static_cast<int>(owned.count), owned.argv, msg, msg_size) != 0 ? 1 : 0;
}

} // namespace dsd_android
