// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_* when something goes wrong half way: the program is stopped before each step of a save,
 * each step fails, and each allocation does. What is stored is the state before or the one after, whole. */

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_editor.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_systems.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "stored_record_checks.h"

/* Where this program can replace operator new. Not with MSVC, whose debug containers allocate where they may not throw,
   and not under the thread sanitizer, which with Clang links operators of its own into the program. */
#if defined(_MSC_VER) || defined(__SANITIZE_THREAD__)
#define REPLACES_NEW 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REPLACES_NEW 0
#endif
#endif
#ifndef REPLACES_NEW
#define REPLACES_NEW 1
#endif

#if REPLACES_NEW
namespace {
/* How many more allocations succeed; -1 for all. */
long g_successful = -1;
bool g_failed;
} // namespace

/* Never inlined: seen from a caller, free() for what some other operator new gave would look like a mistake. */
#define REPLACED_OPERATOR __attribute__((noinline))

/* The one that std::stable_sort() asks, which does without. */
REPLACED_OPERATOR void*
operator new(std::size_t size, const std::nothrow_t& /*nothrow*/) noexcept {
    void* const storage = g_successful == 0 ? nullptr : std::malloc(size > 0 ? size : 1);
    if (storage == nullptr) {
        g_failed = true;
    } else if (g_successful > 0) {
        --g_successful;
    }
    return storage;
}

REPLACED_OPERATOR void*
operator new(std::size_t size) {
    void* const storage = operator new(size, std::nothrow);
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    return storage;
}

REPLACED_OPERATOR void
operator delete(void* storage) noexcept {
    std::free(storage);
}

REPLACED_OPERATOR void
operator delete(void* storage, std::size_t /*size*/) noexcept {
    std::free(storage);
}

REPLACED_OPERATOR void
operator delete(void* storage, const std::nothrow_t& /*nothrow*/) noexcept {
    std::free(storage);
}
#endif

