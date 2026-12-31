// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Who has a session's recording folder, from the start that asks for it to the end of the session's thread, over
 * the real starters, recording store, host (apps/dsd-gui/decoder_host_desktop.h) and engine. One case per run, named by
 * the first argument. Whether a folder is held is asked as another program would: by its lock file.
 */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <functional>
#include <memory>
#include <stdio.h>
#include <string>
#include <utility>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "decoder_host.h"
#include "decoder_host_desktop.h"
#include "engine_run.h"
#include "gui_test_ports.h"
#include "platform_path.h"
#include "recording_folder_host.h"
#include "recording_store.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_args.h"

using dsd_qt::platform_path;
using Host = dsd_qt::DecoderHost;

namespace {

void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __FILE__, __LINE__, #condition)

constexpr int kWaitMs = 60000;

/* Runs the event loop until @p done. */
void
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        CHECK(timer.elapsed() < kWaitMs);
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
    }
}

/* The window's host on an input that never ends, or on one that cannot be opened, and without sound. */
class TestHost : public dsd_gui::DecoderHostDesktop {
  public:
    bool
    start(const QStringList& argv) override {
        QStringList args = argv;
        recorded = args.value(args.indexOf(QStringLiteral("-7")) + 1);
        for (const auto& option : {std::make_pair(QStringLiteral("-i"), input),
                                   std::make_pair(QStringLiteral("-o"), QStringLiteral("null"))}) {
            const qsizetype at = args.indexOf(option.first);
            CHECK(at >= 0 && at + 1 < args.size());
            args[at + 1] = option.second;
        }
        args << QStringLiteral("--frontend") << QStringLiteral("none");
        return dsd_gui::DecoderHostDesktop::start(args);
    }

    QString input = QString::fromStdString(dsd_test_endless_udp_input());
    /* The folder that the last start named. */
    QString recorded;
};

/* The window's parts of a start, on a root of its own. */
class Parts {
  public:
    explicit Parts(const QString& dir)
        : store(std::make_unique<dsd_qt::RecordingStore>()), host(std::make_unique<TestHost>()), builder(&prefs),
          m_root(dir + QStringLiteral("/Call recordings")) {
        CHECK(QDir().mkpath(m_root));
        store->setRoots({m_root});
        dsd_qt::recording_store_follow_host(store.get(), host.get());
        store->start();
        builder.setRecordingSessions(store.get());
    }

    QString
    folder(int number = 1) const {
        return m_root + QStringLiteral("/Site A (0a0b0c0d)") + (number == 1 ? QString() : QStringLiteral(" 2"));
    }

    bool
    begins() {
        return builder.start(saved_system(), host.get(), QStringLiteral("saved"))
            .value(QStringLiteral("started"))
            .toBool();
    }

    static QVariantMap
    saved_system() {
        return {{QStringLiteral("uid"), QStringLiteral("0a0b0c0d-0000-4000-8000-000000000001")},
                {QStringLiteral("name"), QStringLiteral("Site A")},
                {QStringLiteral("sourceType"), QStringLiteral("rtltcp")},
                {QStringLiteral("host"), QStringLiteral("127.0.0.1")},
                {QStringLiteral("port"), 1234},
                {QStringLiteral("freqMhz"), QStringLiteral("851.0125")},
                {QStringLiteral("decodeFlag"), QStringLiteral("-fs")}};
    }

    void
    ends() const {
        host->stop();
        wait_until([this]() { return !host->engineBusy(); });
    }

    dsd_qt::AppPrefs prefs;
    std::unique_ptr<dsd_qt::RecordingStore> store;
    std::unique_ptr<TestHost> host;
    dsd_qt::SessionArgsBuilder builder;

  private:
    QString m_root;
};

QVariantMap
local_list() {
    return {
        {"name", "Local"},
        {"sourceType", "rtltcp"},
        {"host", "127.0.0.1"},
        {"port", 1234},
        {"entries",
         QVariantList{QVariantMap{
             {"kind", "freq"}, {"name", "Simplex"}, {"protocol", "p25"}, {"freqMhz", "851.5"}, {"enabled", true}}}}};
}

bool
is_held(const QString& folder) {
    dsd_file_lock* lock = nullptr;
    const dsd_file_lock_status status =
        dsd_file_lock_take(platform_path(folder + QStringLiteral("/recordings.lock")).constData(), 0, 0U, &lock);
    dsd_file_lock_release(lock);
    CHECK(status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY);
    return status == DSD_FILE_LOCK_BUSY;
}

