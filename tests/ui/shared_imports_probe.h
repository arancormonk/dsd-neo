// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What the file system of the test's folder can do, for UI_QT_SHARED_IMPORTS. */
#ifndef DSD_NEO_TESTS_UI_SHARED_IMPORTS_PROBE_H
#define DSD_NEO_TESTS_UI_SHARED_IMPORTS_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

/** Whether files in @p folder can be locked against other programs. */
int shared_imports_has_locks(const char* folder);
/** Makes the link @p name to the folder @p target; 0 when there can be none. */
int shared_imports_link(const char* target, const char* name);
/** Removes the link @p name, never what it leads to. */
void shared_imports_unlink(const char* name);
/** Has $DSD_TEST_FOLDER in a stored path stand for @p folder, which can hold a "$" itself: it is expanded once. Not "~":
 * on macOS Qt's test mode finds its folders by the user's own home. 0 when it worked. */
int shared_imports_name_folder(const char* folder);
/** Says what is left out. @return CTest's code for that. */
int shared_imports_not_checked(const char* what);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_UI_SHARED_IMPORTS_PROBE_H */
