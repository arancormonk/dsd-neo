// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_CORE_FILE_SYMBOL_CAPTURE_TEST_SUPPORT_H_
#define DSD_NEO_SRC_CORE_FILE_SYMBOL_CAPTURE_TEST_SUPPORT_H_

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Test seam for the symbol capture (issue #1023); not part of any public header. Replace the fflush() of a new
   capture's header and the fclose() of a capture with @p flush_fn and @p close_fn; NULL restores the real one. A
   replacement close must still close the stream. */
typedef int (*dsd_symbol_capture_test_io_fn)(FILE* fp);
void dsd_symbol_capture_test_set_io(dsd_symbol_capture_test_io_fn flush_fn, dsd_symbol_capture_test_io_fn close_fn);

/* Replace the open of a new capture (dsd_fopen_private_ex()) with @p open_fn, which keeps its contract: *out_opened is
   1 once the file was created or emptied, even when no stream is returned. NULL restores the real one. */
typedef FILE* (*dsd_symbol_capture_test_open_fn)(const char* path, const char* mode, int* out_opened);
void dsd_symbol_capture_test_set_open(dsd_symbol_capture_test_open_fn open_fn);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_CORE_FILE_SYMBOL_CAPTURE_TEST_SUPPORT_H_ */