void
is_given_back(const QString& folder) {
    CHECK(QFileInfo::exists(folder + QStringLiteral("/recordings.lock")));
    wait_until([&folder]() { return !is_held(folder); });
}

/* The session has the folder until its end, and a start made on hearing of that end has the same one again. */
void
case_ended(const QString& dir) {
    Parts parts(dir);
    int again = 0;
    QObject::connect(parts.host.get(), &Host::sessionStateChanged, parts.host.get(), [&]() {
        if (parts.host->sessionState() == Host::Idle && again < 3) {
            again++;
            CHECK(parts.begins() && parts.host->recorded == parts.folder());
        }
    });
    CHECK(parts.begins() && parts.host->recorded == parts.folder() && is_held(parts.folder()));
    for (int i = 1; i <= 3; ++i) {
        parts.host->stop();
        wait_until([&]() { return again == i && parts.host->sessionState() != Host::Idle; });
        CHECK(is_held(parts.folder()));
    }
    parts.ends();
    is_given_back(parts.folder());
    CHECK(!QFileInfo::exists(parts.folder(2)));

    /* One whose input cannot be opened. */
    parts.host->input = dir + QStringLiteral("/absent.wav");
    CHECK(parts.begins());
    wait_until([&]() { return parts.host->sessionState() == Host::Failed; });
    is_given_back(parts.folder());
}

/* Refused by the host, which has a session: the start gives back its own folder, and the session keeps its own. */
void
case_refused(const QString& dir) {
    Parts parts(dir);
    CHECK(parts.begins());
    CHECK(!parts.begins() && parts.host->recorded == parts.folder(2));
    is_given_back(parts.folder(2));
    CHECK(is_held(parts.folder()));
    parts.ends();
    is_given_back(parts.folder());
    parts.host->refuseStarts();
    CHECK(!parts.begins());
    is_given_back(parts.folder());
}

/* Refused before the host is asked, after the store gave the folder. */
void
case_never_asked(const QString& dir) {
    Parts parts(dir);
    parts.builder.setCaptureAdmission([&parts](const QString&, int) {
        CHECK(is_held(parts.folder()));
        return QStringLiteral("space");
    });
    const QVariantMap result =
        parts.builder.startRecording(Parts::saved_system(), parts.host.get(), dir + QStringLiteral("/capture"), 100);
    CHECK(result.value(QStringLiteral("error")) == QStringLiteral("iq-capture-space")
          && parts.host->recorded.isEmpty());
    is_given_back(parts.folder());
}

/* A start brings an end to light, and what hears of that starts first. Of the two one goes on, the inner one unless it
 * is over by then, and it has its own folder. The other one's is given back. */
void
superseded(const QString& dir, bool inner_goes_on) {
    Parts parts(dir);
    CHECK(parts.begins());
    parts.host->stop();
    /* Over, and not told yet: no event is handled. */
    QElapsedTimer timer;
    timer.start();
    while (parts.host->runForTest().phase != dsd_gui::RunPhase::Ended) {
        CHECK(timer.elapsed() < kWaitMs);
        QThread::msleep(2);
    }
    bool inner = false;
    QObject::connect(parts.host.get(), &Host::sessionStateChanged, parts.host.get(), [&]() {
        if (parts.host->sessionState() == Host::Idle && !inner) {
            /* The start that brought this about has the second folder, and the first has just been given back. */
            CHECK(parts.host->recorded == parts.folder(2));
            inner = parts.begins();
            CHECK(inner && parts.host->recorded == parts.folder());
            if (!inner_goes_on) {
                parts.host->stop();
                CHECK(parts.host->waitForEnd(kWaitMs));
            }
        }
    });
    CHECK(parts.begins() != inner_goes_on && inner);
    is_given_back(parts.folder(inner_goes_on ? 2 : 1));
    CHECK(is_held(parts.folder(inner_goes_on ? 1 : 2)));
    parts.ends();
    is_given_back(parts.folder(inner_goes_on ? 1 : 2));
}

void
case_superseded(const QString& dir) {
    superseded(dir + QStringLiteral("/inner"), true);
    superseded(dir + QStringLiteral("/outer"), false);
}

/* What hears of an end that a start brings to light deletes the host: the start is over, its folder is given back, and
 * the host is asked for nothing more. */
