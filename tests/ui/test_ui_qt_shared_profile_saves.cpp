// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* DecryptionProfilesModel on the library that the programs share: a profile goes in by one operation together with its
 * key files, which go only when the profile is refused or removed, and a system lets go of its own key only for a
 * profile that is there. The keys are made up. */

#include <QByteArray>
#include <QChar>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cerrno>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <qflags.h>
#include <string>
#include <utility>

#include "app_prefs.h"
#include "command_bridge.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "json_store.h"
#include "library_files.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_models_checks.h"
#include "shared_profiles_checks.h"

using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::DecryptionProfilesModel;
using dsd_qt::SharedLists;

namespace {

constexpr const char* kMaterial = "00112233445566778899AABBCCDDEEFF";

QVariantMap
draft(const QString& uid, const QString& label) {
    return {
        {"uid", uid},
        {"label", label},
        {"protocol", "p25"},
        {"mode", "automatic"},
        {"force", 0},
        {"keySource", "managed"},
        {"keys", QVariantList{QVariantMap{
                     {"uid", "k1"}, {"label", "One"}, {"keyId", 17}, {"kind", "aes128"}, {"material", kMaterial}}}}};
}

QString
folder_of(const QString& uid) {
    return config_path("library/decryption/") + uid;
}

/* The key files that are there for the profile @p uid. */
QStringList
key_files(const QString& uid) {
    return QDir(folder_of(uid)).entryList(QDir::Files, QDir::Name);
}

QString
compiled_path(const QJsonObject& profile, const char* key = "keysHexCsvPath") {
    return profile.value("compiled").toObject().value(QLatin1String(key)).toString();
}

bool
starts(const DecryptionProfilesModel& model, const QString& uid) {
    QString error;
    return !model.configuration(uid, &error).isEmpty() && error.isEmpty();
}

/* The other program, and the window after it read the library. */
struct Profiles {
    OtherProgram other{Store::Profiles};
    DecryptionProfilesModel model;

    bool
    save(const QVariantMap& value) {
        return model.saveProfile(value).value("ok").toBool();
    }

    /* An edit of the profile @p uid as it is shown. */
    bool
    edit(const QString& uid, QVariantMap fields) {
        fields.insert("opened", model.get(uid).value("opened"));
        return save(fields);
    }

    /* A new profile, whose form can save it more than once. */
    QVariantMap
    fresh(const QString& uid, const QString& label) const {
        QVariantMap out = draft(uid, label);
        out.insert("form", model.newForm());
        return out;
    }