namespace library_checks {

namespace {

const char* const kOld = R"([{"name":"old","uid":"0a0b0c0d-0000-4000-8000-000000000001"}])";
const char* const kNew = R"([{"name":"new","uid":"0a0b0c0d-0000-4000-8000-000000000001"}])";
/* The same record in a file that is damaged. */
const char* const kDamaged = R"([{"name":"old","uid":"0a0b0c0d-0000-4000-8000-000000000001"},7])";
const char* const kEdit = R"({"name":"new"})";

std::string
kept_file() {
    return store_file(Store::Systems) + ".unreadable-1";
}

void
start_with(const char* before) {
    put_text(store_file(Store::Systems), before);
    (void)dsd_remove_file(kept_file().c_str());
}

Saved
edit(Library* library) {
    const Row* const opened = library->find(Store::Systems, wide(kSystem));
    CHECK(opened != nullptr);
    return library->save(Store::Systems, *opened, fields(kEdit));
}

/* The files after an edit that may have gone wrong are those before it or those after it; what was damaged is kept
   before it goes. @return Whether it is done. */
bool
check_whole(const std::string& before) {
    const std::string now = text_at(store_file(Store::Systems));
    CHECK(now == before || now == kNew);
    CHECK(before != kDamaged || now == before || text_at(kept_file()) == before);
    CHECK(!is_there(kept_file()) || text_at(kept_file()) == before);
    return now == kNew;
}

/* ---- Stopped ---- */

/* The exit code of a program that was stopped before @p step. */
int
code_of(FileStep step) {
    return kStopped + static_cast<int>(step);
}

/* The part that makes the edit, and is stopped before the step with the number @p word. */
int
edit_until(const std::string& word) {
    const int last = std::stoi(word);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Steps steps([last](FileStep step, int number) {
        if (number == last) {
            std::_Exit(code_of(step));
        }
        return StepFate::Go;
    });
    CHECK(edit(&library).status == Status::Ok);
    return 0;
}

/* The next program, which finds one state or the other and can go on. */
int
go_on() {
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    CHECK(files_named(".tmp.") == 0);
    CHECK(library.rows(Store::Systems).size() == 1);
    CHECK(edit(&library).status == Status::Ok);
    CHECK(text_at(store_file(Store::Systems)) == kNew);
    return 0;
}

int
stop_at_each_step(const char* before) {
    make_library();
    int number = 0;
    int stopped = 0;
    bool seen[2] = {false, false};
    do {
        start_with(before);
        stopped = run_part("edit-until", std::to_string(number++));
        const bool done = check_whole(before);
        seen[done ? 1 : 0] = true;
        CHECK(stopped == 0 || stopped >= kStopped);
        const bool after = stopped == 0 || stopped == code_of(FileStep::Done);
        const bool either = stopped == code_of(FileStep::SyncFolder);
        if (before == std::string(kDamaged)) {
            /* The note of it is put in place first and, with the name of the copy, last, in the same steps. */
            CHECK(done ? after || either || stopped == code_of(FileStep::Replace) : !after);
        } else {
            CHECK(done == (after || either));
        }
        library_folder_await_slots();
        CHECK(run_part("go-on", "") == 0);
        library_folder_await_slots();
    } while (stopped != 0);
    CHECK(seen[0] && seen[1] && number > 8);
    return 0;
}

/* ---- Failing ---- */

/* The edit with the step @p number failing as @p fate says. @return Whether there was such a step. */
bool
fail_step(const char* before, int number, StepFate fate) {
    start_with(before);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    FileStep failed = FileStep::Done;
    int replaced = 0;
    Saved saved;
    int count = 0;
    {
        const Steps steps([&](FileStep step, int at) {
            if (at != number) {
                replaced += at < number && step == FileStep::Replace ? 1 : 0;
                return StepFate::Go;
            }
            failed = step;
            errno = EIO;
            return step == FileStep::Close ? StepFate::DoneButFails : fate; /* a stream is gone either way */
        });
        saved = edit(&library);
        count = Steps::count();
    }
    const bool done = check_whole(before);
    CHECK(done == (saved.status == Status::Ok));
    CHECK(done || saved.status == Status::Failed || saved.status == Status::CannotRead);
    CHECK(files_named(".tmp.") == 0);
    /* The name of the copy of a damaged store comes into the note after that, and is for the user alone. */
    const bool of_name = before == std::string(kDamaged) && replaced == 2;
    if (failed == FileStep::Replace && !of_name) {
        CHECK(done == (fate == StepFate::DoneButFails)); /* done is done, whatever is reported */
    }
    CHECK(done || (failed != FileStep::SyncFolder && failed != FileStep::Lock && failed != FileStep::Locked));
    if (library.state(Store::Systems) != State::CannotRead) {
        CHECK(library.find(Store::Systems, wide(kSystem))->fields.at(u"name")
              == fields(done ? kEdit : R"({"name":"old"})").at(u"name"));
    }
    CHECK(library.load() == Status::Ok && edit(&library).status == Status::Ok);
    (void)check_whole(before);
    CHECK(text_at(store_file(Store::Systems)) == kNew);
    return number < count;
}

int
fail_each_step(const char* before) {
    make_library();
    share();
    for (const StepFate fate : {StepFate::Fail, StepFate::DoneButFails}) {
        int number = 0;
        while (fail_step(before, number, fate)) {
            ++number;
        }
        CHECK(number > 8);
    }
    return 0;
}

/* A rename that fails and nobody can tell whether it happened. */
void
check_unknown_rename() {
    start_with(kOld);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    bool renaming = false;
    {
        const Steps steps([&renaming](FileStep step, int /*number*/) {
            renaming = renaming || step == FileStep::Replace;
            errno = EIO;
            return renaming ? StepFate::Fail : StepFate::Go;
        });
        const Saved saved = edit(&library);
        CHECK(saved.status == Status::MaybeSaved && narrow(saved.uid) == kSystem);
    }
    CHECK(text_at(store_file(Store::Systems)) == kOld);
    CHECK(files_named("saved_systems.json.tmp.") == 1); /* what was to be saved is not thrown away */
    CHECK(library.load() == Status::Ok && edit(&library).status == Status::Ok);
}

using SystemsPtr = std::unique_ptr<dsd_app_systems, void (*)(dsd_app_systems*)>;
using FormPtr = std::unique_ptr<dsd_app_editor, void (*)(dsd_app_editor*)>;

/* The form of the first system, or with @p for_all of what is set for all. */
FormPtr
form_of(bool for_all) {
    const SystemsPtr systems(dsd_app_systems_new(), dsd_app_systems_free);
    CHECK(systems != nullptr && dsd_app_systems_read(systems.get()) == 1);
    FormPtr form(for_all ? dsd_app_editor_new_for_all(systems.get()) : dsd_app_editor_new(systems.get(), 0),
                 dsd_app_editor_free);
    CHECK(form != nullptr && dsd_app_editor_look(form.get()) == 1);
    return form;
}

const dsd_app_editor_field&
field_of(const FormPtr& form, const std::string& label) {
    for (std::size_t i = 0; i < dsd_app_editor_count(form.get()); ++i) {
        const dsd_app_editor_field* const field = dsd_app_editor_field_at(form.get(), i);
        if (field->label == label) {
            return *field;
        }
    }
    CHECK(false);
    return *dsd_app_editor_field_at(form.get(), 0);
}

void
choose(const FormPtr& form, const std::string& label, const std::string& text) {
    std::size_t current = 0;
    const std::size_t count = dsd_app_editor_choices(form.get(), field_of(form, label).id, &current);
    std::size_t at = 0;
    while (at < count && dsd_app_editor_choice(form.get(), at) != text) {
        ++at;
    }
    CHECK(at < count && dsd_app_editor_choose(form.get(), at) == 1);
}

/* A save that happens if @p happens, and of which nobody can tell. */
void
save_untold(const FormPtr& form, bool happens, dsd_app_editor_how how = DSD_APP_EDITOR_ASK) {
    bool renaming = false;
    const Steps steps([&renaming, happens](FileStep step, int /*number*/) {
        const bool is_it = step == FileStep::Replace && !renaming;
        renaming = renaming || is_it;
        errno = EIO;
        return is_it && happens ? StepFate::DoneButFails : renaming ? StepFate::Fail : StepFate::Go;
    });
    CHECK(dsd_app_editor_save(form.get(), how) == DSD_APP_EDITOR_UNCERTAIN);
}

bool
is_saved(const FormPtr& form) {
    return dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_SAVED;
}

bool
has_text(Store store, const std::string& text) {
    return text_at(store_file(store)).find(text) != std::string::npos;
}

/* The terminal's form says so of its own, and goes on from there. */
void
check_uncertain_form() {
    start_with(kOld);
    const FormPtr form = form_of(false);
    CHECK(dsd_app_editor_set(form.get(), 0, "new") == 1);
    save_untold(form, false);
    CHECK(dsd_app_editor_said(form.get())[0] != '\0' && dsd_app_editor_changed(form.get()) == 1);
    CHECK(is_saved(form));
}

/* What is set back after such a save is set back in the store as well, whether that save happened or not. */
void
check_set_back() {
    const char* const on = R"("recording/recordCalls":true)";
    start_with(kOld);
    for (const bool happens : {true, false}) {
        put_text(store_file(Store::Settings), "{}");
        FormPtr form = form_of(true);
        choose(form, "Record calls", "On");
        save_untold(form, happens);
        CHECK(has_text(Store::Settings, on) == happens);
        choose(form, "Record calls", "Off");
        CHECK(is_saved(form) && !has_text(Store::Settings, on));
        /* Left as it is, it is saved for certain. */
        form = form_of(true);
        choose(form, "Record calls", "On");
        save_untold(form, happens);
        CHECK(is_saved(form) && has_text(Store::Settings, on));
        /* Another program's is still one. */
        form = form_of(true);
        choose(form, "RTL bias tee", "On");
        save_untold(form, happens);
        put_text(store_file(Store::Settings),
                 R"({"receiver/choice":"{\"kind\":\"usb\",\"rtlSerial\":\"3\"}","tuner/biasTee":false})");
        CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_CLASH);
    }
}

/* The same of a system, with what follows from a field: a serial goes with the RTL-SDR and comes back with it. */
void
check_system_set_back() {
    const char* const usb = R"([{"name":"old","uid":"0a0b0c0d-0000-4000-8000-000000000001","sourceType":"usb",)"
                            R"("rtlSerial":"77","freqMhz":"851.5","decodeFlag":"-ft"}])";
    for (const bool happens : {true, false}) {
        start_with(usb);
        FormPtr form = form_of(false);
        choose(form, "Receiver", "Airspy");
        choose(form, "Heard groups", "Not remembered");
        CHECK(dsd_app_editor_set(form.get(), field_of(form, "Hang time").id, "9") == 1);
        save_untold(form, happens);
        CHECK(has_text(Store::Systems, "airspy") == happens && has_text(Store::Systems, R"("77")") != happens);
        choose(form, "Receiver", "RTL-SDR (USB)");
        choose(form, "Heard groups", "Remembered"); /* which no record has to say */
        CHECK(field_of(form, "Serial").value == std::string("77"));
        CHECK(dsd_app_editor_set(form.get(), field_of(form, "Hang time").id, "") == 1);
        CHECK(is_saved(form) && has_text(Store::Systems, R"("sourceType":"usb")"));
        CHECK(has_text(Store::Systems, R"("rtlSerial":"77")") && !has_text(Store::Systems, R"("9")"));
        CHECK(!has_text(Store::Systems, R"("rememberTalkgroups":false)"));
        /* One that is gone by then is told as that. */
        form = form_of(false);
        CHECK(dsd_app_editor_set(form.get(), field_of(form, "Hang time").id, "8") == 1);
        save_untold(form, happens);
        put_text(store_file(Store::Systems), "[]");
        CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_GONE);
        CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_AS_NEW) == DSD_APP_EDITOR_SAVED);
        CHECK(has_text(Store::Systems, R"("hangtime":"8")"));
    }
}