void
case_host_goes(const QString& dir) {
    for (const bool scan_list : {false, true}) {
        Parts parts(dir + (scan_list ? QStringLiteral("/list") : QStringLiteral("/system")));
        parts.host->input = dir + QStringLiteral("/absent.wav");
        CHECK(parts.begins());
        QElapsedTimer timer;
        timer.start();
        while (parts.host->runForTest().phase != dsd_gui::RunPhase::Ended) {
            CHECK(timer.elapsed() < kWaitMs);
            QThread::msleep(2);
        }
        QString named;
        QObject::connect(parts.host.get(), &Host::runResultChanged, [&parts, &named]() {
            named = parts.host->recorded;
            delete parts.host.release();
        });
        if (scan_list) {
            dsd_qt::ScanListsModel lists;
            lists.add(local_list());
            dsd_qt::ScanListStarter starter(&parts.prefs, nullptr);
            starter.setRecordingSessions(parts.store.get());
            CHECK(!starter.start(lists.get(0), parts.host.get()).value(QStringLiteral("started")).toBool());
        } else {
            CHECK(!parts.begins());
        }
        CHECK(parts.host == nullptr && !named.isEmpty());
        is_given_back(named);
        is_given_back(parts.folder());
    }
}

int
case_no_thread(const QString& dir) {
#ifdef __linux__
    rlimit before = {};
    if (geteuid() == 0 || getrlimit(RLIMIT_NPROC, &before) != 0) {
        return host_not_checked("no thread: root has no such limit");
    }
    Parts parts(dir);
    rlimit none = before;
    none.rlim_cur = 0;
    CHECK(setrlimit(RLIMIT_NPROC, &none) == 0);
    const bool started = parts.begins();
    CHECK(setrlimit(RLIMIT_NPROC, &before) == 0);
    CHECK(!started && parts.host->sessionState() == Host::Failed && parts.host->recorded == parts.folder());
    is_given_back(parts.folder());
    return 0;
#else
    (void)dir;
    return host_not_checked("no thread: the system has no such limit");
#endif
}

/* The program closes with a session running: the store goes first, and the host ends the session. */
void
case_closing(const QString& dir) {
    Parts parts(dir);
    CHECK(parts.begins());
    parts.builder.setRecordingSessions(nullptr);
    parts.store.reset();
    CHECK(is_held(parts.folder()));
    const QString folder = parts.folder();
    parts.host.reset();
    CHECK(!is_held(folder));
}

/* A scan list's start, accepted and refused. */
void
case_scan_list(const QString& dir) {
    Parts parts(dir);
    dsd_qt::ScanListsModel lists;
    lists.add(local_list());
    dsd_qt::ScanListStarter starter(&parts.prefs, nullptr);
    starter.setRecordingSessions(parts.store.get());
    CHECK(starter.start(lists.get(0), parts.host.get()).value(QStringLiteral("started")).toBool());
    const QString first = parts.host->recorded;
    /* It has no tuner and ends by itself, which is told only as events are handled. */
    CHECK(first.contains(QStringLiteral("/Local (")) && is_held(first));
    parts.ends();
    is_given_back(first);
    parts.host->refuseStarts();
    CHECK(!starter.start(lists.get(0), parts.host.get()).value(QStringLiteral("started")).toBool());
    CHECK(parts.host->recorded == first);
    is_given_back(first);
}

