// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The loaded mbelib-neo's release against the one this build needs.
 *
 * The shared library keeps one SONAME through its 2.x releases, so a build made against the release it needs can
 * load an older one. That library refuses a result with a flag it does not know (MBE_PROCESS_FLAG_SOFT_REJECTED,
 * from 2.6.16), so a saved frame marked as rejected by a soft-decision decoder plays silent on replay (one a hard
 * D-STAR decode rejected carries a flag older releases know, and repeats). The start says so once.
 */

#ifndef DSD_NEO_RUNTIME_BOOTSTRAP_MBE_RELEASE_H
#define DSD_NEO_RUNTIME_BOOTSTRAP_MBE_RELEASE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 1 when @p loaded names a release older than @p minimum, each read as its leading `major.minor[.patch]`
 * numbers (a missing patch is 0; whatever follows them is ignored). 0 when it names that release or a newer one, and
 * when either string is NULL or does not start with `major.minor`: a version that cannot be read is not called old.
 */
int dsd_mbe_release_older(const char* loaded, const char* minimum);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_RUNTIME_BOOTSTRAP_MBE_RELEASE_H */
