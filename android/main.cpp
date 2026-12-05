// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Qt entry point for the Android app.
 *
 * Owns nothing but the UI: the engine lives in the foreground service, which this
 * process reaches through DecoderHostAndroid. Moving the task to the background
 * leaves the service decoding. When the Qt event loop itself ends (the Activity's
 * teardown, or Qt closing it), main() asks every session to stop, a file or rtl_tcp
 * session too, and waits, bounded, for a local USB receiver to be given up before it
 * returns (issue #979).
 */

#include <QGuiApplication>
#include <QLatin1Char>
#include <QQmlApplicationEngine>
#include <QStandardPaths>
#include <QString>
#include <memory>
#include <stdint.h>
#include <string>

#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>

#include "decoder_host_android.h"
#include "diagnostics_log.h"
#include "dsdneo_jni.h"
#include "map_tile_worker.h"
#include "qt_ui.h"
#include "teardown_receiver.h"
#include "teardown_trace.h"

namespace {

void
log_teardown(const QString& line) {
    dsd_qt::DiagnosticsLog::submitHostDiagnostic(line);
}

/* CLOCK_MONOTONIC, which Android's SystemClock.uptimeMillis() reads too, so these line up with the Kotlin markers. */
const dsd_qt::TeardownTraceHooks kTeardownHooks{&log_teardown, &dsd_realtime_mono_ms};

/* What the teardown's wait for the receiver reads (issue #979): one look at both backends' descriptors and the
 * session's own record, on the same clock as the stage markers. */
const dsd_android::ReceiverWaitHooks kReceiverWaitHooks{&dsd_android::session_receiver_owner, &dsd_realtime_mono_ms,
                                                        &dsd_sleep_ms};

QString
uptime_text(uint64_t ms) {
    return QStringLiteral("%1.%2 s").arg(ms / 1000).arg(ms % 1000, 3, 10, QLatin1Char('0'));
}

} // namespace

int
main(int argc, char* argv[]) {
    /* Nothing here writes the environment: DsdNeoActivity's main thread may be reading it right now (#782), and adding
     * an entry can free the array under it. QV4_GC_TIMELIMIT, which applyQmlGcPolicy() sets elsewhere, is set by
     * QmlGcPolicy.kt before super.onCreate() starts this thread. */
    dsd_qt::ui_apply_style();

    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("DSD-neo"));
    app.setOrganizationName(QStringLiteral("dsd-neo"));
    // Beside the diagnostics log, which resolves the same location on this thread.
    const QString flushMarker = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                + QStringLiteral("/diagnostics/teardown-flush.marker");

    // This main() flushes the diagnostics once more after its teardown, so the quit's own flush only starts one: the
    // teardown holds a single bounded flush wait, this one (#782).
    dsd_qt::DiagnosticsLog::setFinalFlushAfterQuit(true);

    // Held by pointer only so the teardown below can time each one's destruction; the order is unchanged.
    auto host = std::make_unique<dsd_android::DecoderHostAndroid>();
    auto engine = std::make_unique<QQmlApplicationEngine>();
    // The host installed the diagnostics log, so the previous teardown's flush can be reported now.
    const QString previousFlush = dsd_qt::teardownFlushMarkerTake(flushMarker);
    if (!previousFlush.isEmpty()) {
        log_teardown(previousFlush);
    }
    if (!dsd_qt::ui_load(*engine, host.get())) {
        return 1;
    }

    const int rc = app.exec();

    /* The process ends once this function has returned, so the engine is asked to stop here, before anything else
     * (issue #979): it unwinds, and closes its receiver, while the stages below run. DsdNeoActivity's teardown asks
     * too, and first when it is what ended the loop; when Qt ended it (a window close the background move refused)
     * the Activity is finished only after this function returns, and its request would come as the process exits. */
    dsd_android::request_teardown_stop();

    /* QtActivity's onDestroy() waits for this function to return, and a relaunch waits for this process (#782), so
     * each stage says how long it took: the engine (QML objects, then the models, which time their own destructors)
     * and the host. The bounded flush then makes these and DsdNeoActivity's markers durable before the process may
     * exit. */
    dsd_qt::teardownTraceInstall(&kTeardownHooks);
    log_teardown(
        QStringLiteral("teardown: Qt event loop returned at uptime %1").arg(uptime_text(dsd_realtime_mono_ms())));
    {
        const dsd_qt::TeardownStage stage("QML engine and its models");
        engine.reset();
    }
    {
        // Issue #800: the map's tile threads, stopped and joined (bounded) here so the wait is traced; the exit-time
        // post routine then finds none.
        const dsd_qt::TeardownStage stage("map tile threads");
        (void)dsd_qt::MapTileWorker::shutdownThreads(dsd_qt::MapTileWorker::kShutdownJoinMs);
    }
    {
        const dsd_qt::TeardownStage stage("decoder host");
        host.reset();
    }
    {
        /* Issue #979: the receiver's close, on the engine's thread, is what powers the dongle down, and nothing after
         * this function waits for it. Bounded: a session that still owns its receiver when the bound runs out is left
         * as it is, with a record saying whether the receiver was still open. A session with no local receiver is
         * not waited for. */
        const dsd_qt::TeardownStage stage("USB receiver release");
        const dsd_android::ReceiverWaitResult waited = dsd_android::wait_for_receiver(
            kReceiverWaitHooks, dsd_android::kReceiverReleaseWaitMs, dsd_android::kReceiverReleasePollMs);
        const std::string record = dsd_android::receiver_wait_record(waited);
        if (!record.empty()) {
            log_teardown(QString::fromStdString(record));
        }
    }
    const int bound = dsd_qt::DiagnosticsLog::kShutdownFlushMs;
    const uint64_t flushStart = dsd_realtime_mono_ms();
    log_teardown(QStringLiteral("teardown: main() returning at uptime %1; flushing, at most %2 ms")
                     .arg(uptime_text(flushStart))
                     .arg(bound));
    const auto flushed = dsd_qt::DiagnosticsLog::flushDiagnosticsOutcome(bound);
    // No record can follow the flush durably; the next start reports it from this marker, a timeout apart from a
    // store that failed to write.
    const dsd_qt::TeardownFlush outcome =
        flushed == dsd_qt::DiagnosticsLog::FlushOutcome::Completed  ? dsd_qt::TeardownFlush::Completed
        : flushed == dsd_qt::DiagnosticsLog::FlushOutcome::TimedOut ? dsd_qt::TeardownFlush::TimedOut
                                                                    : dsd_qt::TeardownFlush::Failed;
    (void)dsd_qt::teardownFlushMarkerWrite(flushMarker, dsd_realtime_mono_ms() - flushStart, outcome);
    dsd_qt::teardownTraceInstall(nullptr);
    return rc;
}
