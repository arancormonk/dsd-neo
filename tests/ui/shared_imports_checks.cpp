// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_IMPORTS: the window's imported files while the terminal program, a second real process, has the same
 * ones. The parts are in the test_ui_qt_shared_imports_*.cpp beside this. */

#include "shared_imports_checks.h"

#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QObject>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QVariantList>
#include <QtGlobal>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <memory>
#include <stdio.h>
#include <utility>

#include "import_service.h"
#include "imported_files_model.h"
#include "qt_test_paths.h"
#include "second_process.h"
#include "shared_imports_probe.h"

namespace shared_imports_checks {

int g_failures = 0;

namespace {

/* The temporary folder with the config folder in it, before there is an application. */
std::unique_ptr<QTemporaryDir> g_temp;
/* The path of that, or of the one that was made for both. */
QString g_folder;
dsd_test_process* g_other = nullptr;
int g_asked = 0;

QString
temp_path(const QString& name) {
    return g_folder + QLatin1Char('/') + name;
}

/* ---- What the other program does ---- */

struct Other {
    std::string temp;
    dsd_file_lock* lock = nullptr;
};

std::string
other_import(const Other& self, const std::string& name) {
    return self.temp + "/config/imports/" + name;
}

/* "put name text record": over what is there, or where nothing is. */
bool
other_puts(const Other& self, const std::vector<std::string>& words) {
    const std::string path = other_import(self, words[1]);
    dsd_app_import_seen seen = {};
    dsd_app_import_change* change = dsd_app_import_change_new();
    const dsd_app_import_content content = {words[2].c_str(), words[2].size(), words[3].c_str(), nullptr};
    const bool done = change != nullptr && dsd_app_import_look(path.c_str(), nullptr, &seen) == 0
                      && dsd_app_import_put(change, path.c_str(), &seen, &content) == DSD_APP_IMPORT_CHANGE_DONE
                      && dsd_app_import_commit(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE;
    dsd_app_import_change_free(change);
    return done;
}

/* "take name" */
bool
other_takes(const Other& self, const std::vector<std::string>& words) {
    const std::string path = other_import(self, words[1]);
    dsd_app_import_seen seen = {};
    dsd_app_import_change* change = dsd_app_import_change_new();
    const bool done = change != nullptr && dsd_app_import_look(path.c_str(), nullptr, &seen) == 0
                      && dsd_app_import_take_away(change, path.c_str(), &seen, nullptr) == DSD_APP_IMPORT_CHANGE_DONE
                      && dsd_app_import_commit(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE;
    dsd_app_import_change_free(change);
    return done;
}

/* "use name...": its session uses these files and no other; without one it is over. */
bool
other_uses(const std::vector<std::string>& words) {
    dsd_managed_session_end();
    if (words.size() == 1U) {
        return true;
    }
    dsd_managed_session_begin();
    const bool used = std::all_of(words.begin() + 1, words.end(), [](const std::string& name) {
        return dsd_managed_use(("$DSD_TEST_FOLDER/config/imports/" + name).c_str()) == 1;
    });
    return dsd_managed_session_narrow() == 0 && used;
}

/* "system json": adds that saved system, or saves its fields in the one with its id. */
bool
other_saves(const std::vector<std::string>& words) {
    using dsd_library::Status;
    using dsd_library::Store;
    dsd_library::Library library;
    const std::string text = "[" + words[1] + "]";
    if (library.load() != Status::Ok) {
        return false;
    }
    const auto read = dsd_library::split_rows(Store::Systems, text.data(), text.size(), library.mark());
    const dsd_library::Row* const there = library.find(Store::Systems, read.rows[0].uid);
    std::vector<dsd_library::PickedFile> files;
    for (const auto& field : read.rows[0].fields) {
        const QByteArray value(field.second.data(), static_cast<qsizetype>(field.second.size()));
        const QString path = QJsonDocument::fromJson('[' + value + ']').array().at(0).toString();
        if (path.contains(QStringLiteral("/imports/"))) {
            files.push_back(dsd_library::pick_file(path.toStdU16String()));
        }
    }
    if (there == nullptr) {
        return library.add(Store::Systems, read.rows[0], files).status == Status::Ok;
    }
    const dsd_library::Row opened = *there;
    dsd_library::Fields draft = read.rows[0].fields;
    draft.erase(u"uid");
    return library.save(Store::Systems, opened, draft, files).status == Status::Ok;
}

bool
other_does(Other* self, const std::vector<std::string>& words) {
    const std::string& verb = words[0];
    if (verb == "hold") {
        // The window can be reading at this moment.
        const std::uint64_t until = dsd_realtime_mono_ns() + 60ULL * 1000000000ULL;
        return dsd_file_lock_take((self->temp + "/config/library.lock").c_str(), 0, until, &self->lock)
               == DSD_FILE_LOCK_OK;
    }
    if (verb == "let") {
        dsd_file_lock_release(self->lock);
        self->lock = nullptr;
        return true;
    }
    return verb == "put"    ? other_puts(*self, words)
           : verb == "take" ? other_takes(*self, words)
           : verb == "use"  ? other_uses(words)
                            : verb == "system" && other_saves(words);
}

/* The words of one request, each ended by a NUL. */
std::vector<std::string>
read_words(const std::string& path) {
    std::vector<std::string> out(1);
    FILE* file = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    for (int c = file != nullptr ? fgetc(file) : EOF; c != EOF; c = fgetc(file)) {
        if (c == 0) {
            out.emplace_back();
        } else {
            out.back().push_back(static_cast<char>(c));
        }
    }
    if (file != nullptr) {
        (void)fclose(file);
    }
    out.pop_back();
    return out;
}

/* The terminal program: does what it is asked until it is told to end. */
int
run_other(const char* temp) {
    Other self;
    self.temp = temp;
    if (dsd_managed_share((self.temp + "/config").c_str(), "terminal program") != DSD_MANAGED_SHARED) {
        return 3;
    }
    for (int number = 1; dsd_test_mark_await(temp, ("ask-" + std::to_string(number)).c_str()) == 0; number++) {
        const std::vector<std::string> words = read_words(self.temp + "/words-" + std::to_string(number));
        if (words.empty() || words[0] == "end") {
            return words.empty() ? 4 : 0;
        }
        const char* const answer = other_does(&self, words) ? "did-" : "could-not-";
        if (dsd_test_mark_set(temp, (answer + std::to_string(number)).c_str()) != 0
            || dsd_test_mark_set(temp, ("told-" + std::to_string(number)).c_str()) != 0) {
            return 5;
        }
    }
    return 6; /* the test is gone */
}

void
ask(const std::vector<std::string>& words) {
    const std::string number = std::to_string(++g_asked);
    QByteArray text;
    for (const std::string& word : words) {
        text.append(word.data(), static_cast<qsizetype>(word.size())).append('\0');
    }
    if (!put_file(temp_path(QString::fromStdString("words-" + number)), text)
        || dsd_test_mark_set(g_folder.toUtf8().constData(), ("ask-" + number).c_str()) != 0) {
        qFatal("the other program cannot be asked");
    }
}

} // namespace

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

QString
temp_folder() {
    return g_folder;
}

QVariantMap
remove_import(dsd_qt::ImportedFilesModel& model, const QVariantMap& row) {
    using Model = dsd_qt::ImportedFilesModel;
    QVariantMap answer;
    const QMetaObject::Connection told = QObject::connect(
        &model, &Model::removalAnswered, &model, [&answer](int /*id*/, const QVariantMap& said) { answer = said; });
    (void)model.askRemoval(row.value(QStringLiteral("path")).toString(), row.value(QStringLiteral("mark")).toString());
    expect("who names it is known", wait_for(model, [&answer]() { return !answer.isEmpty(); })
                                        && answer.value(QStringLiteral("state")) == QStringLiteral("ask")
                                        && answer.value(QStringLiteral("systems")).toList().isEmpty());
    const int question = answer.value(QStringLiteral("id")).toInt();
    answer.clear();
    (void)model.confirmRemoval(question);
    expect("a removal is answered", wait_for(model, [&answer]() { return !answer.isEmpty(); }));
    QObject::disconnect(told);
    settle(model);
    return answer;
}

bool
other(const std::vector<std::string>& words) {
    ask(words);
    const std::string number = std::to_string(g_asked);
    const QByteArray temp = g_folder.toUtf8();
    if (dsd_test_mark_await(temp.constData(), ("told-" + number).c_str()) != 0) {
        qFatal("the other program does not answer");
    }
    return dsd_test_mark_is_set(temp.constData(), ("did-" + number).c_str()) != 0;
}

/* ---- The folder ---- */

QString
in_config(const QString& name) {
    // As the programs have it: the temporary folder can be behind a link, as on macOS.
    return QFileInfo(temp_path(QStringLiteral("config"))).canonicalFilePath() + QLatin1Char('/') + name;
}

QString
import_path(const QString& name) {
    return in_config(QStringLiteral("imports/") + name);
}

QString
named_path(const QString& name) {
    return QStringLiteral("$DSD_TEST_FOLDER/config/imports/") + name; // shared_imports_name_folder()
}

QMap<QString, QByteArray>
all_imports() {
    QMap<QString, QByteArray> out;
    QDirIterator files(in_config(QStringLiteral("imports")), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        const QString path = files.next();
        out.insert(path, file_at(path));
    }
    return out;
}

/* ---- A worker that is held ---- */

void
Gate::pass() {
    std::unique_lock<std::mutex> lock(m_lock);
    m_here = true;
    m_changed.notify_all();
    if (!m_changed.wait_for(lock, std::chrono::minutes(1), [this]() { return m_open; })) {
        qFatal("nobody lets the worker go on");
    }
}

/* Says that its thread has ended. */
struct AtItsEnd {
    Gate* gate = nullptr;

    AtItsEnd() = default;

    ~AtItsEnd() {
        if (gate != nullptr) {
            const std::lock_guard<std::mutex> lock(gate->m_lock);
            gate->m_ended = true;
            gate->m_changed.notify_all();
        }
    }

    AtItsEnd(const AtItsEnd&) = delete;
    AtItsEnd& operator=(const AtItsEnd&) = delete;
};

void
Gate::pass_at_last() {
    static thread_local AtItsEnd end;
    end.gate = this;
    pass();
}

bool
Gate::await_end() {
    std::unique_lock<std::mutex> lock(m_lock);
    return m_changed.wait_for(lock, std::chrono::minutes(1), [this]() { return m_ended; });
}

bool
Gate::await() {
    std::unique_lock<std::mutex> lock(m_lock);
    return m_changed.wait_for(lock, std::chrono::minutes(1), [this]() { return m_here; });
}

bool
Gate::is_here() {
    const std::lock_guard<std::mutex> lock(m_lock);
    return m_here;
}

void
Gate::open() {
    const std::lock_guard<std::mutex> lock(m_lock);
    m_open = true;
    m_changed.notify_all();
}

namespace {

Before g_before;
std::string g_file;

dsd_app_import_fate
at_step(dsd_app_import_step step, const char* from, const char* /*to*/) {
    g_file = from;
    return g_before(step);
}

} // namespace

const std::string&
file_of_step() {
    return g_file;
}

void
before_steps(Before before) {
    g_before = std::move(before);
    dsd_app_import_change_steps_for_test(g_before ? at_step : nullptr);
}

bool
put_file(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray
file_at(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(none)");
}

void
put_import(const QString& name, const QByteArray& text, const QByteArray& record) {
    expect("an import is made by hand",
           put_file(import_path(name), text) && put_file(import_path(name) + QStringLiteral(".rr"), record));
}

void
clean(const QByteArray& systems, const QByteArray& lists, const QByteArray& profiles) {
    for (const char* const folder : {"imports", "library"}) {
        QDir(in_config(QLatin1String(folder))).removeRecursively();
        expect("a folder is made", QDir().mkpath(in_config(QLatin1String(folder))));
    }
    expect("the library is made",
           put_file(in_config(QStringLiteral("library/mark")), kMark)
               && put_file(in_config(QStringLiteral("library/saved_systems.json")), systems)
               && put_file(in_config(QStringLiteral("library/scan_lists.json")), lists)
               && put_file(in_config(QStringLiteral("library/decryption_profiles.json")), profiles));
}

QByteArray
json_rows(const QList<QVariantMap>& rows) {
    QJsonArray out;
    for (const QVariantMap& row : rows) {
        out.append(QJsonObject::fromVariantMap(row));
    }
    return QJsonDocument(out).toJson(QJsonDocument::Compact);
}

QStringList
names_there() {
    return QDir(in_config(QStringLiteral("imports"))).entryList(QDir::Files | QDir::Hidden, QDir::Name);
}

QStringList
data_files() {
    QStringList out;
    QDirIterator files(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation), QDir::Files | QDir::Hidden,
                       QDirIterator::Subdirectories);
    while (files.hasNext()) {
        out.append(files.next());
    }
    return out;
}

QMap<QString, QByteArray>
data_texts() {
    QMap<QString, QByteArray> out;
    for (const QString& path : data_files()) {
        out.insert(path, file_at(path));
    }
    return out;
}

QVariantMap
stored(const QString& store, const QString& uid) {
    const QByteArray text = file_at(in_config(QStringLiteral("library/%1.json").arg(store)));
    const QVariantList rows = QJsonDocument::fromJson(text).array().toVariantList();
    const auto row = std::find_if(rows.begin(), rows.end(), [&uid](const QVariant& one) {
        return one.toMap().value(QStringLiteral("uid")).toString() == uid;
    });
    return row != rows.end() ? row->toMap() : QVariantMap();
}

/* ---- The window ---- */

QString
Host::statusText() const {
    return {};
}

bool
Host::isRunning() const {
    return running;
}

bool
Host::start(const QStringList& /*argv*/) {
    return false;
}

void
Host::stop() {}

bool
wait_for(dsd_qt::ImportedFilesModel& model, const std::function<bool()>& done) {
    using Model = dsd_qt::ImportedFilesModel;
    QEventLoop loop;
    QTimer again;
    QTimer limit;
    const auto look = [&]() {
        if (done()) {
            loop.quit();
        }
    };
    QObject::connect(&model, &Model::entriesChanged, &loop, look);
    QObject::connect(&model, &Model::readStateChanged, &loop, look);
    QObject::connect(&model, &Model::importFinished, &loop, look);
    QObject::connect(&model, &Model::talkgroupListDescribed, &loop, look);
    QObject::connect(&model, &Model::removalAnswered, &loop, look);
    QObject::connect(&model, &Model::sessionFileHeld, &loop, look);
    QObject::connect(&again, &QTimer::timeout, &loop, look);
    QObject::connect(&limit, &QTimer::timeout, &loop, &QEventLoop::quit);
    again.start(200);
    limit.start(60000);
    if (!done()) {
        loop.exec();
    }
    return done();
}

bool
wait_for_service(dsd_qt::ImportService& service) {
    QEventLoop loop;
    QObject::connect(&service, &dsd_qt::ImportService::busyChanged, &loop, &QEventLoop::quit);
    QTimer::singleShot(60000, &loop, &QEventLoop::quit);
    if (service.busy()) {
        loop.exec();
    }
    return !service.busy();
}

void
settle(dsd_qt::ImportedFilesModel& model) {
    // No such file: the answer comes after everything that was asked for before, with the list as it is then.
    const QString nobody = import_path(QStringLiteral("nobody's.csv"));
    bool answered = false;
    const QMetaObject::Connection told =
        QObject::connect(&model, &dsd_qt::ImportedFilesModel::talkgroupListDescribed, &model,
                         [&](const QString& path, bool /*ok*/) { answered = answered || path == nobody; });
    model.describeTalkgroupList(nobody);
    expect("the list is read", wait_for(model, [&answered]() { return answered; }));
    QObject::disconnect(told);
}

QVariantMap
import_file(dsd_qt::ImportedFilesModel& model, const QString& source, const QString& type, const QVariantMap& there) {
    QVariantMap result;
    int id = 0;
    const QMetaObject::Connection told = QObject::connect(&model, &dsd_qt::ImportedFilesModel::importFinished, &model,
                                                          [&](int answered, const QVariantMap& answer) {
                                                              if (answered == id) {
                                                                  result = answer;
                                                              }
                                                          });
    id = model.beginImport(source, QFileInfo(source).fileName(), type, QVariantMap(),
                           there.value(QStringLiteral("path")).toString(),
                           there.value(QStringLiteral("mark")).toString());
    expect("an import is answered", wait_for(model, [&result]() { return !result.isEmpty(); }));
    QObject::disconnect(told);
    return result;
}

QString
source_file(const QString& name, const QByteArray& bytes) {
    const QString path = temp_path(QStringLiteral("picked/") + name);
    expect("a file to import", QDir().mkpath(temp_path(QStringLiteral("picked"))) && put_file(path, bytes));
    return path;
}

QStringList
shown_names(const dsd_qt::ImportedFilesModel& model) {
    QStringList out;
    for (int row = 0; row < model.count(); row++) {
        out.append(model.get(row).value(QStringLiteral("name")).toString());
    }
    return out;
}

QVariantMap
row_of(const dsd_qt::ImportedFilesModel& model, const QString& name) {
    return model.get(model.rowForPath(import_path(name)));
}

namespace {

/* What the window had for itself before its files were shared: an import in its index, and what a stopped import left
 * with the journal that names it, which the next start on the index would remove. */
void
make_own_files() {
    Host host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString left = dsd_qt::ImportedFilesModel::libraryRoot() + QStringLiteral("/left.csv");
    expect("an import of the window alone",
           !model.shared()
               && import_file(model, source_file("own of the window.csv", "id,mode,name\n1,A,One\n"), "group")
                      .value(QStringLiteral("ok"))
                      .toBool());
    expect("what a stopped import left", put_file(left, "x") && dsd_qt::ImportService::journalAdd({left}));
}

/* Windows removes no file that is open, and a program that shares holds its slot until it ends: let it go, as a
   session's end does when the lock is busy. */
void
leave_folder() {
#ifdef Q_OS_WIN
    dsd_file_lock* lock = nullptr;
    (void)dsd_file_lock_take(in_config(QStringLiteral("library.lock")).toUtf8().constData(), 0, 0U, &lock);
    dsd_managed_session_begin();
    dsd_managed_session_end();
    dsd_file_lock_release(lock);
#endif
}

void
be_a_window() {
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("shared-imports-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    // AppPrefs has a scope of its own, which the paths alone do not move.
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temp_path(QStringLiteral("settings")));
}

void
share_files() {
    expect("the files are shared",
           dsd_managed_share(temp_path(QStringLiteral("config")).toUtf8().constData(), "desktop window")
               == DSD_MANAGED_SHARED);
}

int
result() {
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}

/* The window in the folder @p made, which both_programs_check.py has made for it and the terminal. */
int
run_together(int argc, char** argv, const QByteArray& made) {
    g_folder = QDir::fromNativeSeparators(QString::fromUtf8(made));
    if (shared_imports_has_locks(made.constData()) == 0) {
        return shared_imports_not_checked("two programs: this file system has no locks");
    }
    const QCoreApplication app(argc, argv);
    be_a_window();
    share_files();
    check_together();
    leave_folder();
    return result();
}

int
run_process(int argc, char** argv) {
    const std::string part = argc == 3 ? argv[1] : "";
    return part == "--other"      ? run_other(QByteArray::fromHex(argv[2]).constData())
           : part == "--together" ? run_together(argc, argv, QByteArray::fromHex(argv[2]))
                                  : 2;
}

int
run_tests(int argc, char** argv) {
    g_temp = std::make_unique<QTemporaryDir>();
    g_folder = g_temp->path();
    const QByteArray temp = g_temp->path().toUtf8();
    if (!g_temp->isValid() || !QDir().mkpath(temp_path(QStringLiteral("config")))
        || shared_imports_name_folder(QFileInfo(g_temp->path()).canonicalFilePath().toUtf8().constData()) != 0) {
        return 1;
    }
    if (shared_imports_has_locks(temp.constData()) == 0) {
        return shared_imports_not_checked("two programs: this file system has no locks");
    }
    clean();
    // Before there are other threads, and before this program shares its files: fork() hands both on.
    // In letters that every code page of Windows has.
    const QByteArray spelled = temp.toHex();
    const char* const args[] = {"--other", spelled.constData(), nullptr};
    g_other = dsd_test_process_start(run_process, args);
    if (g_other == nullptr) {
        return 1;
    }
    const QCoreApplication app(argc, argv);
    be_a_window();
    make_own_files();
    const QMap<QString, QByteArray> own = data_texts();
    // It has the lock while it begins, which can take longer than the window waits for it.
    expect("the other program has begun", other({"let"}));
    share_files();
    check_list();
    check_changes();
    check_actions();
    check_bundles();
#ifdef USE_EXPAT // or nobody can read the recorded answers
    check_radioreference();
#endif
    expect("the window's own index, its journal and their files are as they were",
           own.size() > 3 && data_texts() == own);
    ask({"end"});
    expect("the other program ended well", dsd_test_process_wait(g_other) == 0);
    leave_folder();
    expect("the folder is removed", g_temp->remove());
    return result();
}

} // namespace

} // namespace shared_imports_checks

int
main(int argc, char** argv) {
    return argc > 1 ? shared_imports_checks::run_process(argc, argv) : shared_imports_checks::run_tests(argc, argv);
}
