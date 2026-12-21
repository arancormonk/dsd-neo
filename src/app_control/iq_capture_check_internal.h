// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #940: dsd_app_iq_capture_inspect() with a call between its bounded check of the sidecar and the replay
 * reader's own reads of it, where the writer can replace the file. Tests reach it to replace the sidecar there.
 */

#ifndef DSD_NEO_SRC_APP_CONTROL_IQ_CAPTURE_CHECK_INTERNAL_H_
#define DSD_NEO_SRC_APP_CONTROL_IQ_CAPTURE_CHECK_INTERNAL_H_

#include <dsd-neo/app_control/iq_capture_check.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called with @p ctx once the bounded check passed, before the replay reader opens the sidecar again. */
typedef void (*dsd_app_iq_capture_between_fn)(void* ctx);

int dsd_app_iq_capture_inspect_between(const char* sidecar_path, const char* data_name, uint64_t max_sidecar_bytes,
                                       dsd_app_iq_capture_info* out, dsd_app_iq_capture_between_fn between, void* ctx);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_APP_CONTROL_IQ_CAPTURE_CHECK_INTERNAL_H_ */
