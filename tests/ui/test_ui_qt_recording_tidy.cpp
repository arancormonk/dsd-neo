// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The storage limit of programs without Qt (dsd-neo/app_control/recording_tidy.h) against the window's recording store:
 * the same made-up folders twice, one for each, and the same files left in both. The clock by which a count grows old
 * stands still: how long this takes changes nothing. */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QRandomGenerator>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <Qt>
#include <QtGlobal>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/platform/posix_compat.h>
#include <initializer_list>
#include <qflags.h>

#include "platform_path.h"
#include "recording_store.h"
#include "recording_tidy_host.h"

using dsd_qt::platform_path;
using dsd_qt::RecordingStore;

namespace {

void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __FILE__, __LINE__, #condition)

constexpr qint64 kStart = 1754700000;

void
write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

/* One set of made-up folders, the same for the same number. In every third one folders name recordings of others too,
 * as a folder does that was copied with its journal. */
class Folders {
  public:
    Folders(quint32 number, const QString& root) : m_random(number), m_root(root), m_copies(copied(number)) {
        CHECK(QDir().mkpath(root));
        const QStringList names = {QStringLiteral("Site A (0a0b0c0d)"), QStringLiteral("Site A (0a0b0c0d) 2"),
                                   QStringLiteral("Explore"), QString::fromUtf8("Zo\xC3\xAB \xF0\x9F\x93\xBB (u)"),
                                   QString::fromUtf8("\xEF\xBC\xA1 (v)")};
        for (const QString& name : names) {
            fill(name);
        }
    }

    static bool
    copied(quint32 number) {
        return number % 3 == 0;
    }

    /* What saved systems play. */
    const QStringList&
    played() const {
        return m_played;
    }

  private:
    int
    below(int end) {
        return m_random.bounded(end);
    }

    bool
    one_in(int count) {
        return below(count) == 0;
    }

    /* A file of up to 200 kB, written in one of a few seconds. */
    void
    put(const QString& path) {
        QFile file(path);
        const qint64 size = qint64{1000} * below(200);
        const QDateTime time = QDateTime::fromSecsSinceEpoch(kStart + below(8));
        CHECK(file.open(QIODevice::WriteOnly) && file.resize(size));
        CHECK(file.setFileTime(time, QFileDevice::FileModificationTime));
    }

    QByteArray
    line(const QString& id, const QString& file) {
        QJsonObject out;
        out.insert(QStringLiteral("v"), one_in(20) ? 2 : 1);
        out.insert(QStringLiteral("type"), one_in(20) ? QStringLiteral("discard") : QStringLiteral("publish"));
        out.insert(QStringLiteral("t"), kStart);
        out.insert(QStringLiteral("id"), one_in(10) ? QJsonValue(QJsonValue::Null) : QJsonValue(id));
        out.insert(QStringLiteral("file"), file);
        out.insert(QStringLiteral("start"), one_in(20) ? QJsonValue(-1.5) : QJsonValue(kStart + below(8)));
        QByteArray text = QJsonDocument(out).toJson(QJsonDocument::Compact);
        return one_in(20) ? text.replace(':', " : ") + '\n' : text + '\n';
    }