    void
    drop(const QString& uid) {
        expect("dropped", other.remove(uid) == Status::Ok && QDir(folder_of(uid)).removeRecursively());
        SharedLists::instance()->readAgain();
    }
};

void
test_a_new_profile() {
    Profiles p;
    QSignalSpy told(&p.model, &DecryptionProfilesModel::countChanged);
    const QVariantMap answer = p.model.saveProfile(draft("new", "New"));
    expect("saved",
           answer.value("ok").toBool() && answer.value("uid") == "new" && p.model.count() == 1 && told.size() == 1);
    const QJsonObject stored = p.other.stored("new");
    const QString file = compiled_path(stored);
    expect("its key file is in the library",
           QFileInfo(file).canonicalPath() == QFileInfo(folder_of("new")).canonicalFilePath()
               && key_files("new").size() == 1);
    expect("and nowhere else", !QFileInfo::exists(dsd_qt::json_store_path("decryption/new")));
#ifndef _WIN32
    const QFileDevice::Permissions others = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ReadOther;
    expect("for nobody else", (QFile::permissions(file) & others) == QFileDevice::Permissions());
#endif
    expect("it starts", starts(p.model, "new"));
    const QVariantMap shown = p.model.get("new");
    expect("a form gets the record, and no key",
           shown.contains("opened") && !QJsonDocument::fromVariant(shown).toJson().contains(kMaterial));
    p.drop("new");
}

void
test_an_edit() {
    Profiles p;
    expect("saved", p.save(draft("edit", "Mine")));
    QVariantMap form = p.model.get("edit");
    form.insert("force", -1);
    const QString before = p.other.stored("edit").value("runtimeRef").toString();
    expect("the other changes another field", p.other.change("edit", {{"label", "Renamed"}}) == Status::Ok);
    expect("the edit goes in", p.save(form));
    QJsonObject stored = p.other.stored("edit");
    expect("with the other's", stored["label"] == "Renamed" && stored["force"] == -1
                                   && stored["pastRuntimeRefs"].toArray().contains(before) && !stored.contains("opened")
                                   && !stored.contains("pickedFiles"));
    expect("the key that was left blank stays", starts(p.model, "edit"));

    form = p.model.get("edit");
    form.insert("label", "Again");
    expect("the other changes the same", p.other.change("edit", {{"label", "Theirs"}}) == Status::Ok);
    SharedLists::instance()->readAgain(); // under the form, which began with the one before
    const QStringList files = key_files("edit");
    const QVariantMap answer = p.model.saveProfile(form);
    expect("refused", !answer.value("ok").toBool() && answer.value("reason") == "clash"
                          && answer.value("error") == "Another program changed this too. Nothing was changed here.");
    expect("what was made for it is gone, and only that", key_files("edit") == files && starts(p.model, "edit"));
    expect("theirs is stored", p.other.stored("edit")["label"] == "Theirs");

    expect("the other removes it", p.other.remove("edit") == Status::Ok);
    expect("an edit does not bring it back", !p.save(form) && p.other.count() == 0 && key_files("edit") == files);
    expect("tidy", QDir(folder_of("edit")).removeRecursively());
    SharedLists::instance()->readAgain();
}

/* The system reports an error, and the profile is in the store or not: what is stored tells. */
/* What is refused before it is written leaves no key file, also when the library cannot be asked who names one. */
void
test_what_a_refusal_leaves() {
    Profiles p;
    {
        const HeldLock busy;
        const QVariantMap answer = p.model.saveProfile(draft("busy", "New"));
        expect("nobody can save now", !answer.value("ok").toBool() && !answer.value("error").toString().isEmpty());
        expect("no key file of it is there", key_files("busy").isEmpty());
    }
    expect("saved", p.save(draft("busy", "New")));
    const QStringList files = key_files("busy");
    expect("the other changes it", p.other.put_odd_number("busy", u"force", "", ""));
    SharedLists::instance()->readAgain();
    expect("what cannot be seen is not changed", !p.edit("busy", {{"force", 1}}));
    expect("and that leaves none", files.size() == 1 && key_files("busy") == files);
    p.drop("busy");
}

void
test_an_uncertain_save() {
    Profiles p;
    {
        const UncertainSaves uncertain(true);
        expect("one that is in after all is saved", p.save(draft("maybe", "Maybe")));
    }
    expect("and starts", key_files("maybe").size() == 1 && starts(p.model, "maybe"));
    p.drop("maybe");
    {
        const UncertainSaves uncertain(false);
        const QVariantMap answer = p.model.saveProfile(draft("maybe", "Maybe"));
        expect("one that is not in is told", !answer.value("ok").toBool() && !answer.value("uncertain").toBool()
                                                 && answer.value("error") == "It was not saved. The log says why.");
    }
    expect("and leaves no key file", key_files("maybe").isEmpty() && p.other.count() == 0);

    const QVariantMap form = p.fresh("maybe", "Maybe");
    QVariantMap answer;
    {
        const UnknownSave unknown(true);
        answer = p.model.saveProfile(form);
    }
    expect("nobody can tell", !answer.value("ok").toBool() && answer.value("uncertain").toBool());
    expect("its key file stays",
           key_files("maybe").size() == 1 && QFileInfo::exists(compiled_path(p.other.stored("maybe"))));
    expect("the same again", p.save(form));
    expect("is no second one", p.other.count() == 1 && p.model.count() == 1 && starts(p.model, "maybe"));
    p.drop("maybe");
}

/* A new profile that nobody could tell the save of: its form saves it once, and what the form has otherwise by then is an
   edit of it. */
void
test_an_uncertain_profile_again() {
    Profiles p;
    for (const bool happens : {false, true}) {
        const QVariantMap form = p.fresh("maybe", "Maybe");
        {
            const UnknownSave unknown(happens);
            expect("nobody can tell", p.model.saveProfile(form).value("uncertain").toBool());
            const QStringList files = key_files("maybe");
            expect("not yet either, and no file is made for it", !p.save(form) && key_files("maybe") == files);
        }
        QVariantMap later = form;
        later.insert("force", -1);
        expect("with another force by now", p.save(later));
        const QJsonObject stored = p.other.stored("maybe");
        expect("one profile with that",
               p.other.count() == 1 && p.model.count() == 1 && stored["force"] == -1 && starts(p.model, "maybe"));
        expect("what was made for one that is not in is gone", key_files("maybe").size() == (happens ? 2 : 1));
        p.drop("maybe");
    }

    /* One with the same id and other keys is there by then: it is not the one that was tried. */
    const QVariantMap form = p.fresh("maybe", "Maybe");
    {
        const UnknownSave unknown(false);
        expect("nobody can tell", p.model.saveProfile(form).value("uncertain").toBool());
    }
    const QJsonObject theirs{{"uid", "maybe"}, {"label", "Maybe"}, {"protocol", "p25"}, {"mode", "none"}};
    expect("theirs", p.other.add(theirs) == "maybe");
    for (int i = 0; i < 2; ++i) {
        const QVariantMap answer = p.model.saveProfile(form);
        expect("refused", !answer.value("ok").toBool() && answer.value("reason") == "clash");
    }
    expect("and left alone", p.other.stored("maybe")["mode"] == "none" && key_files("maybe").isEmpty());
    p.drop("maybe");
}

/* A new profile whose id is there by now is no edit of what is there, however often its form says it, also when the
   library could not be read before. */
void
test_a_new_profile_is_no_edit() {
    Profiles p;
    {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
    }
    expect("theirs", !p.other.add({{"uid", "late"}, {"label", "Theirs"}, {"mode", "none"}}).isEmpty());
    const QVariantMap form = p.fresh("late", "Mine");
    for (int i = 0; i < 2; ++i) {
        expect("refused", !p.save(form) && p.other.stored("late")["label"] == "Theirs" && key_files("late").isEmpty());
    }
    expect("tidy", p.other.remove("late") == Status::Ok);
    (void)QDir(folder_of("late")).removeRecursively();
    SharedLists::instance()->readAgain();
}

/* An edit that nobody could tell the end of is its form's: that goes on from it, and another form knows nothing of it. */
void
test_an_uncertain_edit_again() {
    for (const bool happens : {false, true}) {
        Profiles p;
        expect("saved", p.save(draft("edit", "Edit")));
        const QString newer(32, 'D');
        const auto with_key = [](QVariantMap form, const QVariant& material) {
            QVariantMap key = form.value("keys").toList().constFirst().toMap();
            key.remove("material");
            if (material.isValid()) {
                key.insert("material", material);
            }
            form.insert("keys", QVariantList{key});
            return form;
        };
        const auto stored_key = [&p]() -> QJsonValue {
            return p.other.stored("edit")["keys"].toArray().at(0).toObject()["material"];
        };
        QVariantMap form = with_key(p.model.get("edit"), newer);
        {
            const UnknownSave unknown(happens);
            expect("nobody can tell", p.model.saveProfile(form).value("uncertain").toBool());
        }
        QVariantMap second = p.model.get("edit"); // the same profile opened again, and nothing but its label changed
        second.insert("label", "Second");
        expect("another form", happens ? !p.save(second) : p.save(second)); // its reference is another one by now
        expect("gets no key of it", stored_key() == (happens ? newer : QString(kMaterial)));
        if (happens) {
            form = with_key(form, {}); // a key that stays blank is the one that it saved
            form.insert("label", "Newest");
            expect("the form goes on", p.save(form) && p.other.stored("edit")["label"] == "Newest");
            expect("with its key", stored_key() == newer && starts(p.model, "edit"));
        }
        p.drop("edit");
    }
}

/* Loaded without its compiled form: that it was saved with one tells its content, not the reference that it had. */
void
test_an_uncertain_compiling() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Profiles);
        QJsonObject record = QJsonObject::fromVariantMap(draft("bare", "Bare"));
        record["runtimeRef"] = "11111111-2222-3333-4444-555555555555";
        expect("one without", other.add(record) == "bare");
        {
            const UncertainSaves uncertain(happens);
            SharedLists::instance()->readAgain();
            const Profiles p;
            expect("it starts when it is in", starts(p.model, "bare") == happens);
        }
        expect("with its file, or none",
               key_files("bare").size() == (happens ? 1 : 0) && other.stored("bare").contains("compiled") == happens);
        Profiles p;
        p.drop("bare");
    }
}