/* A server that takes a call and says nothing. */
class DeafServer {
  public:
    DeafServer() : m_socket(dsd_socket_create(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
        int length = static_cast<int>(sizeof addr);
#else
        auto length = static_cast<socklen_t>(sizeof addr);
#endif
        CHECK(m_socket != DSD_INVALID_SOCKET);
        CHECK(dsd_socket_bind(m_socket, reinterpret_cast<const sockaddr*>(&addr), static_cast<int>(sizeof addr)) == 0);
        CHECK(dsd_socket_listen(m_socket, 4) == 0);
        CHECK(getsockname(m_socket, reinterpret_cast<sockaddr*>(&addr), &length) == 0);
        port = ntohs(addr.sin_port);
    }

    ~DeafServer() { hangs_up(); }

    DeafServer(const DeafServer&) = delete;
    DeafServer& operator=(const DeafServer&) = delete;

    void
    hangs_up() {
        if (m_socket != DSD_INVALID_SOCKET) {
            (void)dsd_socket_close(m_socket);
            m_socket = DSD_INVALID_SOCKET;
        }
    }

    unsigned port = 0;

  private:
    dsd_socket_t m_socket;
};

struct FreeMemory {
    void
    operator()(void* memory) const {
        std::free(memory);
    }
};

/* The session is over but for the upload of its last call, which takes its time: the folder is the session's still. */
int
case_slow_upload(const QString& dir) {
    Parts parts(dir);
    DeafServer server;
    CHECK(parts.begins());
    wait_until([&]() {
        parts.host->refresh();
        return parts.host->sessionState() == Host::Running;
    });
    const QString wav = parts.folder() + QStringLiteral("/call.wav");
    {
        QFile file(wav);
        CHECK(file.open(QIODevice::WriteOnly) && file.resize(1000));
    }
    const std::unique_ptr<dsd_opts, FreeMemory> opts(static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts))));
    const std::unique_ptr<Event_History_I, FreeMemory> call(
        static_cast<Event_History_I*>(std::calloc(1, sizeof(Event_History_I))));
    CHECK(opts != nullptr && call != nullptr);
    opts->rdio_mode = DSD_RDIO_MODE_API;
    opts->rdio_system_id = 48;
    opts->rdio_upload_timeout_ms = 2 * kWaitMs;
    opts->rdio_upload_retries = 1;
    DSD_SNPRINTF(opts->rdio_api_url, sizeof opts->rdio_api_url, "http://127.0.0.1:%u", server.port);
    DSD_SNPRINTF(opts->rdio_api_key, sizeof opts->rdio_api_key, "%s", "none");
    call->Event_History_Items[0].event_start_time = 1699999988;
    call->Event_History_Items[0].event_time = 1700000000;
    call->Event_History_Items[0].target_id = 1201;
    int queued = 0;
    (void)dsd_rdio_export_call_ex(opts.get(), call.get(), platform_path(wav).constData(), 0, 0, &queued);
    if (queued == 0) {
        parts.ends();
        return host_not_checked("a slow upload: this build uploads nothing");
    }
    parts.host->stopAfterUploads();
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 500) { /* it does not end while the server says nothing */
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
        CHECK(parts.host->engineBusy() && is_held(parts.folder()));
    }
    CHECK(dsd_rdio_upload_holds(platform_path(wav).constData()) != 0);
    server.hangs_up();
    wait_until([&]() { return !parts.host->engineBusy(); });
    is_given_back(parts.folder());
    return 0;
}

template <void (*Run)(const QString&)>
int
passed(const QString& dir) {
    Run(dir);
    return 0;
}

struct Named {
    const char* name;
    int (*run)(const QString& dir);
};

const Named kCases[] = {
    {"ended", passed<case_ended>},
    {"refused", passed<case_refused>},
    {"never_asked", passed<case_never_asked>},
    {"superseded", passed<case_superseded>},
    {"host_goes", passed<case_host_goes>},
    {"no_thread", case_no_thread},
    {"closing", passed<case_closing>},
    {"scan_list", passed<case_scan_list>},
    {"slow_upload", case_slow_upload},
};

/* The program lets go of its slot, so that Windows can remove the folder. */
void
leave(const QString& config) {
    dsd_file_lock* lock = nullptr;
    const QByteArray path = platform_path(config + QStringLiteral("/library.lock"));
    CHECK(dsd_file_lock_take(path.constData(), 0, 0U, &lock) == DSD_FILE_LOCK_OK || lock == nullptr);
    dsd_managed_session_begin();
    dsd_managed_session_end();
    dsd_file_lock_release(lock);
}

} // namespace

int
main(int argc, char** argv) {
    // The caller's settings file: the decoder saves into it what a session ran with.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
    const QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("gui-hold-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    QTemporaryDir dir;
    CHECK(dir.isValid());
    host_in(QFile::encodeName(dir.path()).constData());
    if (host_has_locks() == 0) {
        return host_not_checked("locks: this file system has none");
    }
    const QString config = dir.path() + QStringLiteral("/config");
    CHECK(dsd_mkdir(platform_path(config).constData(), 0700) == 0);
    CHECK(dsd_managed_share(platform_path(config).constData(), "desktop window") == DSD_MANAGED_SHARED);
    int rc = 2;
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            rc = test.run(dir.path());
        }
    }
#ifdef _WIN32
    leave(config);
#else
    (void)leave;
#endif
    CHECK(dir.remove());
    return rc;
}