    void
    fill(const QString& name) {
        const QString folder = m_root + QLatin1Char('/') + name;
        CHECK(QDir().mkpath(folder + QStringLiteral("/sub")));
        const QList<QByteArray> odd = {
            "{", R"({"uid":7})", R"({"uid":""})", R"([])", R"({"uid":"a","uid":""})", QByteArray(70000, ' ') + "{}"};
        const QString marker = folder + QStringLiteral("/folder.json");
        if (one_in(6)) {
            write(marker, odd.at(below(static_cast<int>(odd.size()))));
        } else if (one_in(12)) {
            CHECK(QDir().mkpath(marker));
        } else if (!one_in(12)) {
            write(marker, R"( { "uid" : "\u0061b", "kind":"saved","name":"x" } )");
        }
        QByteArray journal;
        for (int i = 0; i < 25; ++i) {
            QString file =
                QStringLiteral("%1%2.wav").arg(one_in(5) ? QStringLiteral("sub/") : QString()).arg(below(20));
            if (one_in(12)) {
                file = m_names.at(below(static_cast<int>(m_names.size())));
            }
            const bool copy = m_copies && one_in(2); /* the same line in each, once, and the file in some */
            if (copy) {
                file = QStringLiteral("copied %1.wav").arg(i);
            }
            const QString path = folder + QLatin1Char('/') + file;
            const bool programs = !file.endsWith(QLatin1String(".wav"), Qt::CaseInsensitive);
            if (!programs && !file.contains(QLatin1String("..")) && !file.contains(QLatin1Char(':'))
                && !one_in(copy ? 2 : 6)) {
                put(path);
                put(path + QStringLiteral(".json"));
                if (one_in(12)) {
                    m_played.append(one_in(2) ? path
                                              : folder + QStringLiteral("/../") + name + QStringLiteral("/./") + file);
                }
            }
            journal += line((copy ? QStringLiteral("copied ") : name) + QString::number(copy ? i : below(40)), file);
            if (one_in(12)) {
                journal += "not a line\n";
            }
        }
        char own[DSD_WAV_TEMP_TOKEN_TEXT_SIZE];
        CHECK(dsd_wav_temp_token_text(own, sizeof own) == 0);
        for (const char* const token : {"00000000000000AA", static_cast<const char*>(own), "00000000000000aB"}) {
            for (int i = 0; i < 2; ++i) {
                put(folder + QStringLiteral("/TEMP_20260921_010203_%1_%2").arg(QLatin1String(token)).arg(i)
                    + (i == 0 ? QStringLiteral(".wav") : QString()));
            }
        }
        if (one_in(8)) {
            journal.chop(1); /* still being written */
        }
        if (one_in(40)) {
            CHECK(QDir().mkpath(folder + QStringLiteral("/recordings.jsonl"))); /* cannot be read */
        } else if (!one_in(12)) {
            write(folder + QStringLiteral("/recordings.jsonl"), journal);
        }
    }

    QRandomGenerator m_random;
    QString m_root;
    QStringList m_played;
    bool m_copies;
    const QStringList m_names = {QStringLiteral("../Explore/1.wav"),
                                 QStringLiteral("sub/../1.wav"),
                                 QStringLiteral("./1.wav"),
                                 QStringLiteral("C:1.wav"),
                                 QString::fromUtf8("\xE4\xB8\xAD \xF0\x9F\x93\xBB.wav"),
                                 QStringLiteral("no.sub.wav"),
                                 QStringLiteral("recordings.lock"),
                                 QStringLiteral("folder.json"),
                                 QStringLiteral("TEMP_20260921_010203_00000000000000AA_0.wav"),
                                 QStringLiteral("two words.WAV")};
};

/* The files below @p root with their sizes, but for the lock files, and the journals, which the window rewrites. */
QStringList
left(const QString& root) {
    QStringList out;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        if (!path.endsWith(QLatin1String(".lock")) && !path.endsWith(QLatin1String(".jsonl"))) {
            out.append(path.mid(root.size()) + QLatin1Char(' ') + QString::number(it.fileInfo().size()));
        }
    }
    out.sort();
    return out;
}

/* What the window's store, which shares its files as the other program does, removes for @p limit_mb at its start. */
int
window_pass(const QString& root, int limit_mb, const QStringList& played) {
    RecordingStore store;
    store.setRoots({root});
    store.hostSessionReport(true, false, false);
    store.setTimingForTest(3600000, 3600000);
    store.setReadRetryForTest(0);
    store.setNamedFiles([played](QStringList* paths) {
        *paths = played;
        return true;
    });
    store.start();
    store.waitForPassForTest();
    /* Another pass that is asked for would end the one that applies the limit. */
    const quint64 before = store.passCountForTest();
    store.setLimitMb(limit_mb);
    store.waitForPassCountForTest(before + 1U);
    QCoreApplication::processEvents();
    return store.removedByLimit();
}