/* The receiver is @p before with the power off. The form makes it another one, and another program does the same with the
   power on, which is @p theirs. What nobody can tell of is not there then, though the receiver is. */
void
check_power_in_doubt(Store store, const std::string& before, const std::string& theirs, const std::string& off) {
    put_text(store_file(store), before);
    const FormPtr form = form_of(store == Store::Settings);
    CHECK(dsd_app_editor_set(form.get(), field_of(form, "Serial").id, "2") == 1);
    put_text(store_file(store), theirs);
    CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_CLASH);
    save_untold(form, false, DSD_APP_EDITOR_MINE);
    CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_CLASH && !has_text(store, off));
    CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_MINE) == DSD_APP_EDITOR_SAVED && has_text(store, off));
}

void
check_powers_in_doubt() {
    const std::string system = R"([{"name":"old","uid":"0a0b0c0d-0000-4000-8000-000000000001","sourceType":"usb",)"
                               R"("freqMhz":"851.5","rtlSerial":)";
    start_with(kOld);
    check_power_in_doubt(Store::Settings,
                         R"({"receiver/choice":"{\"kind\":\"usb\",\"rtlSerial\":\"1\"}","tuner/biasTee":false})",
                         R"({"receiver/choice":"{\"kind\":\"usb\",\"rtlSerial\":\"2\"}","tuner/biasTee":true})",
                         R"("tuner/biasTee":false)");
    check_power_in_doubt(Store::Systems, system + R"("1","biasTee":0}])", system + R"("2","biasTee":1}])",
                         R"("biasTee":0)");
}

