// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "end_process.h"

#include <cstdlib>
#include <dsd-neo/platform/platform.h>

#if DSD_PLATFORM_WIN_NATIVE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

void
dsd_gui::end_process(int code) {
#if DSD_PLATFORM_WIN_NATIVE
    // _Exit() stops the other threads wherever they are and then has every library clean up, which can crash, or wait for
    // good, on what one of them was in the middle of.
    (void)TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}