int
other_pass(const QString& root, int limit_mb) {
    const QByteArray path = platform_path(root);
    dsd_app_tidy_request request = {};
    const QByteArray data = platform_path(QFileInfo(root).path());
    request.root = path.constData();
    request.data_dir = data.constData();
    request.limit = limit_mb * RecordingStore::kBytesPerMb;
    std::size_t removed = 0;
    const dsd_app_tidy_answer answer = dsd_app_recording_tidy(&request, &removed);
    CHECK(answer == DSD_APP_TIDY_DONE || (answer == DSD_APP_TIDY_HELD_BACK && removed == 0));
    return static_cast<int>(removed);
}

void
save_systems(const QString& library, const QStringList& played) {
    QJsonArray systems;
    for (const QString& path : played) {
        QJsonObject system;
        system.insert(QStringLiteral("uid"),
                      QStringLiteral("0a0b0c0d-0000-4000-8000-%1").arg(systems.size() + 1, 12, 10, QLatin1Char('0')));
        system.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
        system.insert(QStringLiteral("filePath"), path);
        systems.append(system);
    }
    write(library + QStringLiteral("/saved_systems.json"), QJsonDocument(systems).toJson());
}

void
test_same_deletions(const QString& dir) {
    const QString library = dir + QStringLiteral("/config/library");
    CHECK(dsd_mkdir(platform_path(dir + QStringLiteral("/config")).constData(), 0700) == 0);
    CHECK(dsd_mkdir(platform_path(library).constData(), 0700) == 0);
    write(library + QStringLiteral("/scan_lists.json"), "[]");
    write(library + QStringLiteral("/decryption_profiles.json"), "[]");
    write(library + QStringLiteral("/settings.json"), "{}");
    write(library + QStringLiteral("/mark"), "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
    tidy_host_share(platform_path(dir + QStringLiteral("/config")).constData());
    int removed_in_all = 0;
    int without = 0;
    for (quint32 number = 1; number <= 30; ++number) {
        const QString theirs = dir + QStringLiteral("/window %1").arg(number);
        const QString ours = dir + QStringLiteral("/other %1").arg(number);
        const Folders window(number, theirs);
        const Folders other(number, ours);
        CHECK(left(theirs) == left(ours));
        save_systems(library, other.played());
        for (const int limit_mb : {4, 2, 1}) {
            if (Folders::copied(number) && limit_mb != 2) {
                continue; /* the window rewrites its journals then, and each recording stays with one folder */
            }
            const int removed = window_pass(theirs, limit_mb, window.played());
            const int mine = other_pass(ours, limit_mb);
            const QStringList want = left(theirs);
            const QStringList have = left(ours);
            if (mine != removed || want != have) {
                DSD_FPRINTF(stderr, "folders %u, %d MB: %d removed, by the window %d\n", number, limit_mb, mine,
                            removed);
                for (const QString& file : want + have) {
                    if (want.contains(file) != have.contains(file)) {
                        DSD_FPRINTF(stderr, "  only %s: %s\n", want.contains(file) ? "the window leaves" : "left here",
                                    qPrintable(file));
                    }
                }
            }
            CHECK(mine == removed && want == have);
            removed_in_all += removed;
            without += removed == 0 ? 1 : 0;
        }
        CHECK(QDir(theirs).removeRecursively() && QDir(ours).removeRecursively());
    }
    /* Both kinds came about: something to remove, and nothing. */
    CHECK(removed_in_all > 500 && without > 2);
}

} // namespace

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    QTemporaryDir dir;
    CHECK(dir.isValid());
    test_same_deletions(dir.path());
    tidy_host_leave(platform_path(dir.path() + QStringLiteral("/config")).constData());
    CHECK(dir.remove());
    return 0;
}