/* What cannot be found after such a save is gone only where all could be read, and in the same library. */
void
check_not_found() {
    const std::string mark = std::string(library_folder_config()) + "/library/mark";
    const std::string was = text_at(mark);
    for (const bool replaced : {false, true}) {
        start_with(kOld);
        const FormPtr form = form_of(false);
        choose(form, "Heard groups", "Not remembered");
        save_untold(form, false);
        put_text(store_file(Store::Systems), replaced ? "[]" : "[7]");
        put_text(mark, replaced ? "0b0c0d0e0b0c0d0e0b0c0d0e0b0c0d0e" : was);
        CHECK(dsd_app_editor_save(form.get(), DSD_APP_EDITOR_ASK) == DSD_APP_EDITOR_REFUSED);
        CHECK(dsd_app_editor_said(form.get())[0] != '\0');
        put_text(mark, was);
    }
}

/* Only what was in such a save is in doubt: a name that was missing can be missing again. */
void
check_other_field() {
    start_with(R"([{"uid":"0a0b0c0d-0000-4000-8000-000000000001","sourceType":"usb"}])");
    const FormPtr form = form_of(false);
    choose(form, "Heard groups", "Not remembered");
    save_untold(form, false);
    const int name = field_of(form, "Name").id;
    CHECK(dsd_app_editor_set(form.get(), name, "new") == 1 && dsd_app_editor_set(form.get(), name, "") == 1);
    CHECK(is_saved(form) && !has_text(Store::Systems, "name"));
}

