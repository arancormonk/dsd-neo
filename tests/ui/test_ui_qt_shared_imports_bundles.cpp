// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_IMPORTS: channel maps and target lists with the files they name. They go in as one bundle or not at all,
 * an update brings a new revision, and all of them go with the import. */

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <string>
#include <utility>
#include <vector>

#include "imported_files_model.h"
#include "shared_imports_checks.h"

namespace shared_imports_checks {

namespace {

using dsd_qt::ImportedFilesModel;

constexpr const char* kKeys = "id,value\n01,0A0A0B0B0C\n";
constexpr const char* kNewKeys = "id,value\n01,0C0C0D0D0E\n";
constexpr const char* kKeysMap = "channel,frequency,keys_hex_csv\n1,450000000,keys.csv\n";
constexpr const char* kKeysRecord = "kind = keysHex\nsid = 0\nrows = 1 0\n";
constexpr const char* kChanged = "This file changed meanwhile. Look at it again.";

/* A bundle by the import it goes with. */
struct Bundle {
    QString id;
    QStringList revisions;
};

Bundle
bundle_of(const QString& path) {
    dsd_app_import_entry entry = {};
    Bundle out;
    if (dsd_app_import_read(QDir::toNativeSeparators(path).toUtf8().constData(), &entry) == DSD_APP_IMPORT_VALID) {
        out.id = QString::fromUtf8(entry.record.bundle);
    }
    if (!out.id.isEmpty()) {
        out.revisions = QDir(import_path("bundles/" + out.id)).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    }
    return out;
}

/* The file @p name of the only revision of @p bundle, below imports. */
QString
in_revision(const Bundle& bundle, const QString& name) {
    return "bundles/" + bundle.id + '/' + bundle.revisions.value(0) + '/' + name;
}

/* A map to import, with its keys beside it. */
QString
map_with_keys(const QByteArray& keys) {
    (void)source_file("keys.csv", keys);
    return source_file("with.csv", kKeysMap);
}

/* beginImport() with companions, and its answer. */
QVariantMap
import_with(ImportedFilesModel& model, const QString& source, const QVariantMap& companions, const QVariantMap& marks,
            const QString& type = "chan") {
    QVariantMap result;
    int id = 0;
    const QMetaObject::Connection told = QObject::connect(&model, &ImportedFilesModel::importFinished, &model,
                                                          [&](int answered, const QVariantMap& answer) {
                                                              if (answered == id) {
                                                                  result = answer;
                                                              }
                                                          });
    id = model.beginImport(source, QFileInfo(source).fileName(), type, companions, QString(), QString(), marks);
    expect("an import is answered", wait_for(model, [&result]() { return !result.isEmpty(); }));
    QObject::disconnect(told);
    return result;
}

bool
is_usable(const QString& path, const QString& type) {
    int accepted = 0;
    int skipped = 0;
    return ImportedFilesModel::validate(path, type, &accepted, &skipped) && accepted > 0 && skipped == 0;
}

/* ---- New ones ---- */

void
check_new_bundle() {
    clean();
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap result = import_file(model, map_with_keys(kKeys), "chan");
    const QString path = result.value("path").toString();
    const Bundle bundle = bundle_of(path);
    expect("the map lies in a bundle of its own",
           result.value("ok").toBool() && !bundle.id.isEmpty()
               && path == import_path("bundles/" + bundle.id + "/map.csv") && bundle.revisions.size() == 1
               && result.value("name") == "with.csv" && shown_names(model) == QStringList("with.csv"));
    expect("with its keys, which it names from there", file_at(import_path(in_revision(bundle, "0.csv"))) == kKeys
                                                           && file_at(path)
                                                                  == "channel,frequency,keys_hex_csv\n1,450000000,"
                                                                         + bundle.revisions.value(0).toUtf8()
                                                                         + "/0.csv\n"
                                                           && is_usable(path, "chan"));
    expect("the form gets its mark", model.isStill(path, result.value("mark").toString()));

    // A target list, its map and the keys of that.
    (void)map_with_keys(kKeys);
    const QString targets = source_file("tour.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                                    "one,p25-trunk,851012500,with.csv,600,1200,x\n");
    const QVariantMap list = import_file(model, targets, "trunkTargets");
    const Bundle all = bundle_of(list.value("path").toString());
    expect("a target list with all that it needs", list.value("ok").toBool() && list.value("name") == "tour.csv"
                                                       && all.revisions.size() == 1
                                                       && QFile::exists(import_path(in_revision(all, "0.csv")))
                                                       && QFile::exists(import_path(in_revision(all, "1.csv")))
                                                       && is_usable(list.value("path").toString(), "trunkTargets"));
    expect("nothing else came of it", names_there().isEmpty() && model.count() == 2);
}

/* A file that the map names and that is not beside it is asked for: the imports are offered, each as it is shown. */
void
check_chosen_companions() {
    clean();
    put_import("keys.csv", kKeys, kKeysRecord);
    put_import("list.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    (void)QFile::remove(source_file("keys.csv", kKeys));
    const QString source = source_file("with.csv", kKeysMap);
    const QVariantMap asked = import_with(model, source, {}, {});
    const QString key = asked.value("required").toStringList().value(0);
    const QVariantMap detail = asked.value("requiredDetails").toMap().value(key).toMap();
    const QVariantMap offered = detail.value("candidates").toList().value(0).toMap();
    expect("the keys among the imports are offered",
           asked.value("error") == "companions" && detail.value("candidates").toList().size() == 1
               && detail.value("preselected") == import_path("keys.csv")
               && offered.value("mark") == row_of(model, "keys.csv").value("mark"));
    const QVariantMap chosen{{key, offered.value("path")}};
    const QVariantMap marks{{key, offered.value("mark")}};
    expect("the wrong kind is said",
           import_with(model, source, {{key, import_path("list.csv")}}, {}).value("error") == "companions");

    // The other program puts other keys there while the question is open.
    expect("the keys are replaced", other({"put", "keys.csv", kNewKeys, kKeysRecord}));
    const QVariantMap changed = import_with(model, source, chosen, marks);
    expect("they are not taken for those that were shown", changed.value("error") == "changed"
                                                               && changed.value("detail") == kChanged
                                                               && !QFile::exists(import_path("bundles")));
    expect("and nothing of a file is in the answer", !changed.contains("text") && !changed.contains("companions"));
    settle(model);
    const QVariantMap result = import_with(model, source, chosen, {{key, row_of(model, "keys.csv").value("mark")}});
    expect("the new ones are",
           result.value("ok").toBool()
               && file_at(import_path(in_revision(bundle_of(result.value("path").toString()), "0.csv"))) == kNewKeys);
}

/* Only what the bundle uses in the end has to be what was offered, and a file that is gone is another one. */
void
check_choices_that_count() {
    clean();
    put_import("needs.csv", "channel,frequency,keys_hex_csv\n1,450000000,absent.csv\n", "kind = chan\nsid = 0\n");
    put_import("plain.csv", kMap, "kind = chan\nsid = 0\n");
    put_import("keys.csv", kKeys, kKeysRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QString source = source_file("tour.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                                   "one,p25-trunk,851012500,not-here.csv,600,1200,x\n");
    const auto offer = [&model](const QString& name) { return row_of(model, name); };
    const QString map = import_with(model, source, {}, {}, "trunkTargets").value("required").toStringList().value(0);
    QVariantMap chosen{{map, offer("needs.csv").value("path")}};
    QVariantMap marks{{map, offer("needs.csv").value("mark")}};
    const QVariantMap more = import_with(model, source, chosen, marks, "trunkTargets");
    const QString keys = more.value("required").toStringList().value(0);
    expect("the map asks for its keys", more.value("error") == "companions" && !keys.isEmpty() && keys != map);
    chosen.insert(keys, offer("keys.csv").value("path"));
    marks.insert(keys, offer("keys.csv").value("mark"));

    expect("the other program takes the keys", other({"take", "keys.csv"}));
    const QVariantMap gone = import_with(model, source, chosen, marks, "trunkTargets");
    expect("they are not those that were offered",
           gone.value("error") == "changed" && gone.value("detail") == kChanged);
    chosen.insert(map, offer("plain.csv").value("path"));
    marks.insert(map, offer("plain.csv").value("mark"));
    expect("nobody asks for them with another map",
           import_with(model, source, chosen, marks, "trunkTargets").value("ok").toBool());
}

/* A choice made by the name that the map has for the file, which is another way to ask, has its mark under that too. */
void
check_choice_by_name() {
    clean();
    put_import("keys.csv", kKeys, kKeysRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QString source = source_file("named.csv", "channel,frequency,keys_hex_csv\n1,450000000,absent.csv\n");
    const QVariantMap chosen{{"absent.csv", import_path("keys.csv")}};
    const QVariantMap marks{{"absent.csv", row_of(model, "keys.csv").value("mark")}};
    expect("the keys are replaced", other({"put", "keys.csv", kNewKeys, kKeysRecord}));
    expect("other keys are not taken", import_with(model, source, chosen, marks).value("error") == "changed");
    settle(model);
    expect("those that are shown are",
           import_with(model, source, chosen, {{"absent.csv", row_of(model, "keys.csv").value("mark")}})
               .value("ok")
               .toBool());
}

/* A failure at each step leaves nothing of a new bundle, and all of the old one. */
void
check_bundle_failures() {
    clean();
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap first = import_file(model, map_with_keys(kKeys), "chan");
    const QMap<QString, QByteArray> before = all_imports();
    for (const bool update : {false, true}) {
        for (int fails = 1; fails <= (update ? 3 : 1); fails++) { // a new bundle has its map and the record in it
            int moves = 0;
            const QString source = map_with_keys(kNewKeys);
            // As it is by now: without hard links what was undone is a copy, another file with the same bytes.
            settle(model);
            const QVariantMap seen = model.get(model.rowForPath(first.value("path").toString()));
            before_steps([&moves, fails](dsd_app_import_step step) {
                const bool now = step == DSD_APP_IMPORT_STEP_MOVE && ++moves == fails;
                return now ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
            });
            const QVariantMap result = import_file(model, source, "chan", update ? seen : QVariantMap());
            before_steps(nullptr);
            expect("a step failed", moves >= fails && result.value("error") == "local");
            expect("all is as it was", all_imports() == before);
        }
    }
}

/* ---- Updates ---- */

void
check_new_revision() {
    clean();
    put_import("flat.csv", kMap, "kind = chan\nsid = 7\nsite_ids = 3\n");
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    // A map that stands alone, from RadioReference: it stays where it is, and its bundle comes beside it.
    const QVariantMap alone = import_file(model, map_with_keys(kKeys), "chan", row_of(model, "flat.csv"));
    const QString path = import_path("flat.csv");
    const Bundle first = bundle_of(path);
    expect("the map has a bundle now", alone.value("ok").toBool() && first.revisions.size() == 1
                                           && file_at(import_path(in_revision(first, "0.csv"))) == kKeys
                                           && is_usable(path, "chan")
                                           && row_of(model, "flat.csv").value("origin") == "");
    expect("other keys",
           import_file(model, map_with_keys(kNewKeys), "chan", row_of(model, "flat.csv")).value("ok").toBool());
    const Bundle second = bundle_of(path);
    expect("come in a new revision of the same bundle",
           second.id == first.id && second.revisions.size() == 2 && is_usable(path, "chan")
               && file_at(path).contains(".csv") && !file_at(path).contains(first.revisions.value(0).toUtf8()));
    expect("the old one stays", file_at(import_path(in_revision(first, "0.csv"))) == kKeys);
    model.cleanUpShared();
    settle(model);
    expect("also after a start", bundle_of(path).revisions == second.revisions);
    expect("a map without keys",
           import_file(model, source_file("plain.csv", kMap), "chan", row_of(model, "flat.csv")).value("ok").toBool());
    expect("keeps the bundle", bundle_of(path).id == first.id && bundle_of(path).revisions == second.revisions);
    expect("which goes with it", remove_import(model, row_of(model, "flat.csv")).value("state") == "removed"
                                     && names_there().isEmpty() && QDir(import_path("bundles")).isEmpty());
}

} // namespace

void
check_bundles() {
    check_new_bundle();
    check_chosen_companions();
    check_bundle_failures();
    check_new_revision();
    check_choices_that_count();
    check_choice_by_name();
}

} // namespace shared_imports_checks
