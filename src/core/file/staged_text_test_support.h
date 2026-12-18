// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_TEST_SUPPORT_H_
#define DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_TEST_SUPPORT_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Test seam for the staging queue's allocations; not part of any public header. @p alloc (NULL restores malloc)
   allocates each queued record, so a test can fail one. */
typedef void* (*dsd_staged_text_test_alloc_fn)(size_t size);
void dsd_staged_text_test_set_alloc(dsd_staged_text_test_alloc_fn alloc);

/* The buffering mode (_IOFBF, _IOLBF, _IONBF) the retained text logs (the P25 SM log, the frame log) open with; -1
   restores line buffering. A fully buffered mode stands in for Windows, where _IOLBF buffers fully. */
void dsd_staged_text_test_set_log_buffer_mode(int mode);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_TEST_SUPPORT_H_ */
