// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The form of a saved system, and of what is set for all of them. See systems_menu.h. */

#include <curses.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_editor.h>
#include <dsd-neo/app_control/library_systems.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stddef.h>
#include <stdlib.h>

#include "csv_picker.h"
#include "menu_prompts.h"
#include "rr_shared_library.h"
#include "systems_menu.h"
#include "ui_job.h"

/* The cells that a chooser needs besides its rows; those of a label; the rows behind the fields. */
enum { CHOOSER_CHROME = 6, LABEL_CELLS = 14, TITLE_ROWS = 8, ROWS_AFTER = 2, TITLE_MAX = 512 };

/* Where the bar is, besides on the field with that id. */
enum { ON_SAVE = -1, ON_MORE = -2 };

typedef struct {
    dsd_app_editor* editor;
    char uid[64];
    size_t row;                    /* that the list comes back to */
    char name[RR_SHARED_NAME_MAX]; /* "" for the form for all */
    int at;                        /* the field that was picked last, or one of those */
    int looked;                    /* its files were seen as they were when it was opened */
    dsd_app_editor_how how;
    dsd_app_editor_outcome outcome;
} SystemForm;

static const char k_failed[] = "That did not work. The log says why.";

#ifdef DSD_NEO_TEST_HOOKS
static int g_live_forms;

int
ui_systems_live_forms_for_test(void) {
    return g_live_forms;
}
#endif

static void form_show(SystemForm* f);

static void
form_free(void* user) {
    SystemForm* f = (SystemForm*)user;
    if (f == NULL) {
        return;
    }
    dsd_app_editor_free(f->editor);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_forms--;
#endif
    free(f);
}

static void
form_leave(SystemForm* f, int answered) {
    systems_reopen(f->uid, f->row, answered);
    form_free(f);
}

/* Says what the form has to say of the last change. */
static void
form_say(const SystemForm* f) {
    const char* said = dsd_app_editor_said(f->editor);
    ui_statusf("%s", said[0] != '\0' ? said : k_failed);
}

/* A question about the form, which goes on with @p done. Index 0 is safe for a stray Enter. */
static void
form_ask(SystemForm* f, const char* text, const char* const* items, int count, ui_chooser_done_fn done) {
    ui_chooser_start_owned(text, items, count, 0, done, f, form_free);
    ui_chooser_wrap_title(TITLE_ROWS);
}

static void
told_done(void* user, int sel) {
    (void)user;
    (void)sel;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f != NULL) {
        form_show(f);
    }
}

/* Say @p text in a chooser of its own: the status line under the form has room for a few words. */
static void
form_tell(SystemForm* f, const char* text) {
    static const char* const items[] = {"Go on editing"};
    form_ask(f, text, items, 1, told_done);
}

/* ---- Saving ---- */

static void save_done(void* job);

static void
save_run(void* job) {
    SystemForm* f = (SystemForm*)job;
    f->outcome = dsd_app_editor_save(f->editor, f->how);
}

static void
form_save(SystemForm* f, dsd_app_editor_how how) {
    static const UiJobKind kind = {save_run, save_done, form_free};
    f->how = how;
    f->at = ON_SAVE;
    ui_statusf("Saving...");
    if (ui_job_start(&kind, f) != 0) {
        ui_statusf("Out of memory");
        form_show(f);
    }
}

static void
theirs_done(void* user, int sel) {
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel == 1 && !dsd_app_editor_take_theirs(f->editor)) {
        form_say(f);
    }
    form_show(f);
}

static void
clash_done(void* user, int sel) {
    static const char* const items[] = {"Cancel", "Open theirs"};
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel == 1) {
        form_ask(f, "Open what the other program saved? What you changed here is lost.", items, 2, theirs_done);
    } else if (sel == 2) {
        form_save(f, DSD_APP_EDITOR_MINE);
    } else {
        form_show(f);
    }
}

static void
gone_done(void* user, int sel) {
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel == 1) {
        form_save(f, DSD_APP_EDITOR_AS_NEW);
    } else if (sel == 2) {
        form_leave(f, 0);
    } else {
        form_show(f);
    }
}