/* One that fails where nothing was before, and still nothing is: that is not saved, and what was to be is thrown away. */
void
check_rename_to_nothing() {
    CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const int before = files_named(".tmp.");
    const Steps steps([](FileStep step, int /*number*/) {
        errno = EIO;
        return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
    });
    CHECK(library.add(Store::Systems, record(kMark, kSystem, "{}")).status == Status::Failed);
    CHECK(files_named(".tmp.") == before && !is_there(store_file(Store::Systems)));
}

/* The name a file had before it was put in place is free, and what somebody else puts there is not touched. */
void
check_name_given_up() {
    start_with(kOld);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        static std::string written;
        if (step == FileStep::Write) {
            written = path;
        } else if (step == FileStep::SyncFolder) {
            put_text(written, "somebody else's");
        }
        return StepFate::Go;
    });
    const Status status = edit(&library).status;
    dsd_library::step_hook_for_test(nullptr);
    CHECK(status == Status::Ok && files_named(".tmp.") == 2); /* and the one of check_unknown_rename() */
}

/* What the stopped clock says after a save that was refused @p error again and again with @p wait_ms to go: a pause is
   never longer than what is left, and after the last one nothing is tried any more. */
void
check_pauses(unsigned wait_ms, int pauses) {
    start_with(kOld);
    Library library(wait_ms);
    CHECK(library.load() == Status::Ok);
    int tries = 0;
    library_folder_stop_clock(1);
    {
        const Steps steps([&tries](FileStep step, int /*number*/) {
            tries += step == FileStep::Replace ? 1 : 0;
            errno = EBUSY;
            return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
        });
        CHECK(edit(&library).status == Status::Failed);
    }
    std::uint64_t slept = 0;
    CHECK(library_folder_sleeps(&slept) == pauses);
    CHECK(slept == (pauses == 0 ? 0 : std::uint64_t{wait_ms} * 1000000));
    CHECK(tries == (pauses == 0 ? 1 : pauses));
    library_folder_stop_clock(0);
}

/* A rename that is refused because somebody has the file open is tried again, any other is not. */
void
check_open_elsewhere() {
    const auto edit_with = [](unsigned wait_ms, int error, int refusals) {
        start_with(kOld);
        Library library(wait_ms);
        CHECK(library.load() == Status::Ok);
        int tries = 0;
        const Steps steps([&](FileStep step, int /*number*/) {
            if (step != FileStep::Replace) {
                return StepFate::Go;
            }
            ++tries;
            errno = error;
            return tries <= refusals ? StepFate::Fail : StepFate::Go;
        });
        const Status status = edit(&library).status;
        CHECK(status == (text_at(store_file(Store::Systems)) == kNew ? Status::Ok : Status::Failed));
        return tries;
    };
    CHECK(edit_with(kPatientMs, EBUSY, 3) == 4);
    CHECK(edit_with(kPatientMs, EROFS, 1) == 1 && text_at(store_file(Store::Systems)) == kOld);
}

/* ---- Too little memory ---- */

#if REPLACES_NEW
/* Runs @p work with the first allocation failing, then the second and so on, until none fails any more; @p check
   after each. */
template <typename Prepare, typename Work, typename Check>
void
with_each_failure(const Prepare& prepare, const Work& work, const Check& check) {
    long successful = 0;
    bool failed = false;
    do {
        prepare();
        g_failed = false;
        g_successful = successful++;
        work();
        g_successful = -1;
        failed = g_failed;
        check(failed);
    } while (failed);
    CHECK(successful > 10);
}

