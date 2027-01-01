// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What the parts of UI_QT_SHARED_IMPORTS share: a config folder that both programs have, a second process that
 * is the terminal program and does what it is told, and waits for the window's list that have an end. */
#ifndef DSD_NEO_TESTS_UI_SHARED_IMPORTS_CHECKS_H
#define DSD_NEO_TESTS_UI_SHARED_IMPORTS_CHECKS_H

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <condition_variable>
#include <dsd-neo/app_control/import_change.h>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "decoder_host.h"

namespace dsd_qt {
class ImportedFilesModel;
class ImportService;
} // namespace dsd_qt

namespace shared_imports_checks {

extern int g_failures;
void expect(const char* what, bool ok);

constexpr const char* kMark = "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d";
constexpr const char* kList = "id,mode,name\n101,A,Dispatch\n102,A,Works\n";
constexpr const char* kOtherList = "id,mode,name\n201,B,Other\n";
constexpr const char* kMap = "channel,frequency\n1,450000000\n2,450012500\n";
constexpr const char* kOwnRecord = "kind = group\nsid = 0\n";
constexpr const char* kSiteRecord = "kind = group\nsid = 7\nsite_ids = 3,4\nimported_at = 1700000000\n"
                                    "encryption_policy = 1\n";

/* ---- The folder ---- */

/** @brief The path of @p name in the config folder, with '/'. */
QString in_config(const QString& name);
/** @brief The path of the import @p name. */
QString import_path(const QString& name);
/** @brief The same as a saved system or a session has it, which expands it: the temporary folder can have a "$". */
QString named_path(const QString& name);
/** @brief Every file of the imports, those in bundles too, with what is in it. */
QMap<QString, QByteArray> all_imports();
bool put_file(const QString& path, const QByteArray& bytes);
/** @brief What is in the file at @p path; "(none)" when it cannot be read. */
QByteArray file_at(const QString& path);
/** @brief An import as somebody's hand makes one. */
void put_import(const QString& name, const QByteArray& text, const QByteArray& record);
/** @brief Removes all imports and what else a case left, and makes the library anew with these stores. */
void clean(const QByteArray& systems = "[]", const QByteArray& lists = "[]", const QByteArray& profiles = "[]");
/** @brief A store with these records. */
QByteArray json_rows(const QList<QVariantMap>& rows);
/** @brief The imports' names in the folder, records too, sorted, without the folders. */
QStringList names_there();
/** @brief Every file below the window's data folder. Only when no import service is there that tidies it. */
QStringList data_files();
/** @brief What is in each of them. */
QMap<QString, QByteArray> data_texts();
/** @brief The record @p uid of @p store ("saved_systems") as it is on the disk. */
QVariantMap stored(const QString& store, const QString& uid);

/* ---- A worker that is held ---- */

/** Holds the thread that comes to it until it is opened. Each wait has an end. */
class Gate {
  public:
    /** @brief On the worker: says that it is here, and waits. */
    void pass();
    /** @brief pass() on the thread of a window that is closed meanwhile, which can leave it behind: with await_end()
     * before anything goes that it uses. */
    void pass_at_last();
    /** @brief Waits until somebody is here. */
    bool await();
    bool is_here();
    void open();
    /** @brief Waits until the thread that came with pass_at_last() has ended. */
    bool await_end();

  private:
    friend struct AtItsEnd;
    std::mutex m_lock;
    std::condition_variable m_changed;
    bool m_here = false;
    bool m_open = false;
    bool m_ended = false;
};

/** @brief Has each step of every change of the imports from now on ask @p before on the worker; null ends that. Only
 * while the worker has nothing to do. */
using Before = std::function<dsd_app_import_fate(dsd_app_import_step step)>;
void before_steps(Before before);
/** @brief The file that the step is about for which @p before is asked. */
const std::string& file_of_step();

/* ---- The other program ---- */

/** @brief Has the terminal program do @p words, "put name text record" and the like (shared_imports_checks.cpp), and
 * waits until it is done. @return Whether it could. */
bool other(const std::vector<std::string>& words);

/* ---- The window ---- */

class Host : public dsd_qt::DecoderHost {
  public:
    bool running = false;
    QString statusText() const override;
    bool isRunning() const override;
    bool start(const QStringList& argv) override;
    void stop() override;
};

/** @brief Runs the event loop until @p done, asked after every signal of @p model and every 200 ms, for a minute at
 * most. */
bool wait_for(dsd_qt::ImportedFilesModel& model, const std::function<bool()>& done);
/** @brief Runs the event loop until @p service has nothing under way. */
bool wait_for_service(dsd_qt::ImportService& service);
/** @brief Has the list read, and everything asked for before it done. */
void settle(dsd_qt::ImportedFilesModel& model);
/** @brief ImportedFilesModel::beginImport() with its answer. @p there is the row to replace as it was seen (get()). */
QVariantMap import_file(dsd_qt::ImportedFilesModel& model, const QString& source, const QString& type,
                        const QVariantMap& there = QVariantMap());
/** @brief Asks for the removal of an import that nobody names (get()), agrees, and gives the last answer. */
QVariantMap remove_import(dsd_qt::ImportedFilesModel& model, const QVariantMap& row);
/** @brief A file outside the shared folder, with @p bytes. */
QString source_file(const QString& name, const QByteArray& bytes);
QStringList shown_names(const dsd_qt::ImportedFilesModel& model);
QVariantMap row_of(const dsd_qt::ImportedFilesModel& model, const QString& name);

/** @brief The folder that both programs know, with the config folder in it. */
QString temp_folder();

/* The cases, in the order they run. */
void check_list();
void check_changes();
void check_actions();
void check_bundles();
void check_radioreference();
/** @brief The window beside the terminal's real wizard (UI_QT_SHARED_TOGETHER), in a run of its own. */
void check_together();

} // namespace shared_imports_checks

#endif /* DSD_NEO_TESTS_UI_SHARED_IMPORTS_CHECKS_H */