/* An attached key file is the one that was picked, and is the user's. */
void
test_an_attached_file() {
    Profiles p;
    const QString path = make_import("attached.csv", "key_id,key\n11,1122334455\n");
    const auto form = [&path](const QString& mark) {
        QVariantMap out = draft("csv", "Attached");
        out.remove("keys");
        out.insert("keySource", "csv");
        out.insert("legacyCsvHex", true);
        out.insert("legacyCsvPath", path);
        out.insert("pickedFiles", QVariantMap{{"legacyCsvPath", QVariantMap{{"path", path}, {"mark", mark}}}});
        return out;
    };
    const auto mark = [&path] {
        const dsd_library::PickedFile now = dsd_library::pick_file(dsd_qt::to_text(path));
        return dsd_qt::file_mark_text(now.mark, now.record);
    };
    const QString picked = mark();
    expect("another file is there", write_file(path, "key_id,key\n12,5566778899\n13,5566778899\n") && mark() != picked);
    expect("that one is not taken", !p.save(form(picked)) && p.other.count() == 0);
    expect("picked again", p.save(form(mark())) && compiled_path(p.other.stored("csv")) == path);
    QVariantMap left = draft("left", "Left");
    left.insert("legacyCsvPath", path);
    expect("one that is left again is not named", p.save(left) && !p.other.stored("left").contains("legacyCsvPath"));
    expect("removed", p.model.removeProfile("left").value("ok").toBool());
    expect("an edit without a file", p.edit("csv", {{"label", "Other name"}}));
    expect("one that is not used now stays named",
           p.edit("csv", {{"mode", "none"}}) && p.other.stored("csv")["legacyCsvPath"] == path);

    /* A pick of a mode that was left again is nobody's, with its format, and is not looked at. */
    const QString second = make_import("second.csv", "key_id,key\n11,1122334455\n");
    const QVariantMap stale{{"legacyCsvPath", QVariantMap{{"path", second}, {"mark", picked}}}};
    expect("saved without it", p.edit("csv", {{"mode", "none"},
                                              {"legacyCsvPath", second},
                                              {"legacyCsvHex", false},
                                              {"pickedFiles", stale},
                                              {"label", "Left"}}));
    expect("with the one it had, and its format", p.other.stored("csv")["legacyCsvPath"] == path
                                                      && p.other.stored("csv")["legacyCsvHex"] == true
                                                      && p.other.stored("csv")["label"] == "Left");
    const QVariantMap again{{"legacyCsvPath", QVariantMap{{"path", path}, {"mark", picked}}}};
    expect("nor is the same file that was picked again",
           p.edit("csv", {{"mode", "none"}, {"legacyCsvPath", path}, {"pickedFiles", again}, {"label", "Left again"}}));
    expect("one that is taken out is out",
           p.edit("csv", {{"legacyCsvPath", ""}}) && p.other.stored("csv")["legacyCsvPath"].toString().isEmpty());
    expect("removed", p.model.removeProfile("csv").value("ok").toBool() && p.other.count() == 0);
    expect("the user's file stays", QFileInfo::exists(path));
}

/* A mapping that the user took out is out, also when the protocol that had it changes with it. */
void
test_a_mapping_that_is_taken_out() {
    Profiles p;
    const QString path = make_import("mapping.csv", "tg_dec,keyid_hex\n1001,11\n");
    const dsd_library::PickedFile now = dsd_library::pick_file(dsd_qt::to_text(path));
    QVariantMap form = draft("map", "Map");
    form.insert("protocol", "dmr");
    form.insert("mappingCsvPath", path);
    form.insert("pickedFiles",
                QVariantMap{{"mappingCsvPath",
                             QVariantMap{{"path", path}, {"mark", dsd_qt::file_mark_text(now.mark, now.record)}}}});
    expect("saved", p.save(form) && p.other.stored("map")["mappingCsvPath"] == path);
    expect("both changes go in", p.edit("map", {{"mappingCsvPath", ""}, {"protocol", "p25"}})
                                     && p.other.stored("map")["protocol"] == "p25" && starts(p.model, "map"));
    p.drop("map");
}

/* Nothing could be read as the window started: a new profile goes into what is there now. */
void
test_nothing_was_read() {
    const QString file = config_path("library/decryption_profiles.json");
    const QString away = config_path("profiles.away");
    expect("they cannot be read", write_file(file, "[]") && QFile::rename(file, away) && QDir().mkdir(file));
    SharedLists::instance()->readAgain();
    Profiles p;
    expect("refused while they cannot be", !p.save(draft("unread", "Unread")) && key_files("unread").isEmpty());
    expect("they can be again", QDir().rmdir(file) && QFile::rename(away, file));
    expect("saved", p.save(draft("unread", "Unread")) && p.other.count() == 1);
    p.drop("unread");
}

/* A key file is in the clear, so it goes into no folder that leads elsewhere or that others can read. */
void
test_where_key_files_go() {
#ifndef Q_OS_WIN
    Profiles p;
    const QString all = config_path("library/decryption");
    const QString other = config_path("elsewhere");
    expect("another folder", (QFileInfo::exists(all) || QDir().mkpath(all)) && QDir().mkpath(other));
    expect("a link to it", QFile::link(other, folder_of("link")));
    expect("nothing goes there", !p.save(draft("link", "Link")) && QDir(other).isEmpty() && p.other.count() == 0);
    expect("no link", QFile::remove(folder_of("link")) && QDir().mkpath(folder_of("open")));
    constexpr QFileDevice::Permissions everybody =
        QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner | QFileDevice::ReadGroup
        | QFileDevice::ExeGroup | QFileDevice::ReadOther | QFileDevice::ExeOther;
    expect("for everybody", QFile::setPermissions(folder_of("open"), everybody) && p.save(draft("open", "Open")));
    expect("the user's alone",
           (QFile::permissions(folder_of("open")) & (QFileDevice::ReadGroup | QFileDevice::ReadOther))
               == QFileDevice::Permissions());
    p.drop("open");

    const QString library = config_path("library");
    const QString moved = config_path("library.moved");
    expect("the library is a link", QFile::rename(library, moved) && QFile::link(moved, library));
    const QVariantMap answer = p.model.saveProfile(draft("new", "New"));
    expect("nothing is made there", !answer.value("ok").toBool() && !QFileInfo::exists(moved + "/decryption/new"));
    expect("which is said", !answer.value("error").toString().isEmpty());
    expect("as it was", QFile::remove(library) && QFile::rename(moved, library) && QDir(other).removeRecursively());
    SharedLists::instance()->readAgain();
#endif
}

void
test_a_removal() {
    Profiles p;
    expect("saved", p.save(draft("gone", "Gone")));
    const QString earlier = compiled_path(p.other.stored("gone"));
    expect("saved again", p.edit("gone", {{"label", "Gone 2"}}));
    const QString last = compiled_path(p.other.stored("gone"));
    const QString map = config_path("elsewhere.csv");
    expect("one from elsewhere", write_file(map, "tg_dec,keyid_hex\n"));
    QJsonObject compiled = p.other.stored("gone")["compiled"].toObject();
    compiled["dmrTgKeyCsvPath"] = map;
    expect("is in it", p.other.change("gone", {{"compiled", compiled}}) == Status::Ok);
    expect("not as it was shown", !p.model.removeProfile("gone").value("ok").toBool() && QFileInfo::exists(last));
    SharedLists::instance()->readAgain();
    expect("removed",
           p.model.removeProfile("gone").value("ok").toBool() && p.other.count() == 0 && p.model.count() == 0);
    expect("with what its form names there",
           !QFileInfo::exists(last) && QFileInfo::exists(earlier) && QFileInfo::exists(map));
    expect("tidy", QDir(folder_of("gone")).removeRecursively() && QFile::remove(map));

    /* A second profile has the first one's file for its attached keys. */
    expect("saved", p.save(draft("gone", "Gone")));
    const QString lent = compiled_path(p.other.stored("gone"));
    const QJsonObject borrower{{"uid", "other"},     {"label", "Other"},      {"mode", "automatic"},
                               {"keySource", "csv"}, {"legacyCsvPath", lent}, {"compiled", QJsonObject()}};
    expect("another profile", write_file(config_path("library/decryption_profiles.json"),
                                         QJsonDocument(QJsonArray{p.other.stored("gone"), borrower}).toJson()));
    SharedLists::instance()->readAgain();
    expect("removed", p.model.removeProfile("gone").value("ok").toBool());
    expect("a file that is named stays", p.other.count() == 1 && QFileInfo::exists(lent));
    expect("tidy", p.other.remove("other") == Status::Ok && QDir(folder_of("gone")).removeRecursively());
    SharedLists::instance()->readAgain();

    expect("saved", p.save(draft("gone", "Gone")));
    QVariantMap answer;
    {
        const UnknownSave unknown(true);
        answer = p.model.removeProfile("gone");
    }
    expect("nobody can tell", !answer.value("ok").toBool() && answer.value("uncertain").toBool());
    expect("nothing goes then", key_files("gone").size() == 1 && p.other.count() == 0);
    expect("asked again it is gone, with its file",
           p.model.removeProfile("gone").value("ok").toBool() && p.model.count() == 0 && key_files("gone").isEmpty());
    expect("saved", p.save(draft("gone", "Gone")));
    {
        const UncertainSaves uncertain(false);
        answer = p.model.removeProfile("gone");
    }
    expect("one that is there stays, with its file", !answer.value("ok").toBool() && !answer.value("uncertain").toBool()
                                                         && p.model.count() == 1 && key_files("gone").size() == 1
                                                         && starts(p.model, "gone"));
    p.drop("gone");
}