static void
save_done(void* job) {
    static const char* const clash[] = {"Go on editing", "Open theirs", "Save mine anyway"};
    static const char* const gone[] = {"Go on editing", "Save as a new one", "Discard"};
    SystemForm* f = (SystemForm*)job;
    ui_statusf("%s", "");
    switch (f->outcome) {
        case DSD_APP_EDITOR_SAVED:
            ui_statusf("Saved. It counts from the next start on.");
            systems_forget_line();
            form_leave(f, 1);
            break;
        case DSD_APP_EDITOR_CLASH: form_ask(f, dsd_app_editor_said(f->editor), clash, 3, clash_done); break;
        case DSD_APP_EDITOR_UNCERTAIN: form_tell(f, dsd_app_editor_said(f->editor)); break;
        case DSD_APP_EDITOR_GONE: form_ask(f, "Another program removed this system.", gone, 3, gone_done); break;
        default:
            form_tell(f, dsd_app_editor_said(f->editor)[0] != '\0' ? dsd_app_editor_said(f->editor) : k_failed);
            break;
    }
}

/* ---- One field ---- */

static const dsd_app_editor_field*
field_at(const SystemForm* f) {
    for (size_t i = 0; i < dsd_app_editor_count(f->editor); i++) {
        const dsd_app_editor_field* field = dsd_app_editor_field_at(f->editor, i);
        if (field->id == f->at) {
            return field;
        }
    }
    return NULL;
}

static void field_type(SystemForm* f, const char* text);

static void
typed_done(void* user, const char* text) {
    (void)user;
    const int refused = ui_prompt_whole_refusal();
    SystemForm* f = (SystemForm*)ui_prompt_take_context();
    if (f == NULL) {
        return;
    }
    const dsd_app_editor_field* field = field_at(f);
    const int stays = text == NULL || field == NULL;
    if (refused != UI_PROMPT_WHOLE_SENT) {
        form_tell(f, refused == UI_PROMPT_WHOLE_TOO_LONG
                         ? "That is longer than can be typed here. The field stays as it was."
                         : "Only plain letters, digits and signs can be typed here. The field stays as it was.");
    } else if (!stays && !dsd_app_editor_set(f->editor, f->at, text)) {
        form_say(f);
        field_type(f, text);
    } else {
        form_show(f);
    }
}

/* Ask for the text of the picked field, beginning with @p text. */
static void
field_type(SystemForm* f, const char* text) {
    ui_prompt_open_whole_owned(field_at(f)->ask, text, DSD_APP_FIELD_TEXT_MAX, typed_done, f, form_free);
}

static void
hidden_done(void* user, int sel) {
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel == 1) {
        field_type(f, "");
        return;
    }
    if (sel == 2 && !dsd_app_editor_take_away(f->editor, f->at)) {
        form_tell(f, dsd_app_editor_said(f->editor));
    } else {
        form_show(f);
    }
}

static void
choice_done(void* user, int sel) {
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel >= 0 && !dsd_app_editor_choose(f->editor, (size_t)sel)) {
        form_say(f);
    }
    form_show(f);
}

static void
field_choose(SystemForm* f, const char* ask) {
    size_t current = 0U;
    const size_t count = dsd_app_editor_choices(f->editor, f->at, &current);
    const char** items = (const char**)calloc(count + 1U, sizeof *items);
    if (count == 0U || items == NULL) {
        ui_statusf("Out of memory");
        form_show(f);
    } else {
        for (size_t i = 0; i < count; i++) {
            items[i] = dsd_app_editor_choice(f->editor, i);
        }
        ui_chooser_start_owned(ask, items, (int)count, (int)current, choice_done, f, form_free);
        ui_chooser_wrap_title(TITLE_ROWS);
    }
    free((void*)items);
}

static void
file_done(void* user, int picked, const dsd_app_import_entry* entry) {
    SystemForm* f = (SystemForm*)user;
    if (picked && !dsd_app_editor_pick(f->editor, f->at, entry)) {
        form_say(f);
    }
    form_show(f);
}

static void
field_open(SystemForm* f, const dsd_app_editor_field* field) {
    static const char* const hidden[] = {"Leave it as it is", "Type it anew...", "Take it away"};
    f->at = field->id;
    if (field->edit == DSD_APP_FIELD_CHOICE) {
        field_choose(f, field->ask);
    } else if (field->edit == DSD_APP_FIELD_FILE) {
        const UiCsvPickerRequest request = {field->file_kind, field->ask, NULL, 0U, NULL, f, file_done, form_free};
        ui_csv_shared_picker_open(&request);
    } else if (field->edit == DSD_APP_FIELD_LOCKED) {
        form_tell(f, field->ask);
    } else if (field->is_hidden) {
        form_ask(f, field->ask, hidden, 3, hidden_done);
    } else {
        field_type(f, field->text);
    }
}

