// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "withheld_file.h"

#include <assert.h>
#include <dsd-neo/platform/platform.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>

static HANDLE s_held;

int
dsd_test_withhold(const char* path) {
    wchar_t wide[1024]; /* the name is UTF-8 */
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024);
    assert(size > 0);
    s_held = CreateFileW(wide, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(s_held != INVALID_HANDLE_VALUE);
    return 1;
}

void
dsd_test_give_back(void) {
    assert(CloseHandle(s_held) != 0);
}

#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int s_held;

void
dsd_test_give_back(void) {
    assert(fchmod(s_held, 0600) == 0 && close(s_held) == 0);
}

int
dsd_test_withhold(const char* path) {
    s_held = open(path, O_RDONLY | O_CLOEXEC);
    assert(s_held >= 0 && fchmod(s_held, 0) == 0);
    const int again = open(path, O_RDONLY | O_CLOEXEC);
    if (again < 0) {
        return 1;
    }
    assert(close(again) == 0);
    dsd_test_give_back();
    return 0;
}
#endif