/* Has the file @p path as it was made some hours ago. */
void
make_old(const QString& path) {
    QFile file(path);
    expect("of before",
           file.open(QIODevice::ReadWrite)
               && file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-7200), QFileDevice::FileModificationTime));
}

/* A key file that a program left some hours ago, in the folder of the profile @p uid. */
QString
left_key_file(const QString& uid) {
    const QString path = folder_of(uid) + "/0a0b0c0d-0000-4000-8000-000000000001.hex.csv";
    expect("a file", QDir().mkpath(folder_of(uid)) && write_file(path, "1,2\n"));
    make_old(path);
    return path;
}

int g_said = 0;

/* Profiles that are not whole keep the files, which is in the log, and it is tried again. */
void
test_key_files_beside_damaged_profiles() {
    const QString left = left_key_file("earlier");
    const QString file = config_path("library/decryption_profiles.json");
    dsd_neo_log_set_tap([](dsd_neo_log_level_t /*level*/, const char* text,
                           void* /*ctx*/) { g_said += QByteArray(text).contains("key files stay") ? 1 : 0; },
                        nullptr);
    expect("damaged", write_file(file, "[null]"));
    SharedLists::instance()->readAgain();
    const Profiles p;
    dsd_neo_log_set_tap(nullptr, nullptr);
    expect("it stays, which is said", QFileInfo::exists(left) && g_said == 1);
    expect("whole", write_file(file, "[]"));
    SharedLists::instance()->readAgain();
    expect("it is gone then", !QFileInfo::exists(left));
    expect("tidy", QDir(folder_of("earlier")).removeRecursively());
}

/* Another program has the library right after the profile was removed from it. */
void
test_key_files_that_could_not_go() {
    Profiles p;
    expect("saved", p.save(draft("held", "Held")));
    const QString left = left_key_file("held");
    const QString other = left_key_file("another");
    /* One is saved twice, with another key. */
    expect("saved", p.save(draft("twice", "Twice")));
    const QString first = compiled_path(p.other.stored("twice"));
    const QVariantMap key{{"uid", "k1"},
                          {"label", "One"},
                          {"keyId", 17},
                          {"kind", "aes128"},
                          {"material", "0F0E0D0C0B0A09080706050403020100"}};
    expect("saved again", p.edit("twice", {{"keys", QVariantList{key}}}));
    const QString second = compiled_path(p.other.stored("twice"));
    make_old(first);
    make_old(second);
    {
        const LockAfterSave busy;
        expect("removed", p.model.removeProfile("held").value("ok").toBool());
        expect("its files are there", key_files("held").size() == 2 && QFileInfo::exists(other));
    }
    SharedLists::instance()->readAgain();
    expect("they go as the lists are read", !QFileInfo::exists(left) && !QFileInfo::exists(other));
    expect("one of just now stays for a while", key_files("held").size() == 1);
    expect("the key that was replaced is gone", first != second && !QFileInfo::exists(first));
    expect("the one of now is not", QFileInfo::exists(second) && starts(p.model, "twice"));
    p.drop("twice");
    expect("tidy", QDir(folder_of("held")).removeRecursively());
}

QJsonObject
site_with_key() {
    return {{"name", "County"},         {"sourceType", "rtltcp"}, {"host", "radio.example"}, {"port", 1234},
            {"freqMhz", "851.5"},       {"decodeFlag", "-ft"},    {"encKeyType", "hex"},     {"encForceKey", 0},
            {"encKeyValue", kMaterial}, {"keyCsvPath", ""}};
}

/* A decoder that notes what it is started with. */
class NotingHost : public dsd_qt::DecoderHost {
  public:
    QStringList last;

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& argv) override {
        last = argv;
        return false;
    }

    void
    stop() override {}
};

/* A system that is given the profile "direct", a list that has the system with it, and one that gives it its own. */
struct Starts {
    OtherProgram systems{Store::Systems};
    OtherProgram lists{Store::ScanLists};
    QString system;
    QString list;
    Profiles p;
    dsd_qt::AppPrefs prefs;
    NotingHost host;

    Starts() {
        expect("saved", p.save({{"uid", "direct"},
                                {"label", "Direct"},
                                {"protocol", "p25"},
                                {"mode", "direct"},
                                {"force", 0},
                                {"directType", "hex"},
                                {"directValue", kMaterial}}));
        system = systems.add({{"name", "County"},
                              {"sourceType", "rtltcp"},
                              {"host", "radio.example"},
                              {"port", 1234},
                              {"freqMhz", "851.5"},
                              {"decodeFlag", "-ft"},
                              {"decryptionProfileUid", "direct"}});
        list = lists.add({{"name", "Evening"},
                          {"sourceType", "rtltcp"},
                          {"host", "radio.example"},
                          {"port", 1234},
                          {"entries", QJsonArray{entry("inherit")}}});
        SharedLists::instance()->readAgain();
    }

    ~Starts() {
        (void)lists.remove(list);
        (void)systems.remove(system);
        p.drop("direct");
    }

    Starts(const Starts&) = delete;
    Starts& operator=(const Starts&) = delete;

    QJsonObject
    entry(const QString& mode) const {
        return {{"id", "0a0b0c0d-0000-4000-8000-0000000000e1"},
                {"kind", "system"},
                {"systemUid", system},
                {"enabled", true},
                {"decryptionMode", mode},
                {"decryptionProfileUid", mode == "inherit" ? "" : "direct"}};
    }

    void
    give_key(QChar digit) {
        expect("another key", p.other.change("direct", {{"directValue", QString(32, digit)}}) == Status::Ok);
    }

    bool
    shows_key(QChar digit) const {
        return p.model.configuration("direct", nullptr).value("encKeyValue").toString() == QString(32, digit);
    }
};

/* The window's way to start the system, or the list, each time as it is shown then. */
struct Start {
    Starts& all;
    QString kind;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::SessionArgsBuilder builder{&all.prefs};
    dsd_qt::ScanListStarter starter{&all.prefs, &systems};

    Start(Starts* starts, QString what) : all(*starts), kind(std::move(what)) {
        builder.setSavedSystems(&systems);
        builder.setDecryptionProfiles(&all.p.model);
        starter.setDecryptionProfiles(&all.p.model);
    }

