// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A form for one saved system of the shared library (<dsd-neo/app_control/library.h>, C++), or for what is set for
 * all of them, for the terminal, which is C: its fields, their checks, and the save.
 *
 *     editor = dsd_app_editor_new(systems, i);
 *     dsd_app_editor_look(editor);                    then the fields, with dsd_app_editor_field_at()
 *     dsd_app_editor_set(), _choose(), _pick(),
 *     _take_away()        0: dsd_app_editor_said() says why not
 *     dsd_app_editor_save(editor, how);               CLASH and GONE are questions: the same again with another @p how
 *     dsd_app_editor_free(editor);
 *
 * Only dsd_app_editor_look() and dsd_app_editor_save() wait for other programs and for the disk: they belong on a thread
 * that may. A form belongs
 * to one thread at a time. No text here has a key in it.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_EDITOR_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_EDITOR_H_

#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_systems.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_app_editor dsd_app_editor;

/** How the user changes a field. */
typedef enum {
    DSD_APP_FIELD_TEXT = 0, /**< a text, which dsd_app_editor_set() takes */
    DSD_APP_FIELD_CHOICE,   /**< one of dsd_app_editor_choice() */
    DSD_APP_FIELD_FILE,     /**< one of the imports of the kind @c file_kind, or none */
    DSD_APP_FIELD_LOCKED,   /**< not here: @c ask says why */
} dsd_app_field_edit;

/** Room for the text of a field, terminator included. */
#define DSD_APP_FIELD_TEXT_MAX 256

/** A field as the form has it now. Good until the next call that changes the form. */
typedef struct {
    int id; /**< the same for the same field, whichever others the form shows */
    dsd_app_field_edit edit;
    const char* label; /**< "Frequency" */
    const char* value; /**< "851.0125 MHz"; options without their values, which can be keys */
    const char* ask;   /**< the title of its prompt or chooser, or a sentence */
    const char* text;  /**< what a prompt begins with */
    int is_hidden;     /**< it has a text that is not shown, as it can hold a key or a password: another one takes its
                                place, or the user takes it away */
    const char* file_kind; /**< of an import record: "group", "chan", "iden", "src" */
} dsd_app_editor_field;

/** @brief A form for the system @p index of @p systems as it was listed.
 * @return NULL for too little memory. */
dsd_app_editor* dsd_app_editor_new(const dsd_app_systems* systems, size_t index);

/** @brief A form for what is set for all systems, as it was read with the list.
 * @return NULL for too little memory, or when it could not be read whole. */
dsd_app_editor* dsd_app_editor_new_for_all(const dsd_app_systems* systems);

/** @brief See what the files are now that the system names, for DSD_APP_EDITOR_AS_NEW: an import that takes the place of one
 * of them later does not go in with it. Files elsewhere are the user's own, and not looked at.
 * @return 0 for too little memory. */
int dsd_app_editor_look(dsd_app_editor* editor);

/** @brief Forget @p editor (NULL is nothing). */
void dsd_app_editor_free(dsd_app_editor* editor);

size_t dsd_app_editor_count(const dsd_app_editor* editor);
const dsd_app_editor_field* dsd_app_editor_field_at(const dsd_app_editor* editor, size_t index);

/** @brief The choices of the field @p id.
 * @param current Receives the one that it has. */
size_t dsd_app_editor_choices(dsd_app_editor* editor, int id, size_t* current);

/** @brief One of those that were asked for last. */
const char* dsd_app_editor_choice(const dsd_app_editor* editor, size_t choice);

/* Each changes the form alone. 0: nothing was changed, and dsd_app_editor_said() says why. */

/** @param text What was typed, whole. One that the field has already changes nothing, and one that it was opened with brings
 * back what is stored; in the place of a hidden text only blanks change nothing. */
int dsd_app_editor_set(dsd_app_editor* editor, int id, const char* text);

/** @brief Empty a field whose text is hidden. */
int dsd_app_editor_take_away(dsd_app_editor* editor, int id);
int dsd_app_editor_choose(dsd_app_editor* editor, size_t choice);
/** @param entry As it was listed; NULL for none. */
int dsd_app_editor_pick(dsd_app_editor* editor, int id, const dsd_app_import_entry* entry);

/** @brief Whether the form says something else than what was opened. */
int dsd_app_editor_changed(const dsd_app_editor* editor);

/** What to do with what another program did meanwhile. */
typedef enum {
    DSD_APP_EDITOR_ASK = 0, /**< nothing is saved over it */
    DSD_APP_EDITOR_MINE, /**< after CLASH: the fields that were changed here go over theirs, all else stays theirs. What
                                 another program changed of them since is a CLASH again */
    DSD_APP_EDITOR_AS_NEW, /**< after GONE: it is added again, with its id */
} dsd_app_editor_how;

typedef enum {
    DSD_APP_EDITOR_SAVED = 0,
    DSD_APP_EDITOR_REFUSED, /**< nothing was saved: dsd_app_editor_said() */
    DSD_APP_EDITOR_CLASH,   /**< nothing was saved: another program changed what was changed here */
    DSD_APP_EDITOR_UNCERTAIN, /**< nobody can tell whether it was saved: dsd_app_editor_said(). The next save looks first */
    DSD_APP_EDITOR_GONE,      /**< nothing was saved: another program removed the system */
} dsd_app_editor_outcome;

dsd_app_editor_outcome dsd_app_editor_save(dsd_app_editor* editor, dsd_app_editor_how how);

/** @brief After CLASH: the form begins again with what is stored now. What was changed here is gone. */
int dsd_app_editor_take_theirs(dsd_app_editor* editor);

/** @brief The sentence of the last answer; "" when there is nothing to say. */
const char* dsd_app_editor_said(const dsd_app_editor* editor);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_EDITOR_H_ */