/* ---- The form ---- */

static void
discard_done(void* user, int sel) {
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    if (sel == 1) {
        form_leave(f, 0);
    } else {
        form_show(f);
    }
}

static void
form_done(void* user, int sel) {
    static const char* const items[] = {"Go on editing", "Discard"};
    (void)user;
    SystemForm* f = (SystemForm*)ui_chooser_take_context();
    if (f == NULL) {
        return;
    }
    const size_t count = dsd_app_editor_count(f->editor);
    if (sel < 0) {
        if (dsd_app_editor_changed(f->editor)) {
            form_ask(f, "Discard what you changed?", items, 2, discard_done);
        } else {
            form_leave(f, 0);
        }
    } else if ((size_t)sel < count) {
        ui_statusf("%s", "");
        field_open(f, dsd_app_editor_field_at(f->editor, (size_t)sel));
    } else if ((size_t)sel == count) {
        form_save(f, DSD_APP_EDITOR_ASK);
    } else {
        f->at = ON_MORE;
        form_tell(f, f->name[0] != '\0' ? "In the desktop window: place, avoided sites, roaming, DMR channels, Airspy "
                                          "settings, recordings, new keys and profiles."
                                        : "The desktop window has the other settings for all systems.");
    }
}

/* Show the form, with the bar where it was. */
static void
form_show(SystemForm* f) {
    const size_t count = dsd_app_editor_count(f->editor);
    char (*texts)[RR_SHARED_NAME_MAX] = (char (*)[RR_SHARED_NAME_MAX])calloc(count + 1U, sizeof *texts);
    const char** items = (const char**)calloc(count + ROWS_AFTER, sizeof *items);
    if (texts == NULL || items == NULL) {
        ui_statusf("Out of memory");
        form_leave(f, 1);
    } else {
        const int cols = COLS - CHOOSER_CHROME - LABEL_CELLS - 2;
        size_t bar = f->at == ON_MORE ? count + 1U : count;
        for (size_t i = 0; i < count; i++) {
            const dsd_app_editor_field* field = dsd_app_editor_field_at(f->editor, i);
            char value[RR_SHARED_NAME_MAX];
            systems_put_cells(field->value, cols > LABEL_CELLS ? cols : LABEL_CELLS, 0, value, sizeof value);
            (void)DSD_SNPRINTF(texts[i], sizeof texts[i], "%-*s  %s", LABEL_CELLS, field->label, value);
            items[i] = texts[i];
            bar = field->id == f->at ? i : bar;
        }
        items[count] = "Save";
        items[count + 1U] = "More in the desktop window";
        ui_chooser_start_owned(f->name[0] != '\0' ? f->name : "For all systems", items, (int)count + ROWS_AFTER,
                               (int)bar, form_done, f, form_free);
    }
    free(texts);
    free((void*)items);
}

static void
look_run(void* job) {
    SystemForm* f = (SystemForm*)job;
    f->looked = dsd_app_editor_look(f->editor);
}

static void
look_done(void* job) {
    SystemForm* f = (SystemForm*)job;
    ui_statusf("%s", "");
    if (f->looked) {
        form_show(f);
    } else {
        ui_statusf("Out of memory");
        form_leave(f, 1);
    }
}

void
systems_edit(const dsd_app_systems* systems, size_t index, const char* name) {
    static const UiJobKind look = {look_run, look_done, form_free};
    const int for_all = index >= dsd_app_systems_count(systems);
    const size_t row = for_all ? SYSTEMS_FOR_ALL : index;
    const char* const uid = for_all ? "" : dsd_app_systems_row(systems, index)->uid;
    SystemForm* f = (SystemForm*)calloc(1U, sizeof *f);
#ifdef DSD_NEO_TEST_HOOKS
    g_live_forms += f != NULL ? 1 : 0;
#endif
    if (f != NULL) {
        f->editor = for_all ? dsd_app_editor_new_for_all(systems) : dsd_app_editor_new(systems, index);
        f->row = row;
        (void)DSD_SNPRINTF(f->uid, sizeof f->uid, "%s", uid);
        (void)DSD_SNPRINTF(f->name, sizeof f->name, "%s", name);
    }
    if (f == NULL || f->editor == NULL || ui_job_start(&look, f) != 0) {
        ui_statusf("%s", f != NULL && f->editor == NULL && for_all
                             ? "What is set for all systems cannot be read. See to it in the desktop window."
                             : "Out of memory");
        form_free(f);
        systems_reopen(uid, row, 1);
    }
}