    QVariantMap
    shown() const {
        return kind == "saved" ? systems.getByUid(all.system) : lists.getByUid(all.list);
    }

    bool
    begin() {
        return builder.beginStart(shown(), kind, {}, &all.host).value("began").toBool();
    }

    /* The refusal without one, for a session that runs. */
    QString
    refusal() const {
        return builder.changedStart(shown(), kind).value("errorText").toString();
    }

    /* Whether the decoder was asked to start. */
    bool
    asks() {
        all.host.last.clear();
        const QVariantMap map = shown();
        (void)(kind == "saved" ? builder.start(map, &all.host, kind) : starter.start(map, &all.host));
        return !all.host.last.isEmpty();
    }
};

/* A start is made from the profile that is shown, and only when that is the one that is stored. */
void
check_starts_with_what_is_stored(Starts* all, const QString& kind) {
    Start way(all, kind);
    const QByteArray of = kind.toUtf8();
    expect(of + ": it starts", way.asks());
    all->give_key('A');
    expect(of + ": a session that runs is not stopped for it", !way.refusal().isEmpty() && all->shows_key('A'));
    expect(of + ": then it would be", way.refusal().isEmpty());
    all->give_key('B');
    expect(of + ": the start comes to nothing", !way.asks() && all->shows_key('B'));
    expect(of + ": then it goes", way.asks());
    expect(of + ": begun", way.begin());
    all->give_key('C');
    expect(of + ": nor right before the end", !way.asks());
    dsd_qt::SessionArgsBuilder::endStart();
    expect(of + ": then it goes too", way.asks());

    /* Nor on lists that are not whole: who knows what the profile was. */
    const QString file = config_path("library/decryption_profiles.json");
    const QJsonObject whole = all->p.other.stored("direct");
    expect("damaged", write_file(file, QJsonDocument(QJsonArray{whole, QJsonValue()}).toJson()));
    expect(of + ": damaged", !way.refusal().isEmpty() && !way.asks());
    expect("whole", write_file(file, QJsonDocument(QJsonArray{whole}).toJson()));
    SharedLists::instance()->readAgain();
    expect(of + ": whole", way.asks());
    {
        const FailingReads failing;
        expect(of + ": nothing can be read", !way.refusal().isEmpty() && !way.asks());
    }
    /* The window could not read the profiles, and they are there: that is no profile that is gone. */
    SharedLists::instance()->readAgain();
    expect(of + ": and again", way.asks());
    expect("none", write_file(file, "[]"));
    SharedLists::instance()->readAgain();
    expect("none is shown", all->p.model.count() == 0);
    expect("there", write_file(file, QJsonDocument(QJsonArray{whole}).toJson()));
    expect(of + ": one that is not shown", !way.refusal().isEmpty() && all->p.model.count() == 1 && way.asks());
}

