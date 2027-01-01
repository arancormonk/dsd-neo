// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The saved systems of the shared library (<dsd-neo/app_control/library.h>, C++) for the terminal, which is C:
 * the list, the line that starts one, and the removal.
 *
 *     systems = dsd_app_systems_new();
 *     dsd_app_systems_read(systems);                  then the list, with dsd_app_systems_row()
 *     dsd_app_systems_ask(systems, i, name);          then the question, with what dsd_app_systems_said() says
 *     dsd_app_systems_remove(systems, i, name);       ASK again: another scan list needs it, so the question comes again
 *     dsd_app_systems_free(systems);
 *
 * Reading, asking and removing wait for other programs and for the disk: on a thread that may, never on the one that
 * draws or the one that decodes. A list belongs to one thread at a time. No text here has a key in it.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_SYSTEMS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_SYSTEMS_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_app_systems dsd_app_systems;

/** A saved system as a start would run it now, with the receiver that is set for all systems in the place of its own.
 * UTF-8 texts, good until the next dsd_app_systems_read(). */
typedef struct {
    const char* uid;       /**< its id, the same in every reading */
    const char* name;      /**< what the user calls it; "" when it has no name */
    const char* mode;      /**< "P25"; "custom" for decode options that the editors do not offer */
    const char* frequency; /**< in MHz as it was typed; "" for an input that is not tuned, or that options choose */
    const char* receiver;  /**< "USB 00000001", "RTL-TCP 192.0.2.1:1234", a recording's file name; "by its options";
                                "not known" when what is set for all systems cannot be read, or for an address or a
                                serial that no start takes */
    const char* apart;     /**< behind its name where another system has the same one: its own receiver, "from the
                                terminal", or both with a comma; "" when neither tells them apart */
    int64_t last_heard;    /**< seconds since the Unix epoch; 0 for never */
} dsd_app_system_row;

/** What came of a question or a removal. */
typedef enum {
    /** Nothing was changed. dsd_app_systems_said() says which scan lists need the system; "" when none does. */
    DSD_APP_SYSTEMS_ASK = 0,
    DSD_APP_SYSTEMS_REMOVED,
    /** dsd_app_systems_said() says why not. */
    DSD_APP_SYSTEMS_REFUSED,
} dsd_app_systems_outcome;

/** @return NULL for too little memory. */
dsd_app_systems* dsd_app_systems_new(void);

/** @brief Forget @p systems (NULL is nothing). */
void dsd_app_systems_free(dsd_app_systems* systems);

/** @brief Read the saved systems, in their order.
 * @return 1; 0 when there is no list, and dsd_app_systems_said() says why. It also says so when only a part of them
 *         could be read, which is listed then; else it is "". */
int dsd_app_systems_read(dsd_app_systems* systems);

size_t dsd_app_systems_count(const dsd_app_systems* systems);

/** @brief The system @p index, below the count. */
const dsd_app_system_row* dsd_app_systems_row(const dsd_app_systems* systems, size_t index);

/**
 * @brief The command line that starts the system @p index: `dsd-neo --system "County - Site A"`.
 *
 * It can be pasted into any shell, and means this system alone: a name that has other than letters A to Z, digits, blanks
 * and hyphens, that is longer than 60 letters, or that is the name or the id of anything else in the library, whatever
 * the case of its letters, gives its id instead: `system:<id>`.
 */
const char* dsd_app_systems_start_line(const dsd_app_systems* systems, size_t index);

/** @brief Find out which scan lists need the system @p index, for the question before it is removed.
 * @param name What a sentence calls it. */
dsd_app_systems_outcome dsd_app_systems_ask(dsd_app_systems* systems, size_t index, const char* name);

/** @brief Remove it, if no scan list needs it but those that the last answer DSD_APP_SYSTEMS_ASK told of, and if it is
 * what was listed. Its imported files stay. */
dsd_app_systems_outcome dsd_app_systems_remove(dsd_app_systems* systems, size_t index, const char* name);

/** @brief The sentence of the last answer; "" when there is nothing to say. */
const char* dsd_app_systems_said(const dsd_app_systems* systems);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_SYSTEMS_H_ */