void
check_load_memory(Library* library) {
    Status status = Status::Ok;
    with_each_failure([] { start_with(kOld); }, [&] { status = library->load(); },
                      [&](bool failed) {
                          CHECK(failed || status == Status::Ok);
                          CHECK(status == Status::Ok || status == Status::CannotRead);
                          for (const Store store : {Store::Systems, Store::ScanLists, Store::Settings}) {
                              const std::size_t count = store == Store::ScanLists ? 0 : 1;
                              CHECK(library->state(store) == State::CannotRead ? library->rows(store).empty()
                                                                               : library->rows(store).size() == count);
                          }
                      });
}

/* What @p work, a change, leaves behind: all of it done or nothing. @p count is how many records there are then. */
template <typename Work>
void
check_change_memory(Library* library, const char* before, std::size_t count, const Work& work) {
    Saved saved;
    Row opened;
    with_each_failure(
        [&] {
            start_with(before);
            CHECK(library->load() == Status::Ok);
            opened = *library->find(Store::Systems, wide(kSystem));
        },
        [&] { saved = work(opened); },
        [&](bool failed) {
            const bool done = text_at(store_file(Store::Systems)) != before;
            CHECK(failed || saved.status == Status::Ok);
            CHECK(done == (saved.status == Status::Ok));
            CHECK(done || saved.status == Status::Failed || saved.status == Status::CannotRead);
            CHECK(before != kDamaged || (done ? text_at(kept_file()) == before : files_named("unreadable") == 0));
            CHECK(files_named(".tmp.") == 0);
            CHECK(library->state(Store::Systems) == State::CannotRead
                  || library->rows(Store::Systems).size() == (done ? count : 1));
        });
}

/* Going on without what was lost is done or not, and what is known of it then is what is stored. */
void
check_accept_memory(Library* library) {
    Saved saved;
    dsd_library::Damage shown;
    with_each_failure(
        [&] {
            start_with(kDamaged);
            CHECK(library->load() == Status::Ok);
            shown = library->damage();
        },
        [&] { saved = library->accept(shown); },
        [&](bool failed) {
            CHECK(failed || saved.status == Status::Ok);
            const bool is_known = library->reading() == Status::Ok;
            const dsd_library::Damage damage = library->damage();
            Library now(kPatientMs);
            CHECK(now.load() == Status::Ok && now.damage().empty() == (saved.status == Status::Ok));
            CHECK(!is_known || damage == now.damage());
        });
}

/* An import goes whole or stays whole, and the answer says whether somebody has let go of it. */
void
check_removal_memory(Library* library) {
    const std::string path = import_file("a.csv");
    const std::string from = kMark; /* made while there is memory */
    const std::string second = import_file("b.csv");
    std::vector<dsd_app_import_entry> files(2);
    std::vector<dsd_library::FileUser> users;
    dsd_library::Removed removed;
    with_each_failure(
        [&] {
            put_text(path, "one");
            put_text(path + ".rr", kOwnRecord);
            put_text(second, "one");
            put_text(second + ".rr", kOwnRecord);
            put_stores(object(naming(u"groupCsvPath", path)).insert(1, std::string(R"("uid":")") + kSystem + "\","), "",
                       "");
            (void)dsd_app_import_read(path.c_str(), &files[0]);
            (void)dsd_app_import_read(second.c_str(), &files[1]);
            users = library->users_of(files).users;
            CHECK(users.size() == 1);
        },
        [&] { removed = library->remove_files(from, files, users); },
        [&](bool failed) {
            const bool done = removed.status == Status::Ok;
            const bool named = stored_value(Store::Systems, kSystem, "groupCsvPath") != "\"\"";
            CHECK(failed || done);
            CHECK(done == !is_there(path) && done == !is_there(path + ".rr"));
            CHECK(done == !is_there(second) && done == !is_there(second + ".rr"));
            CHECK(!done || !named);
            if (removed.status == Status::Failed && !removed.files.empty()) {
                /* No memory comes back here, so once the stores were begun with nobody can tell. */
                CHECK(removed.files.size() == 2 && removed.files[0] == path && removed.files[1] == second);
                CHECK(removed.users.size() == 1);
                CHECK(removed.let_go || named);
            } else {
                CHECK(!removed.let_go && (done || named));
            }
            CHECK(files_named(".tmp.") == 0);
        });
}