void
test_a_start_goes_by_what_is_stored() {
    Starts all;
    check_starts_with_what_is_stored(&all, "saved");
    check_starts_with_what_is_stored(&all, "scan");
    expect("its own", all.lists.change(all.list, {{"entries", QJsonArray{all.entry("profile")}}}) == Status::Ok);
    expect("the system has none", all.systems.change(all.system, {{"decryptionProfileUid", ""}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    check_starts_with_what_is_stored(&all, "scan");

    /* What a list does not use is no reason. */
    expect("no keys", all.lists.change(all.list, {{"entries", QJsonArray{all.entry("none")}}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    Start way(&all, "scan");
    all.give_key('D');
    expect("a list without it starts", way.refusal().isEmpty() && way.asks());
}

/* A profile that cannot be used is told before a session that runs is stopped for the list, as the start tells it. */
void
test_a_list_with_a_profile_that_cannot_be_used() {
    Starts all;
    Start way(&all, "scan");
    way.starter.setListLookup([&way](const QString& uid) { return way.lists.getByUid(uid); });
    const auto told = [&way, &all] { return way.starter.preflightBundle(all.list, {}).value("message").toString(); };
    QJsonObject compiled = all.p.other.stored("direct")["compiled"].toObject();
    const QJsonObject whole = compiled;
    compiled["keysHexCsvPath"] = config_path("gone.csv");
    QJsonObject vendor = whole;
    vendor["decryptionSelectionMode"] = "vendor";
    QJsonObject of_another = whole;
    of_another["decryptionProtocol"] = "dmr";
    const QString file = config_path("library/decryption_profiles.json");
    for (const char* const mode : {"inherit", "profile", "none"}) {
        const QByteArray of = mode;
        QJsonObject profile = all.p.other.stored("direct");
        profile["compiled"] = whole;
        expect("its file is there", write_file(file, QJsonDocument(QJsonArray{profile}).toJson()));
        expect("the entry", all.lists.change(all.list, {{"entries", QJsonArray{all.entry(mode)}}}) == Status::Ok);
        SharedLists::instance()->readAgain();
        expect(of + ": it can start", told().isEmpty());
        for (const QJsonObject& unusable : {compiled, vendor, of_another}) {
            profile["compiled"] = unusable;
            expect("it cannot be used", write_file(file, QJsonDocument(QJsonArray{profile}).toJson()));
            SharedLists::instance()->readAgain();
            const QString why = way.starter.validate(way.shown()).value("error").toString();
            expect(of + ": only where it is used", why.isEmpty() == (of == "none"));
            expect(of + ": the same as the start says", why.isEmpty() ? told().isEmpty() : told().endsWith(why));
        }
    }
}

/* A profile that was never compiled, beside what is no profile: it is compiled once that is gone, and a start reads the
   profiles again for it. */
void
test_a_start_from_profiles_that_are_whole_again() {
    Starts all;
    Start way(&all, "saved");
    const QString file = config_path("library/decryption_profiles.json");
    QJsonObject profile = all.p.other.stored("direct");
    profile.remove("compiled");
    expect("damaged", write_file(file, QJsonDocument(QJsonArray{profile, QJsonValue()}).toJson()));
    SharedLists::instance()->readAgain();
    expect("it is shown, and not compiled", all.p.model.count() == 1 && !starts(all.p.model, "direct"));
    expect("whole", write_file(file, QJsonDocument(QJsonArray{profile}).toJson()));
    expect("it starts", way.asks());
}

/* A profile can have the id of its system. When it changes, the list that uses it is named, and not the one that has the
   system without keys. */
void
test_which_list_uses_the_profile() {
    Starts all;
    Start way(&all, "scan");
    const QString file = config_path("library/decryption_profiles.json");
    QJsonObject profile = all.p.other.stored("direct");
    profile["uid"] = all.system;
    expect("the same id", write_file(file, QJsonDocument(QJsonArray{all.p.other.stored("direct"), profile}).toJson()));
    expect("without keys", all.lists.change(all.list, {{"entries", QJsonArray{all.entry("none")}}}) == Status::Ok);
    const QJsonObject own{{"id", "0a0b0c0d-0000-4000-8000-0000000000e2"},
                          {"kind", "freq"},
                          {"protocol", "p25"},
                          {"freqMhz", "852.5"},
                          {"enabled", true},
                          {"decryptionMode", "profile"},
                          {"decryptionProfileUid", all.system}};
    QJsonObject second = all.lists.stored(all.list);
    second.remove("uid");
    second["name"] = "Night";
    second["entries"] = QJsonArray{own};
    const QString night = all.lists.add(second);
    SharedLists::instance()->readAgain();
    expect("another program changes it", all.p.other.change(all.system, {{"label", "Theirs"}}) == Status::Ok);
    const QVariantMap refused =
        way.builder.beginStart(way.shown(), "scan", QVariantList{way.lists.getByUid(night)}, &all.host);
    dsd_qt::SessionArgsBuilder::endStart();
    expect("the list that uses it", !night.isEmpty() && refused.value("uid").toString() == night);
    expect("tidy", all.lists.remove(night) == Status::Ok);
}

/* A session that runs gets the profile as it is stored, and whether it can have it at all is decided by that. */
void
test_a_session_gets_what_is_stored() {
    Starts all;
    dsd_qt::CommandBridge bridge;
    bridge.setDecryptionProfiles(&all.p.model);
    const auto refusal = [&bridge] { return bridge.applyDecryptionProfile("direct", 0, {}).value("error").toString(); };
    expect("it can have it", refusal().isEmpty());
    const QJsonObject direct = all.p.other.stored("direct")["compiled"].toObject();
    QJsonObject vendor = direct;
    vendor["decryptionSelectionMode"] = "vendor";
    expect("a vendor's", all.p.other.change("direct", {{"mode", "vendor"}, {"compiled", vendor}}) == Status::Ok);
    const QString changed = QStringLiteral("The profile was changed meanwhile. Apply it again.");
    expect("it was changed", refusal() == changed);
    expect("then it says what is wrong", refusal().startsWith("Vendor keystream profiles require Stop"));
    expect("and back", all.p.other.change("direct", {{"mode", "direct"}, {"compiled", direct}}) == Status::Ok);
    expect("the old one decides nothing", refusal() == changed);
    expect("then it can", refusal().isEmpty());
    const QString file = config_path("library/decryption_profiles.json");
    const QJsonObject whole = all.p.other.stored("direct");
    /* A vendor's whose compiled form does not say so would take the keys of the session away. */
    vendor.remove("decryptionSelectionMode");
    vendor["encKeyType"] = "";
    vendor["decryptionVendorArgs"] = QJsonArray{"-5", "0A0A0A0A0B0B0B0B"};
    QJsonObject incomplete = whole;
    incomplete["compiled"] = vendor;
    for (const char* const mode : {"vendor", "direct"}) {
        incomplete["mode"] = mode;
        expect("incomplete", write_file(file, QJsonDocument(QJsonArray{incomplete}).toJson()));
        SharedLists::instance()->readAgain();
        expect("it is refused as a vendor's", refusal().startsWith("Vendor keystream profiles require Stop"));
    }
    expect("none", write_file(file, "[]"));
    SharedLists::instance()->readAgain();
    expect("there", write_file(file, QJsonDocument(QJsonArray{whole}).toJson()));
    expect("one that is not shown was not read", refusal() == changed && refusal().isEmpty());
    {
        const FailingReads failing;
        expect("nothing can be read", refusal() == "Your lists could not be read just now. Try again.");
    }
}

/* Another program saves an edit of its own right after one that failed, before anybody has looked. Both began with the same
   reference, and say the same of some fields. */
void
test_an_edit_that_another_program_made() {
    Profiles p;
    expect("saved", p.save(draft("both", "Both")));
    QVariantMap form = p.model.get("both");
    form.insert("force", -1);
    QJsonObject theirs = p.other.stored("both");
    theirs["force"] = -1;
    theirs["pastRuntimeRefs"] = QJsonArray{theirs["runtimeRef"]};
    theirs["runtimeRef"] = "11111111-2222-3333-4444-555555555555";
    const QStringList files = key_files("both");
    QVariantMap answer;
    {
        const UncertainSaves uncertain([&theirs]() {
            expect("theirs", write_file(config_path("library/decryption_profiles.json"),
                                        QJsonDocument(QJsonArray{theirs}).toJson()));
        });
        answer = p.model.saveProfile(form);
    }
    expect("it is not taken for this one", !answer.value("ok").toBool() && !answer.value("uncertain").toBool());
    expect("and is left alone", p.other.stored("both") == theirs && key_files("both") == files);
    p.drop("both");
}

/* A removal that did not happen, asked again after another program changed the profile. */
void
test_a_removal_of_what_was_shown() {
    Profiles p;
    expect("saved", p.save(draft("kept", "Kept")));
    {
        const UnknownSave unknown(false);
        expect("nobody can tell", p.model.removeProfile("kept").value("uncertain").toBool());
    }
    expect("the other changes it", p.other.change("kept", {{"label", "Theirs"}}) == Status::Ok);
    expect("what nobody saw is not removed",
           p.model.removeProfile("kept").value("reason") == "clash" && p.other.stored("kept")["label"] == "Theirs");
    expect("it is shown by now", p.model.get("kept").value("label") == "Theirs");
    expect("and can be removed then", p.model.removeProfile("kept").value("ok").toBool() && p.other.count() == 0);
}

int g_reads = 0;
int g_reads_before_failing = 0;

/* The same, and the lists can be read once by then and not again: nobody says that it is gone. */
void
test_a_removal_that_cannot_be_looked_at() {
    Profiles p;
    expect("saved", p.save(draft("kept", "Kept")));
    {
        const UnknownSave unknown(false);
        expect("nobody can tell", p.model.removeProfile("kept").value("uncertain").toBool());
    }
    const auto count = [](dsd_library::FileStep step, const char* /*path*/) {
        const bool reads = step == dsd_library::FileStep::Read;
        g_reads += reads ? 1 : 0;
        errno = EIO;
        return reads && g_reads > g_reads_before_failing ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
    };
    g_reads = 0;
    g_reads_before_failing = 1000;
    dsd_library::step_hook_for_test(count);
    dsd_library::Library once;
    expect("one reading", once.load() == Status::Ok && g_reads > 0);
    g_reads_before_failing = g_reads;
    g_reads = 0;
    const QVariantMap answer = p.model.removeProfile("kept");
    dsd_library::step_hook_for_test(nullptr);
    expect("it is not said to be gone", !answer.value("ok").toBool() && p.other.count() == 1);
    SharedLists::instance()->readAgain();
    p.drop("kept");
}

/* A session has the reference that the profile was compiled with, which need not be the one that it has now. */
void
test_the_reference_that_a_session_has() {
    Profiles p;
    expect("saved", p.save(draft("told", "Told")));
    const QString told = p.other.stored("told")["compiled"].toObject()["decryptionProfileRef"].toString();
    expect("another program gives it another one",
           p.other.change("told", {{"runtimeRef", "11111111-2222-4333-8444-555555555555"}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("an edit", p.edit("told", {{"label", "Told again"}}));
    const QJsonArray past = p.other.stored("told")["pastRuntimeRefs"].toArray();
    expect("knows both", past.contains(told) && past.contains("11111111-2222-4333-8444-555555555555"));
    p.drop("told");
}

/* What was made for an uncertain edit can be in use by a session by the time that another program's edit is there. */
void
test_key_files_of_an_edit_that_a_session_has() {
    Profiles p;
    expect("saved", p.save(draft("used", "Used")));
    QVariantMap form = p.model.get("used");
    form.insert("force", -1);
    QJsonObject theirs = p.other.stored("used");
    theirs["runtimeRef"] = "11111111-2222-4333-8444-555555555555";
    const qsizetype files = key_files("used").size();
    expect("a session", dsd_managed_session_begin() == DSD_MANAGED_OK);
    {
        const UncertainSaves uncertain([&theirs]() {
            expect("theirs", write_file(config_path("library/decryption_profiles.json"),
                                        QJsonDocument(QJsonArray{theirs}).toJson()));
        });
        expect("it is not in", !p.save(form));
    }
    expect("its file stays", key_files("used").size() == files + 1);
    dsd_managed_session_end();
    p.drop("used");
}

/* A number is not the key that the same digits are. */
void
test_a_key_that_became_a_number() {
    Profiles p;
    const QVariantMap direct{{"uid", "digits"}, {"label", "Digits"},   {"protocol", "dmr"},          {"mode", "direct"},
                             {"force", 0},      {"directType", "hex"}, {"directValue", "0000000001"}};
    expect("saved", p.save(direct) && starts(p.model, "digits"));
    expect("a number", p.other.change("digits", {{"directValue", 1}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    OtherProgram other(Store::Profiles);
    const DecryptionProfilesModel anew;
    QString error;
    QString fresh;
    expect("the window says what one says that has just started",
           p.model.configuration("digits", &error) == anew.configuration("digits", &fresh) && error == fresh);
    p.drop("digits");
}

/* Two that were brought without their compiled form, and nobody can tell of the first save. */
void
test_compiled_one_by_one() {
    OtherProgram other(Store::Profiles);
    QJsonObject record = QJsonObject::fromVariantMap(draft("one", "One"));
    expect("one", other.add(record) == "one");
    record["uid"] = "two";
    expect("and another", other.add(record) == "two");
    Profiles p;
    {
        const UnknownSave unknown(false);
        SharedLists::instance()->readAgain();
        expect("nothing is made for the second one then", key_files("two").isEmpty());
    }
    SharedLists::instance()->readAgain();
    expect("the next reading has both", starts(p.model, "one") && starts(p.model, "two"));
    expect("each once", key_files("one").size() == 1 && key_files("two").size() == 1);
    p.drop("one");
    p.drop("two");
}

/* This program has no slot when the lists are read, as another one is reading: that is no reason for later. */
void
test_a_slot_that_was_taken() {
    Profiles p;
    dsd_file_lock* reading = nullptr;
    expect("another program reads",
           dsd_managed_lock(1, dsd_realtime_mono_ns() + 20000000000ULL, &reading) == DSD_MANAGED_OK);
    {
        const NoPatience at_once;
        (void)dsd_managed_session_begin();
        dsd_managed_session_end();
        SharedLists::instance()->readAgain();
    }
    expect("there is no slot", dsd_managed_has_slot() == 0);
    expect("so nothing can be changed", SharedLists::instance()->shown().may_change() == Status::ReadOnly);
    dsd_file_lock_release(reading);
    expect("saved all the same", p.save(draft("slot", "Slot")) && p.other.count() == 1);
    p.drop("slot");
}

/* What is there after a clash is shown, so that who opens the profile anew can go on. */
void
test_a_clash_shows_what_is_there() {
    Profiles p;
    expect("saved", p.save(draft("seen", "Seen")));
    QVariantMap form = p.model.get("seen");
    form.insert("label", "Mine");
    expect("the other changes it", p.other.change("seen", {{"label", "Theirs"}}) == Status::Ok);
    expect("refused", p.model.saveProfile(form).value("reason") == "clash");
    expect("theirs is shown", p.model.get("seen").value("label") == "Theirs");
    expect("the open form has what it began with", p.model.saveProfile(form).value("reason") == "clash");
    expect("another one goes on", p.edit("seen", {{"label", "Ours"}}) && p.other.stored("seen")["label"] == "Ours");
    p.drop("seen");
}

/* Two systems have one key file, which is another one by the time that the second gets its profile. */
void
test_a_key_file_that_changes_in_between() {
    OtherProgram systems(Store::Systems);
    const QString path = make_import("both.csv", "key_id,key\n11,1122334455\n");
    QJsonObject site = site_with_key();
    site["encKeyType"] = "";
    site["encKeyValue"] = "";
    site["keyCsvPath"] = path;
    site["keyCsvHex"] = true;
    const QStringList uids{"0a0b0c0d-0000-4000-8000-000000000001", "0a0b0c0d-0000-4000-8000-000000000002"};
    QJsonArray both;
    for (const QString& uid : uids) {
        site["uid"] = uid;
        both.append(site);
    }
    expect("two systems", write_file(config_path("library/saved_systems.json"), QJsonDocument(both).toJson()));
    SharedLists::instance()->readAgain();
    dsd_qt::SavedSystemsModel saved;
    dsd_qt::ScanListsModel lists;
    Profiles p;
    p.model.setReferences(&saved, &lists);
    const auto change = QObject::connect(&p.model, &DecryptionProfilesModel::countChanged, &p.model, [&path]() {
        expect("no keys in it", write_file(path, "key_id,key\nno,key\n"));
    });
    expect("not both", !p.model.migrateLegacySystems());
    QObject::disconnect(change);
    expect("the second keeps its file, which makes no profile", p.other.count() == 1);
    for (const QString& uid : uids) {
        (void)systems.remove(uid);
        if (!p.other.stored(uid).isEmpty()) {
            p.drop(uid);
        }
    }
    expect("tidy", QFile::remove(path) && QFile::remove(path + ".rr"));
    SharedLists::instance()->readAgain();
}

/* Two with one id: one is shown, and none is removed. */
void
test_the_same_id_twice() {
    const QString file = config_path("library/decryption_profiles.json");
    const QJsonObject one{{"uid", "twice"}, {"label", "One"}, {"mode", "none"}, {"compiled", QJsonObject()}};
    QJsonObject two = one;
    two["label"] = "Two";
    const QJsonObject none{{"uid", "no id!"}, {"label", "None"}, {"compiled", QJsonObject()}};
    expect("stored", write_file(file, QJsonDocument(QJsonArray{one, two, none}).toJson()));
    SharedLists::instance()->readAgain();
    Profiles p;
    expect("the first is shown", p.model.count() == 1 && p.model.get("twice")["label"] == "One");
    expect("not removed",
           p.model.removeProfile("twice")["error"] == "Two decryption profiles have the same id. Nothing was removed.");
    expect("all are there", p.other.count() == 3 && write_file(file, "[]"));
    SharedLists::instance()->readAgain();
}

/* One that another program brought without its compiled form, and one that cannot be compiled. */
void
test_compiled_as_it_is_read() {
    OtherProgram other(Store::Profiles);
    QJsonObject record = QJsonObject::fromVariantMap(draft(QString(), "Brought"));
    record.remove("uid");
    const QString uid = other.add(record);
    record["protocol"] = "no such";
    const QString bad = other.add(record);
    SharedLists::instance()->readAgain();
    Profiles p;
    expect("compiled",
           key_files(uid).size() == 1 && QFileInfo::exists(compiled_path(other.stored(uid))) && starts(p.model, uid));
    expect("the other one stays as it is",
           !other.stored(bad).contains("compiled") && !starts(p.model, bad) && key_files(bad).isEmpty());
    (void)other.remove(bad);
    p.drop(uid);
}

/* The system's own key goes only for the profile that is there, as it was made. */
void
test_keys_of_a_system() {
    OtherProgram systems(Store::Systems);
    const QString uid = systems.add(site_with_key());
    SharedLists::instance()->readAgain();
    dsd_qt::SavedSystemsModel saved;
    dsd_qt::ScanListsModel lists;
    Profiles p;
    p.model.setReferences(&saved, &lists);
    {
        const UncertainSaves uncertain(false);
        expect("no profile", !p.model.migrateLegacySystems());
    }
    expect("the key stays", systems.stored(uid)["encKeyValue"] == kMaterial && p.other.count() == 0);
    expect("moved", p.model.migrateLegacySystems());
    expect("the profile has it", systems.stored(uid)["decryptionProfileUid"] == uid
                                     && systems.stored(uid)["encKeyValue"].toString().isEmpty()
                                     && p.other.stored(uid)["directValue"] == kMaterial && starts(p.model, uid));
    expect("in use", !p.model.removeProfile(uid).value("ok").toBool() && p.other.count() == 1);

    // The same start again, when the lists could not be read at first: the profile is there, and is no second one.
    expect("the system as before",
           systems.change(uid, {{"decryptionProfileUid", ""}, {"encKeyValue", kMaterial}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    const QString profiles = config_path("library/decryption_profiles.json");
    const QString away = config_path("profiles.away");
    expect("the profiles cannot be read", QFile::rename(profiles, away) && QDir().mkdir(profiles));
    SharedLists::instance()->readAgain();
    expect("nothing moves",
           p.model.count() == 0 && !p.model.migrateLegacySystems() && systems.stored(uid)["encKeyValue"] == kMaterial);
    expect("they can again", QDir().rmdir(profiles) && QFile::rename(away, profiles));
    expect("moved to the one that is there", p.model.migrateLegacySystems() && p.other.count() == 1
                                                 && systems.stored(uid)["decryptionProfileUid"] == uid);

    // As after a start that ended before the system was saved; then the other program edits the profile.
    expect("the system as before",
           systems.change(uid, {{"decryptionProfileUid", ""}, {"encKeyValue", kMaterial}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("another key", p.other.change(uid, {{"directValue", "FFEEDDCCBBAA99887766554433221100"},
                                               {"runtimeRef", "11111111-2222-3333-4444-555555555555"}})
                              == Status::Ok);
    expect("not for another profile", !p.model.migrateLegacySystems());
    expect("the key stays with the system", systems.stored(uid)["encKeyValue"] == kMaterial
                                                && systems.stored(uid)["decryptionProfileUid"].toString().isEmpty());
    /* The same reference with another key in it is no profile for this one either. */
    SharedLists::instance()->readAgain();
    const QJsonObject made = p.other.stored(uid);
    expect("the profile as it was made", p.other.change(uid, {{"directValue", kMaterial}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("another key under its reference", p.other.change(uid, {{"directValue", QString(32, 'B')}}) == Status::Ok
                                                  && p.other.stored(uid)["runtimeRef"] == made["runtimeRef"]);
    expect("not for that", !p.model.migrateLegacySystems() && systems.stored(uid)["encKeyValue"] == kMaterial);
    (void)systems.remove(uid);
    p.drop(uid);
}

/* The other program gives the system another key while the profile for the old one is saved, and the lists are read
   again in between. */
void
test_a_key_that_is_changed_meanwhile() {
    OtherProgram systems(Store::Systems);
    const QString uid = systems.add(site_with_key());
    SharedLists::instance()->readAgain();
    dsd_qt::SavedSystemsModel saved;
    dsd_qt::ScanListsModel lists;
    Profiles p;
    p.model.setReferences(&saved, &lists);
    const QString newer(32, 'C');
    bool changed = false;
    QObject::connect(&p.model, &DecryptionProfilesModel::countChanged, &p.model, [&] { // the profile is saved
        if (!changed) {
            changed = true;
            (void)systems.change(uid, {{"encKeyValue", newer}});
            SharedLists::instance()->readAgain();
        }
    });
    expect("not for that key", !p.model.migrateLegacySystems());
    expect("the newer key stays", changed && systems.stored(uid)["encKeyValue"] == newer
                                      && systems.stored(uid)["decryptionProfileUid"].toString().isEmpty());
    (void)systems.remove(uid);
    p.drop(uid);
}

/* A system with a key and a key file stays as it is: a profile has one of the two. */
void
test_a_system_with_two_keys() {
    OtherProgram systems(Store::Systems);
    QJsonObject record = site_with_key();
    const QString keys = config_path("two.csv"); // the user's own
    record["keyCsvPath"] = keys;
    const QString uid = systems.add(record);
    expect("a system with both", write_file(keys, "key_id,key\n11,1122334455\n") && !uid.isEmpty());
    SharedLists::instance()->readAgain();
    dsd_qt::SavedSystemsModel saved;
    dsd_qt::ScanListsModel lists;
    Profiles p;
    p.model.setReferences(&saved, &lists);
    const QJsonObject before = systems.stored(uid);
    for (int i = 0; i < 2; ++i) {
        expect("nothing moves", !p.model.migrateLegacySystems() && p.other.count() == 0);
    }
    expect("the system is as it was", systems.stored(uid) == before && QFile::remove(keys));
    (void)systems.remove(uid);
    SharedLists::instance()->readAgain();
}

} // namespace

void
check_shared_profiles() {
    test_key_files_beside_damaged_profiles(); // before any other reads the profiles
    test_a_new_profile();
    test_an_edit();
    test_what_a_refusal_leaves();
    test_an_uncertain_save();
    test_an_uncertain_profile_again();
    test_a_new_profile_is_no_edit();
    test_an_uncertain_edit_again();
    test_an_uncertain_compiling();
    test_an_attached_file();
    test_a_mapping_that_is_taken_out();
    test_nothing_was_read();
    test_where_key_files_go();
    test_a_removal();
    test_key_files_that_could_not_go();
    test_a_start_goes_by_what_is_stored();
    test_a_list_with_a_profile_that_cannot_be_used();
    test_a_start_from_profiles_that_are_whole_again();
    test_which_list_uses_the_profile();
    test_a_session_gets_what_is_stored();
    test_an_edit_that_another_program_made();
    test_a_removal_of_what_was_shown();
    test_a_removal_that_cannot_be_looked_at();
    test_the_reference_that_a_session_has();
    test_key_files_of_an_edit_that_a_session_has();
    test_a_key_that_became_a_number();
    test_compiled_one_by_one();
    test_a_slot_that_was_taken();
    test_a_clash_shows_what_is_there();
    test_a_key_file_that_changes_in_between();
    test_the_same_id_twice();
    test_compiled_as_it_is_read();
    test_keys_of_a_system();
    test_a_key_that_is_changed_meanwhile();
    test_a_system_with_two_keys();
}
