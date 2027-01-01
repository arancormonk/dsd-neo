// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_models_checks.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonValue>
#include <QSettings>
#include <QTemporaryDir>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <string>
#include <thread>
#include <vector>

#include "library_files.h"
#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "session_input_qt.h"
#include "shared_lists.h"

using dsd_library::FileStep;
using dsd_library::Row;
using dsd_library::Saved;
using dsd_library::Status;
using dsd_library::StepFate;
using dsd_qt::to_text;

namespace {

int g_failures = 0;
QString g_folder;
bool g_happen = false;
bool g_reads_fail = false;
bool g_looks = false; /* at what it put in place, or not */
bool g_take_after = false;
std::atomic<bool> g_enough{false};
std::thread g_taker;
dsd_file_lock* g_taken = nullptr;

StepFate
before_step(FileStep step, const char* /*path*/) {
    errno = EIO;
    if (step == FileStep::Replace) {
        g_looks = true;
        if (g_take_after && !g_taker.joinable()) {
            g_taker = std::thread([] {
                while (!g_enough && dsd_managed_lock(0, 0, &g_taken) != DSD_MANAGED_OK) {}
            });
        }
        return g_happen ? StepFate::DoneButFails : StepFate::Fail;
    }
    if (step == FileStep::Read && g_looks) {
        g_looks = g_reads_fail;
        return StepFate::Fail;
    }
    return StepFate::Go;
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
config_path(const QString& name) {
    return g_folder + QStringLiteral("/config/") + name;
}

bool
write_file(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QString
make_import(const QString& name, const QByteArray& content) {
    const QString path = config_path(QStringLiteral("imports/")) + name;
    expect("an import", QDir().mkpath(config_path(QStringLiteral("imports"))) && write_file(path, content)
                            && write_file(path + QStringLiteral(".rr"), "kind = group\nsid = 0\n"));
    return path;
}

OtherProgram::OtherProgram(dsd_library::Store store) : m_store(store) {}

Status
OtherProgram::change(const QString& uid, const QJsonObject& fields) {
    (void)m_library.load();
    const Row* const row = m_library.find(m_store, to_text(uid));
    dsd_library::Fields draft;
    expect("the other's fields", dsd_qt::shared_fields(m_store, fields, &draft));
    return row == nullptr ? Status::Deleted : m_library.save(m_store, Row(*row), draft).status;
}

Status
OtherProgram::remove(const QString& uid) {
    (void)m_library.load();
    const Row* const row = m_library.find(m_store, to_text(uid));
    return row == nullptr ? Status::Deleted : m_library.remove(m_store, Row(*row)).status;
}

QString
OtherProgram::add(const QJsonObject& record) {
    (void)m_library.load();
    Row draft{m_library.mark(), {}, {}};
    expect("the other's record", dsd_qt::shared_fields(m_store, record, &draft.fields));
    const Saved saved = m_library.add(m_store, draft);
    return saved.status == Status::Ok ? dsd_qt::to_qstring(saved.uid) : QString();
}

bool
OtherProgram::put_odd_number(const QString& uid, const char16_t* field, const QByteArray& before,
                             const QByteArray& after) {
    (void)m_library.load();
    const Row* const row = m_library.find(m_store, to_text(uid));
    if (row == nullptr) {
        return false;
    }
    const QByteArray text = before + "1e999" + after;
    return m_library.save(m_store, Row(*row), {{field, dsd_library::Json(text.cbegin(), text.cend())}}).status
           == Status::Ok;
}

QJsonObject
OtherProgram::stored(const QString& uid) {
    (void)m_library.load();
    const Row* const row = m_library.find(m_store, to_text(uid));
    return row == nullptr ? QJsonObject() : dsd_qt::shared_objects(m_store, {*row}).at(0).toObject();
}

int
OtherProgram::count() {
    (void)m_library.load();
    return static_cast<int>(m_library.rows(m_store).size());
}

UncertainSaves::UncertainSaves(bool happen, bool reads_fail) {
    g_happen = happen;
    g_reads_fail = reads_fail;
    g_looks = false;
    dsd_library::step_hook_for_test(before_step);
}

HeldLock::HeldLock() {
    expect("the other program has the lock",
           dsd_managed_lock(0, dsd_realtime_mono_ns() + 20000000000ULL, &m_lock) == DSD_MANAGED_OK
               && m_lock != nullptr);
}

HeldLock::~HeldLock() { dsd_file_lock_release(m_lock); }

LockAfterSave::LockAfterSave() {
    g_enough = false;
    g_take_after = true;
}

LockAfterSave::~LockAfterSave() {
    g_take_after = false;
    g_enough = true;
    if (g_taker.joinable()) {
        g_taker.join();
    }
    dsd_file_lock_release(g_taken);
    g_taken = nullptr;
}

FailingReads::FailingReads() {
    dsd_library::step_hook_for_test([](FileStep step, const char* /*path*/) {
        errno = EIO;
        return step == FileStep::Read ? StepFate::Fail : StepFate::Go;
    });
}

FailingReads::~FailingReads() { dsd_library::step_hook_for_test(nullptr); }

UncertainSaves::~UncertainSaves() { dsd_library::step_hook_for_test(nullptr); }

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("shared-models-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString config = folder.filePath(QStringLiteral("config"));
    g_folder = folder.path();
    // AppPrefs has a scope of its own, which the paths alone do not move.
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, folder.filePath(QStringLiteral("settings")));
    const int end = dsd_test_library_or_end(folder.path(), config);
    if (end >= 0) {
        return end;
    }
    check_shared_systems();
    check_shared_scan_lists();
    dsd_test_leave_library(config);
    return g_failures == 0 ? 0 : 1;
}