void
check_memory() {
    make_library();
    share();
    Library library(kPatientMs);
    check_load_memory(&library);
    const Fields draft = fields(kEdit);
    const Row added = record(kMark, kSecond, R"({"name":"a name of some length"})");
    check_change_memory(&library, kOld, 1,
                        [&](const Row& opened) { return library.save(Store::Systems, opened, draft); });
    check_change_memory(&library, kDamaged, 2, [&](const Row&) { return library.add(Store::Systems, added); });
    check_change_memory(&library, kDamaged, 0,
                        [&](const Row& opened) { return library.remove(Store::Systems, opened); });
    check_accept_memory(&library);
    check_removal_memory(&library);
}
#endif

} // namespace

int
stops() {
    return stop_at_each_step(kOld);
}

int
stops_damaged() {
    return stop_at_each_step(kDamaged);
}

int
failures() {
    const int rc = fail_each_step(kOld);
    check_unknown_rename();
    check_rename_to_nothing();
    check_name_given_up();
    check_uncertain_form();
    check_set_back();
    check_system_set_back();
    check_powers_in_doubt();
    check_not_found();
    check_other_field();
    return rc;
}

int
open_elsewhere() {
    make_library();
    share();
    check_open_elsewhere();
    check_pauses(25, 3);
    check_pauses(10, 1);
    /* The thread that decodes does not wait. */
    dsd_managed_session_begin();
    dsd_managed_session_running(1);
    check_pauses(25, 0);
    dsd_managed_session_running(0);
    dsd_managed_session_end();
    return 0;
}

/* A read that fails is no end of the file, wherever it fails: what cannot be read is not damaged, nor whole. */
int
failures_reading() {
    make_library();
    share();
    Library library(kPatientMs);
    for (const char* const text : {"", kOld}) {
        /* Of the mark two reads, its bytes and its end; then the systems. */
        for (int nth = 3; nth <= (text[0] == '\0' ? 3 : 4); ++nth) {
            start_with(text);
            library_folder_fail_read(nth);
            CHECK(library.load() == Status::Ok);
            library_folder_fail_read(0);
            CHECK(library.state(Store::Systems) == State::CannotRead);
            CHECK(library.load() == Status::Ok);
            CHECK(library.state(Store::Systems) == (text[0] == '\0' ? State::Damaged : State::Whole));
        }
    }
    return 0;
}

/* Going on without what was lost writes two stores here, and neither when a damaged one cannot be kept aside. */
int
failures_of_two() {
    const std::string systems = R"([{"name":"old"},7])";
    make_library();
    put_text(store_file(Store::Systems), systems);
    put_text(store_file(Store::ScanLists), "[8]");
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const dsd_library::Damage lost = library.damage();
    {
        int kept = 0;
        const Steps steps([&kept](FileStep step, int /*number*/) {
            errno = EIO;
            kept += step == FileStep::Aside ? 1 : 0;
            return step == FileStep::Aside && kept == 2 ? StepFate::Fail : StepFate::Go;
        });
        CHECK(library.accept(lost).status == Status::Failed && kept == 2);
    }
    CHECK(text_at(store_file(Store::Systems)) == systems && text_at(store_file(Store::ScanLists)) == "[8]");
    /* That one was kept has been noted, so the user is asked anew. */
    CHECK(library.accept(lost).status == Status::Clash);
    CHECK(library.accept(library.damage()).status == Status::Ok && library.damage().empty());
    CHECK(text_at(store_file(Store::ScanLists)) == "[]" && library.rows(Store::Systems).size() == 1);
    return 0;
}

int
failures_damaged() {
    return fail_each_step(kDamaged);
}

int
memory() {
#if REPLACES_NEW
    check_memory();
    return 0;
#else
    return library_folder_not_checked("too little memory: operator new cannot be replaced here");
#endif
}

bool
can_be_short_of_memory() {
    return REPLACES_NEW != 0;
}

bool
short_of_memory(long nth, const std::function<void()>& work) {
#if REPLACES_NEW
    g_failed = false;
    g_successful = nth;
    work();
    g_successful = -1;
    return g_failed;
#else
    (void)nth;
    work();
    return false;
#endif
}

int
faults_part(const std::string& name, const std::string& word) {
    if (name == "edit-until") {
        return edit_until(word);
    }
    return name == "go-on" ? go_on() : -1;
}

} // namespace library_checks
