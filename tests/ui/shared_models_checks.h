// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The window's models on the library that the programs share: what the checks of both have. One program, since a process
 * works on the library until it ends; the other program is another Library in it. */
#ifndef DSD_NEO_TESTS_UI_SHARED_MODELS_CHECKS_H
#define DSD_NEO_TESTS_UI_SHARED_MODELS_CHECKS_H

#include <QJsonObject>
#include <QString>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/platform/file_lock.h>
#include <functional>

class QByteArray;

namespace dsd_library {
enum class Store;
}

/** Counts a failure, and says what failed. */
void expect(const char* what, bool ok);

/** A path in the config folder of this test. */
QString config_path(const QString& name);
bool write_file(const QString& path, const QByteArray& bytes);
/** An imported file with its record, as an import leaves them: its path, in the window's form. */
QString make_import(const QString& name, const QByteArray& content);

/** Another program that works on the same library. */
class OtherProgram {
  public:
    explicit OtherProgram(dsd_library::Store store);

    /** Each reads the library first. */
    dsd_library::Status change(const QString& uid, const QJsonObject& fields);
    dsd_library::Status remove(const QString& uid);
    /** Gives @p field of a record a value that Qt cannot read: a number beyond a double between @p before and @p after. */
    bool put_odd_number(const QString& uid, const char16_t* field, const QByteArray& before, const QByteArray& after);
    /** With the id that @p record has, or a new one, and the list @p picked when it names one: that, or empty when it was
     * refused. */
    QString add(const QJsonObject& record, const QString& picked = QString());
    /** The record as it is stored now; empty for none. */
    QJsonObject stored(const QString& uid);
    int count();

  private:
    dsd_library::Store m_store;
    dsd_library::Library m_library;
};

/** While there is one, nobody can tell whether a store was put in place: that fails, and so does the look at it. */
class UncertainSaves {
  public:
    /** @param happen Whether the store is in place all the same.
     *  @param reads_fail Whether nothing can be read any more after that look either. */
    explicit UncertainSaves(bool happen, bool reads_fail = false);
    /** @param meanwhile What another program does right after the save, which fails, and before anybody looks. */
    explicit UncertainSaves(std::function<void()> meanwhile);
    ~UncertainSaves();
    UncertainSaves(const UncertainSaves&) = delete;
    UncertainSaves& operator=(const UncertainSaves&) = delete;
};

/** While there is one, another program has the lock. */
class HeldLock {
  public:
    HeldLock();
    ~HeldLock();
    HeldLock(const HeldLock&) = delete;
    HeldLock& operator=(const HeldLock&) = delete;

  private:
    dsd_file_lock* m_lock = nullptr;
};

/** While there is one, the library waits for no lock. */
class NoPatience {
  public:
    NoPatience();
    ~NoPatience();
    NoPatience(const NoPatience&) = delete;
    NoPatience& operator=(const NoPatience&) = delete;
};

/** While there is one, another program takes the lock once the next save has let go of it and before anybody asks for it
 * again, so that the lists are not read after that save. Also for a save of UncertainSaves, made after it. */
class LockAfterSave {
  public:
    LockAfterSave();
    ~LockAfterSave();
    LockAfterSave(const LockAfterSave&) = delete;
    LockAfterSave& operator=(const LockAfterSave&) = delete;
};

/** While there is one, no file of the library can be read. */
class FailingReads {
  public:
    FailingReads();
    ~FailingReads();
    FailingReads(const FailingReads&) = delete;
    FailingReads& operator=(const FailingReads&) = delete;
};

/** While there is one, nobody can tell what became of a save: it is uncertain, and the lists cannot be read after it. */
class UnknownSave {
  public:
    /** @param happen Whether the store is in place all the same. */
    explicit UnknownSave(bool happen) : m_uncertain(happen) {}

  private:
    LockAfterSave m_busy;
    UncertainSaves m_uncertain;
};

/** While there is one, another program puts another library in the place of this one once the next save was put in place,
 * which fails and is not in. */
class AnotherLibraryAfterSave {
  public:
    AnotherLibraryAfterSave();

  private:
    UncertainSaves m_uncertain;
};

void check_shared_systems();
void check_shared_scan_lists();

#endif
