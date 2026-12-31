// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_IMPORTS: systems from RadioReference in the shared folder. All files of an import go in together or none,
 * they stay when nobody names them, and a refresh puts one text in place of what the user saw. */

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <algorithm>
#include <atomic>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <mutex>
#include <stddef.h>
#include <string>
#include <utility>
#include <vector>

#include "imported_files_model.h"
#include "radio_reference_model.h"
#include "shared_imports.h"
#include "shared_imports_checks.h"
#include "shared_imports_radioreference.h"

namespace shared_imports_checks {

namespace {

constexpr const char* kGroup = "SARA — Johnson group.csv";
constexpr const char* kChan = "SARA — Johnson chan.csv";
constexpr const char* kFirst = "0a0b0c0d-0000-4000-8000-000000000001";

/* One saved system for each site. */
QVariantMap
each_site() {
    return {{"eachSite", true}, {"encryptionPolicy", 1}};
}

dsd_app_import_entry
entry_at(const QString& path) {
    dsd_app_import_entry entry = {};
    (void)dsd_app_import_read(QDir::toNativeSeparators(path).toUtf8().constData(), &entry);
    return entry;
}

/* The names of @p result's files. */
QStringList
names_in(const QVariantMap& result) {
    QStringList out;
    for (const QVariant& file : result.value("files").toList()) {
        out.append(file.toMap().value("path").toString().section('/', -1));
    }
    return out;
}

/* Whether each file of @p result is there as its mark says. */
bool
are_as_marked(const QVariantMap& result) {
    const QVariantList files = result.value("files").toList();
    return std::all_of(files.begin(), files.end(), [](const QVariant& item) {
        const QVariantMap file = item.toMap();
        return dsd_qt::shared_import_mark(entry_at(file.value("path").toString()).seen)
               == file.value("mark").toString();
    });
}

bool
is_failure(const QVariantMap& result, const QString& error, const QString& detail) {
    return !result.value("ok").toBool() && result.value("error") == error && result.value("detail") == detail;
}

/* ---- An import ---- */

/* The marks a form gets for the two files of @p result, which are the ones that went in. */
void
expect_form(Window& window, const QVariantMap& result) {
    expect("the form gets the files",
           result.value("groupCsvPath") == import_path(kGroup) && result.value("chanCsvPath") == import_path(kChan));
    expect("each with its mark",
           window.files.isStill(import_path(kGroup), result.value("groupCsvMark").toString())
               && window.files.isStill(import_path(kChan), result.value("chanCsvMark").toString()));
    expect("and the site", result.value("rrSiteId") == 16863 && !result.value("freqMhz").toString().isEmpty());
}

/* What both programs need to refresh the pair and to start its system. */
void
expect_records() {
    const dsd_app_import_entry group = entry_at(import_path(kGroup));
    const dsd_app_import_entry chan = entry_at(import_path(kChan));
    expect("both are imports", group.state == DSD_APP_IMPORT_VALID && chan.state == DSD_APP_IMPORT_VALID);
    expect("of the system", group.record.rr.sid == kP25 && qstrcmp(group.record.rr.system_name, "SARA Network") == 0);
    expect("and its site", qstrcmp(chan.record.rr.site_ids, "16863") == 0
                               && qstrcmp(chan.record.rr.site_label, "Johnson Co Simulcast") == 0);
    expect("with the answer about encrypted talkgroups", group.record.policy == 1);
    const dsd_rr_recipe& recipe = chan.record.rr.recipe;
    expect("and how to start it",
           group.record.rr.recipe.present == 1 && recipe.present == 1 && recipe.tune_hz > 0 && recipe.trunking == 1);
    expect("and its rows", group.record.counted == 1 && group.record.usable > 1);
}

void
check_one_system() {
    clean();
    Window window;
    window.load(kP25);
    const QVariantMap result = window.import({0}, {{"encryptionPolicy", 1}});
    expect("both files are in", names_in(result) == QStringList({kGroup, kChan}) && are_as_marked(result));
    expect_form(window, result);
    expect_records();
    expect("the window lists them", window.files.fromRadioReference(window.files.rowForPath(import_path(kChan)))
                                        && window.files.countedRows(import_path(kGroup)) > 1);

    // Once more: a pair of its own with one number, which is shown too.
    const QVariantMap again = window.import({0});
    expect("a second pair",
           names_in(again) == QStringList({"SARA — Johnson (2) group.csv", "SARA — Johnson (2) chan.csv"})
               && shown_names(window.files).contains("SARA — Johnson (2) group.csv")
               && shown_names(window.files).contains(kGroup));
    expect("the first one is as it was", are_as_marked(result));

    window.load(12244);
    const QVariantMap none = window.import({0});
    expect("a repeater without a list of channels", none.value("ok").toBool() && !none.contains("chanCsvPath"));
}

constexpr const char* kSiteMap = "SARA — Johnson — %1 Co Simulcast chan.csv";

QString
site_map(const char* site) {
    return QString(kSiteMap).arg(QLatin1String(site));
}

/* The rows of two sites, each with its own map and the one list. */
void
expect_rows(Window& window, const QVariantMap& result) {
    const QVariantList rows = result.value("rows").toList();
    const QVariantMap first = rows.value(0).toMap();
    const QVariantMap second = rows.value(1).toMap();
    expect("two sites have the one list", rows.size() == 2 && first.value("groupCsvPath") == import_path(kGroup)
                                              && second.value("groupCsvPath") == import_path(kGroup)
                                              && first.value("groupCsvMark") == second.value("groupCsvMark"));
    expect("and a map each", first.value("chanCsvPath") == import_path(site_map("Johnson"))
                                 && second.value("chanCsvPath") == import_path(site_map("Linn")));
    expect("with its mark",
           window.files.isStill(import_path(site_map("Linn")), second.value("chanCsvMark").toString()));
    const dsd_rr_provenance list = entry_at(import_path(kGroup)).record.rr;
    const dsd_rr_provenance linn = entry_at(import_path(site_map("Linn"))).record.rr;
    expect("the list is of both sites and starts none",
           qstrcmp(list.site_ids, "16863,23581") == 0 && list.recipe.present == 0 && list.site_label[0] == '\0');
    expect("a map starts its own", qstrcmp(linn.site_ids, "23581") == 0 && linn.recipe.present == 1);
}

/* One site is one site, also when it came as a batch: both programs show its two files as one system. */
void
expect_one_site(Window& window) {
    const QStringList names = names_in(window.import({3}, each_site()));
    expect("it has a list and a map", names.size() == 2);
    const std::vector<dsd_app_import_entry> both{entry_at(import_path(names.value(0))),
                                                 entry_at(import_path(names.value(1)))};
    std::vector<size_t> other_half(both.size());
    dsd_app_import_pairs(both.data(), both.size(), other_half.data());
    expect("which are one pair", other_half == std::vector<size_t>({1, 0}));
    const dsd_rr_provenance& list = both[0].record.rr;
    expect("the list has the site's name and starts it", qstrcmp(list.kind, "group") == 0
                                                             && qstrcmp(list.site_label, "Polk Co Simulcast") == 0
                                                             && list.recipe.present == 1);
}

/* Several sites: one list for all, and a map for each. */
void
check_sites() {
    clean();
    Window window;
    window.load(kP25);
    int locked = 0;
    before_steps([&locked](dsd_app_import_step step) {
        locked += step == DSD_APP_IMPORT_STEP_LOCK ? 1 : 0;
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result = window.import({0, 1}, each_site());
    before_steps(nullptr);
    expect("three files with one change",
           locked == 1 && names_in(result) == QStringList({kGroup, site_map("Johnson"), site_map("Linn")})
               && are_as_marked(result));
    expect_rows(window, result);

    // Add sites with the list that is there: it is in the rows, and not among the files that went in.
    QVariantMap options = each_site();
    options.insert("reuseGroupPath", import_path(kGroup));
    const QVariantMap added = window.import({2}, options);
    const QVariantMap row = added.value("rows").toList().value(0).toMap();
    expect("a list that is used again",
           names_in(added) == QStringList(site_map("Black Hawk")) && row.value("groupCsvPath") == import_path(kGroup));
    expect_one_site(window);
    // A preview that is not the last one any more.
    const QVariantMap old = window.model.buildImportPlan({0, 1}, each_site());
    (void)window.model.buildImportPlan({0, 1}, each_site());
    expect("an old preview imports nothing",
           window.model.performImport(old, "SARA", -1).value("error") == "state"
               && window.model.performImport({{"ok", false}}, "SARA", -1).value("error") == "state");
}

/* A preview is of the system it was made for, whatever is loaded when it is imported. */
void
check_plan_of_another_system() {
    clean();
    Window window;
    window.load(kP25);
    const QVariantMap plan = window.model.buildImportPlan({0}, QVariantMap());
    window.load(12244);
    const QVariantMap begun = window.model.performImport(plan, "SARA — Johnson", -1);
    expect("it goes in", window.answer_to(begun.value("id").toInt()).value("ok").toBool());
    const dsd_rr_provenance record = entry_at(import_path(kGroup)).record.rr;
    expect("as that system's", record.sid == kP25 && qstrcmp(record.system_name, "SARA Network") == 0);
}

std::mutex g_log_lock;
std::string g_log;

/* For as long as the program runs: a tap is never removed. */
void
keep_line(dsd_neo_log_level_t /*level*/, const char* text, void* /*context*/) {
    const std::lock_guard<std::mutex> lock(g_log_lock);
    g_log += text;
}

bool
was_logged(const char* text) {
    const std::lock_guard<std::mutex> lock(g_log_lock);
    return g_log.find(text) != std::string::npos;
}

/* The change fails at its last file, and what was put in before that cannot be taken out again. */
void
check_untold_import() {
    clean();
    dsd_neo_log_set_tap(keep_line, nullptr);
    Window window;
    window.load(kP25);
    const auto fail = []() {
        before_steps([moves = 0](dsd_app_import_step step) mutable {
            const bool last = step == DSD_APP_IMPORT_STEP_MOVE && ++moves == 6;
            return last || step == DSD_APP_IMPORT_STEP_BACK ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
        });
    };
    fail();
    const QVariantMap result = window.import({0, 1}, each_site());
    before_steps(nullptr);
    const QString detail = result.value("detail").toString();
    expect("nobody can tell what is there", !result.value("ok").toBool() && result.value("error") == "untold");
    // The sentence says it of the import as a whole, and all that follows is the folder: no file is named.
    const QString said = "Some files of this import may be there. Look at them in Imported files before you use them. "
                         "There can be more of it in ";
    expect("the import as a whole is meant", detail.startsWith(said) && detail.endsWith('.'));
    const QString kept = detail.mid(said.size()).chopped(1);
    expect("with the folder that has the rest", QDir(QDir::fromNativeSeparators(kept)).exists());

    // Given up in the middle: it is answered as that, and what nobody can tell is in the log.
    clean();
    Gate gate;
    before_steps([&gate, moves = 0](dsd_app_import_step step) mutable {
        const bool last = step == DSD_APP_IMPORT_STEP_MOVE && ++moves == 6;
        if (last) {
            gate.pass();
        }
        return last || step == DSD_APP_IMPORT_STEP_BACK ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    });
    const int id = window.begin({0, 1}, each_site()).value("id").toInt();
    expect("the last file is about to go in", gate.await());
    window.model.cancelSharedImport(id);
    gate.open();
    expect("the user has left", window.answer_to(id).value("error") == "cancelled");
    before_steps(nullptr);
    expect("the log has it", was_logged("Some files of this import may be there."));
}

/* A failure at each file of an import leaves nothing of it, and the next try works. */
void
check_all_or_none() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    const QMap<QString, QByteArray> before = all_imports();
    Window window;
    window.load(kP25);
    for (int fails = 1; fails <= 6; fails++) { // three files, each after its record
        int moves = 0;
        before_steps([&moves, fails](dsd_app_import_step step) {
            const bool now = step == DSD_APP_IMPORT_STEP_MOVE && ++moves == fails;
            return now ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
        });
        const QVariantMap result = window.import({0, 1}, each_site());
        before_steps(nullptr);
        expect("the import failed", moves >= fails && is_failure(result, "import", ""));
        expect("nothing of it is there", all_imports() == before);
    }
    expect("the next try is through", window.import({0, 1}, each_site()).value("ok").toBool());

    // Another program has the lock for longer than anybody waits.
    clean();
    expect("the lock is held", other({"hold"}));
    const QVariantMap busy = window.import({0});
    expect("nothing goes in while it is",
           !busy.value("ok").toBool() && !busy.value("detail").toString().isEmpty() && names_there().isEmpty());
    expect("it is let go", other({"let"}));
}

/* The other program takes the name right before the change goes in. */
void
check_name_taken() {
    clean();
    Window window;
    window.load(kP25);
    bool once = false;
    before_steps([&once](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_LOCK && !once) {
            once = true;
            expect("the other program is faster", put_file(import_path(kChan), "mine"));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result = window.import({0});
    before_steps(nullptr);
    expect("the pair gets the next number",
           names_in(result) == QStringList({"SARA — Johnson (2) group.csv", "SARA — Johnson (2) chan.csv"}));
    expect("what came first is as it was",
           file_at(import_path(kChan)) == "mine" && !QFile::exists(import_path(kGroup)));
}

/* ---- Nobody waits for it any more ---- */

void
check_cancelled_import() {
    clean();
    Window window;
    window.load(kP25);
    Gate early;
    window.files.besideForTest([&early]() { early.pass(); });
    expect("the worker is busy", early.await());
    const int first = window.begin({0}).value("id").toInt();
    window.model.cancelSharedImport(first);
    early.open();
    expect("one that has not begun", window.answer_to(first).value("error") == "cancelled" && names_there().isEmpty());

    Gate late;
    before_steps([&late](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_MOVE && !late.is_here()) {
            late.pass();
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const int second = window.begin({0, 1}, each_site()).value("id").toInt();
    expect("the files are about to move", late.await());
    window.model.cancelSharedImport(second);
    late.open();
    expect("one that has begun is given up as well", window.answer_to(second).value("error") == "cancelled");
    before_steps(nullptr);
    settle(window.files);
    expect("and its files stay, and are listed", window.files.count() == 3 && names_there().size() == 6);
    window.model.cancelSharedImport(second); // is through
}

/* ---- A refresh ---- */

void
check_refresh() {
    clean();
    Window window;
    window.load(kP25);
    (void)window.import({0}, {{"encryptionPolicy", 1}});
    expect("a system names both", other({"system", json_rows({{{"uid", kFirst},
                                                               {"name", "Site"},
                                                               {"rrSid", kP25},
                                                               {"rrSiteId", 16863},
                                                               {"groupCsvPath", named_path(kGroup)},
                                                               {"chanCsvPath", named_path(kChan)}}})
                                                       .mid(1)
                                                       .chopped(1)
                                                       .toStdString()}));
    const QByteArray list = file_at(import_path(kGroup));
    const QByteArray map = file_at(import_path(kChan));
    window.recorded.edits = {{"52 FIRE DISPATCH", "52 FIRE RENAMED"}};
    // Other work with RadioReference is begun while the text goes in, which counts as work under way.
    bool busy = false;
    bool saving = false; // and nothing else
    before_steps([&window, &busy, &saving, asked = false](dsd_app_import_step step) mutable {
        if (step == DSD_APP_IMPORT_STEP_LOCK && !std::exchange(asked, true)) {
            const auto begin = [&window, &busy, &saving]() {
                busy = window.model.busy();
                saving = window.model.savingRefresh();
                window.model.loadSystem(12244);
                saving = saving && !window.model.savingRefresh();
            };
            QMetaObject::invokeMethod(&window.model, begin, Qt::BlockingQueuedConnection);
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result = window.refresh(kGroup);
    before_steps(nullptr);
    expect("the list is new",
           result.value("ok").toBool() && result.value("path") == import_path(kGroup) && result.value("type") == "group"
               && result.value("accepted").toInt() > 1
               && file_at(import_path(kGroup)) == QByteArray(list).replace("52 FIRE DISPATCH", "52 FIRE RENAMED"));
    expect("one refresh at a time", busy);
    expect("it is told from a request", saving && !window.model.savingRefresh());
    const dsd_app_import_entry now = entry_at(import_path(kGroup));
    expect("with the answer it was made with", now.record.policy == 1 && now.record.rr.recipe.present == 1
                                                   && now.record.usable == result.value("accepted").toInt());
    expect("the map was not asked about", file_at(import_path(kChan)) == map);
    expect("the system keeps its site", stored("saved_systems", kFirst).value("rrSiteId") == 16863
                                            && stored("saved_systems", kFirst).value("rrSid") == kP25);
    expect("the other work is through", window.until([&window]() { return !window.model.busy(); }));
}

/* The list of several sites stays that of all of them. */
void
check_refresh_of_several_sites() {
    clean();
    Window window;
    window.load(kP25);
    (void)window.import({0, 1}, each_site());
    expect("the list is refreshed", window.refresh(kGroup).value("ok").toBool());
    const dsd_rr_provenance record = entry_at(import_path(kGroup)).record.rr;
    expect("it has the name of no site",
           record.site_label[0] == '\0' && record.recipe.present == 0 && qstrcmp(record.site_ids, "16863,23581") == 0);
}

/* A refresh is answered once and for the row the file has then, whatever is done while that is said. */
void
check_refresh_answers() {
    clean();
    put_import("A.csv", kList, kOwnRecord);
    Gate first; // they go after the window, whose client can still be there
    Gate second;
    Window window;
    window.load(kP25);
    (void)window.import({0});
    const int before = window.files.rowForPath(import_path(kChan));
    window.recorded.edits = {{">16863<", ">99999<"}};
    // Whoever hears of the error cancels at once.
    const QMetaObject::Connection cancels =
        QObject::connect(&window.model, &dsd_qt::RadioReferenceModel::statusChanged, &window.model, [&window]() {
            if (!window.model.errorText().isEmpty()) {
                window.model.cancel();
            }
        });
    window.recorded.gate = &first;
    expect("a refresh is begun", window.model.refreshRow(before));
    expect("a row above it goes", other({"take", "A.csv"}));
    settle(window.files);
    first.open();
    expect("it is answered", window.until([&window]() { return !window.refreshed.isEmpty(); }));
    settle(window.files);
    QObject::disconnect(cancels);
    expect("once", window.refreshed.size() == 1 && window.refreshed.constFirst().value("error") == "open");
    expect("for the row it has now",
           window.rows.constFirst() == before - 1 && window.files.rowForPath(import_path(kChan)) == before - 1);

    // One that is gone, when the refresh is abandoned.
    window.recorded.gate = &second;
    expect("another one", window.model.refreshRow(window.files.rowForPath(import_path(kChan))));
    expect("the file goes", other({"take", kChan}));
    settle(window.files);
    window.model.cancel();
    expect("no row has it", window.refreshed.size() == 2 && window.rows.constLast() == -1);
    second.open();
}

/* Whoever hears that the file goes in and cancels then comes too late: it is answered once, with what became of it. */
void
check_refresh_that_goes_in() {
    clean();
    Window window;
    window.load(kP25);
    (void)window.import({0});
    int heard = 0;
    QObject::connect(&window.files, &dsd_qt::ImportedFilesModel::importingChanged, &window.model, [&window, &heard]() {
        if (window.files.importing()) {
            heard++;
            window.model.cancel();
        }
    });
    const QVariantMap result = window.refresh(kGroup);
    settle(window.files);
    expect("the file goes in", heard == 1 && result.value("ok").toBool());
    expect("and is answered once",
           window.refreshed.size() == 1 && window.rows.constLast() == window.files.rowForPath(import_path(kGroup)));
}

/* Files that stay as they are, and why. */
void
check_no_refresh() {
    clean();
    Window window;
    window.load(kP25);
    (void)window.import({0});
    const QMap<QString, QByteArray> before = all_imports();
    window.recorded.edits = {{">16863<", ">99999<"}};
    expect("a site that is gone",
           !window.refresh(kChan).value("ok").toBool()
               && window.model.errorText() == "RadioReference no longer lists the site this file was built from.");
    window.recorded.edits = {{"<tgDec xsi:type=\"xsd:int\">", "<tgDec xsi:type=\"xsd:int\">x"}};
    expect(
        "a list of nothing that can be used",
        !window.refresh(kGroup).value("ok").toBool()
            && window.model.errorText()
                   == "None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored copy was "
                      "kept.");
    window.recorded.edits.clear();
    expect("they are as they were", all_imports() == before);

    // Another one than the user saw: the other program replaced it while RadioReference was asked.
    expect("a refresh is begun", window.model.refreshRow(window.files.rowForPath(import_path(kGroup))));
    expect("the file is replaced", other({"put", kGroup, kOtherList, kOwnRecord}));
    expect("it is answered", window.until([&window]() { return window.refreshed.size() == 3; }));
    expect("the newer file stays", is_failure(window.refreshed.constLast(), "changed",
                                              "The file changed while it was refreshing, so it was left as it is.")
                                       && file_at(import_path(kGroup)) == kOtherList);
    settle(window.files);

    expect("the other session uses the map", other({"use", kChan}));
    const QVariantMap busy = window.refresh(kChan);
    expect("it stays", is_failure(busy, "busy", "The file is in use by the terminal program.")
                           && file_at(import_path(kChan)) == before.value(import_path(kChan)));
    expect("its session is over", other({"use"}));

    // Without asking anybody: a record that says too little.
    put_import("few.csv", kMap, "kind = chan\nsid = 6673\nsite_ids = 5,0\n");
    put_import("none.csv", kList, "kind = group\nsid = 0\n");
    settle(window.files);
    const int calls = window.recorded.calls;
    expect("a list of sites that is not whole",
           !window.model.refreshRow(window.files.rowForPath(import_path("few.csv")))
               && window.model.errorText()
                      == "This channel map includes a site RadioReference gives no id, so it cannot be refreshed.");
    expect("the user's own", !window.model.refreshRow(window.files.rowForPath(import_path("none.csv")))
                                 && window.model.errorText() == "That file did not come from RadioReference.");
    expect("nothing was asked", window.recorded.calls == calls);
}

} // namespace

void
check_radioreference() {
    check_one_system();
    check_sites();
    check_plan_of_another_system();
    check_all_or_none();
    check_untold_import();
    check_name_taken();
    check_cancelled_import();
    check_refresh();
    check_refresh_of_several_sites();
    check_refresh_answers();
    check_refresh_that_goes_in();
    check_no_refresh();
}

} // namespace shared_imports_checks
