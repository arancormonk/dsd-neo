// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QMap>
#include <QVariantMap>
#include "qt_ui.h"

#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFontDatabase>
#include <QLatin1String>
#include <QObject>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/history_tap.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/git_ver.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <qqml.h>
#include <utility>

#include "app_prefs.h"
#include "auto_start_attachment.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "call_history_exporter.h"
#include "call_history_filter.h"
#include "call_history_model.h"
#include "call_history_playlist.h"
#include "capture_store.h"
#include "command_bridge.h"
#include "config_entries_model.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "diagnostics_log.h"
#include "dmr_channels_model.h"
#include "heard_talkgroup_owners.h"
#include "heard_talkgroup_store.h"
#include "import_service.h"
#include "imported_files_model.h"
#include "input_commit.h"
#include "json_store.h"
#include "key_gate.h"
#include "known_frequency_index.h"
#include "library_notices.h"
#include "library_restore.h"
#include "listen_pins.h"
#include "location_feed.h"
#include "location_requests.h"
#include "map_tile_worker.h"
#include "map_view_item.h"
#include "metrics_model.h"
#include "p25_network_model.h" // WP-F2
#include "position_model.h"
#include "radio_reference_model.h"
#include "recording_owners.h"
#include "recording_status.h"
#include "recording_store.h"
#include "replay_store.h"
#include "restart_closer.h"
#include "rr_place_service.h"
#include "rr_saved_password.h"
#include "saved_system_cards.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "screen_reader_state.h"
#include "session_args.h"
#include "settings_recovery.h"
#include "shared_lists.h"
#include "sign_in_autofill.h"
#include "signal_search_model.h"
#include "site_groups.h"
#include "site_roaming_controller.h"
#include "spectrum_model.h"
#include "spectrum_view_item.h"
#include "store_notices.h"
#include "talkgroup_filter_model.h"
#include "talkgroup_list_model.h"
#include "text_order.h"
#include "ui_controller.h"
#include "unit_activity_model.h"
#include "welcome.h"

namespace dsd_qt {

namespace {

/**
 * @brief Load one bundled face and hand its family name back.
 *
 * The whole UI sets its faces explicitly (IBM Plex Sans for text, IBM Plex Mono
 * for data); per-OS system-font fallback would break both the design's metrics
 * and the tabular-numeral alignment the monitor relies on.
 */
QString
load_font(const char* resource) {
    const int id = QFontDatabase::addApplicationFont(QLatin1String(resource));
    if (id < 0) {
        return QString();
    }
    const QStringList families = QFontDatabase::applicationFontFamilies(id);
    return families.isEmpty() ? QString() : families.first();
}

void
load_fonts(QQmlContext* context) {
    // The weight variants register into the same family, so one name per family is
    // enough; Qt resolves font.weight against whichever variants are loaded.
    const QString sans_family = load_font(":/dsdneo/fonts/IBMPlexSans-Regular.ttf");
    (void)load_font(":/dsdneo/fonts/IBMPlexSans-SemiBold.ttf");
    (void)load_font(":/dsdneo/fonts/IBMPlexSans-Bold.ttf");
    const QString mono_family = load_font(":/dsdneo/fonts/IBMPlexMono-Regular.ttf");
    (void)load_font(":/dsdneo/fonts/IBMPlexMono-Medium.ttf");

    context->setContextProperty(QStringLiteral("sansFontFamily"),
                                sans_family.isEmpty() ? QStringLiteral("sans-serif") : sans_family);
    context->setContextProperty(QStringLiteral("monoFontFamily"),
                                mono_family.isEmpty() ? QStringLiteral("monospace") : mono_family);
}

void
wire_attachment(DecoderHost* host, UiController* controller, const AppPrefs* prefs, const SavedSystemsModel* systems,
                const ScanListsModel* scanLists) {
    // WP-S2: resolve stable identities at the attachment edge; no recency writes here.
    QObject::connect(host, &DecoderHost::localDeviceAttached, controller, [=](const QString& attachment) {
        const QString attachedKind = attachedReceiverKind(attachment);
        const QString kind = prefs->lastStartedKind();
        const QString uid = prefs->lastStartedUid();
        const QVariantMap stored = kind == QStringLiteral("saved")  ? systems->getByUid(uid)
                                   : kind == QStringLiteral("scan") ? scanLists->getByUid(uid)
                                                                    : QVariantMap();
        // Issue #924 (C3, gate r4 R22): the target as it starts now, on the receiver the app builds for it (the app
        // receiver while one is set, else its saved one), and that receiver's serial, from one prefs snapshot.
        const SessionArgPrefs startPrefs = session_args_prefs(prefs);
        const QVariantMap receiver = session_args_start_receiver(stored, startPrefs);
        const QVariantMap target = session_args_apply_app_receiver(stored, startPrefs.appReceiver);
        const QString targetSerial = receiver.value(QStringLiteral("serial")).toString();
        // Issue #697: a scan session's other lists start with its own, as the bundle it was last started as.
        controller->requestAutoStart(prefs->autoStartOnAttach(), prefs->welcomeDone(), kind, uid, target, attachedKind,
                                     kind == QStringLiteral("scan") ? prefs->lastStartedCompanions() : QStringList(),
                                     targetSerial, host->attachedDeviceSerial());
    });
}

} // namespace

void
ui_apply_style(void) {
    // Basic, not Material: every control the design needs is custom-drawn from the
    // token set, and the Material style would fight those with its own metrics,
    // ripples and theming.
    QQuickStyle::setStyle(QStringLiteral("Basic"));
}

// The command surface QML sends through. A put back (issue #672) names an entry of the avoid list the Monitor shows,
// by its key, so the bridge reads the metrics' list.
static CommandBridge*
make_command_bridge(QQmlApplicationEngine& engine, MetricsModel* metrics) {
    auto* commands = new CommandBridge(&engine);
    commands->setScanAvoids(metrics->scanAvoidModel());
    return commands;
}

static DecryptionProfilesModel*
wire_decryption_profiles(QQmlApplicationEngine& engine, DecoderHost* host, SavedSystemsModel* systems,
                         ScanListsModel* scanLists, SessionArgsBuilder* sessionArgs, ScanListStarter* scanListStarter,
                         CommandBridge* commands, MetricsModel* metrics) {
    auto* decryptionProfiles = new DecryptionProfilesModel(&engine);
    decryptionProfiles->setReferences(systems, scanLists);
    sessionArgs->setDecryptionProfiles(decryptionProfiles);
    scanListStarter->setDecryptionProfiles(decryptionProfiles);
    commands->setDecryptionProfiles(decryptionProfiles);
    (void)decryptionProfiles->migrateLegacySystems();
    QObject::connect(host, &DecoderHost::sessionStateChanged, decryptionProfiles, [host, decryptionProfiles]() {
        if (!host->sessionActive()) {
            decryptionProfiles->releaseSessionReferences();
        }
    });
    QObject::connect(metrics, &MetricsModel::controlChanged, decryptionProfiles, [host, metrics, decryptionProfiles]() {
        if (host->sessionActive()) {
            decryptionProfiles->retainForSession(
                decryptionProfiles->forRuntimeReference(metrics->keyProfileRef()).value("uid").toString());
        }
    });
    return decryptionProfiles;
}

/* The builder reads the saved systems' private keys for a start, and Add sites (issue #962) and the quick receiver edit
   hold every row they build to the builder's start check, as saved: the systems model knows nothing of the prefs or
   profiles it reads. */
static void
wire_saved_systems(SessionArgsBuilder* sessionArgs, SavedSystemsModel* systems) {
    sessionArgs->setSavedSystems(systems);
    const QPointer<SessionArgsBuilder> guarded(sessionArgs);
    systems->setSavedRowCheck([guarded](const QVariantMap& system) {
        return guarded.isNull() ? QStringLiteral("Its settings could not be checked.") : guarded->savedRowError(system);
    });
    // A quick receiver edit is refused where the typed options would choose another input than the one it writes.
    systems->setReceiverOptionCheck([guarded](const QVariantMap& system, const QString& kind) {
        return guarded.isNull()
                   ? QVariantMap{{QStringLiteral("field"), QString()},
                                 {QStringLiteral("message"), QStringLiteral("Its settings could not be checked.")}}
                   : guarded->receiverOptionConflict(system, kind);
    });
}

// A library file replaced with the user's own bytes no longer describes the RadioReference site the saved
// systems naming it came from; they let go of that once the bytes are there, so a failed update costs them nothing.
static void
wire_library_replace(ImportedFilesModel* files, SavedSystemsModel* systems, BackupModel* backup, AppPrefs* prefs) {
    const QPointer<SavedSystemsModel> guarded(systems);
    files->setAfterUserReplace(
        [guarded](const QString& path) { return guarded.isNull() || guarded->invalidatePathProvenance(path); });
    // A restore into the library that the programs share brings files and settings too.
    backup->setTakeOver([prefs, files](const QVariantMap* own) { return take_over_restore(own, prefs, files); });
}

static void
wire_target_files(ScanListStarter* starter, ScanListsModel* scanLists, const ImportedFilesModel* files) {
    // Gate r1 F8: a scan's start preflights its lists by UID, as they are stored.
    starter->setListLookup([scanLists](const QString& uid) { return scanLists->getByUid(uid); });
    starter->setTargetFileLookup([files](const QString& path) { return files->isTargetList(path); });
    starter->setTargetFileTrouble([files](const QString& path) { return files->unreadableText(path); });
    // Issue #890: the starter reads each imported target CSV once for its TETRA DMO rows; a replaced or removed file is
    // read again.
    QObject::connect(files, &ImportedFilesModel::entriesChanged, starter,
                     [starter]() { starter->forgetTargetFiles(); });
    // Issue #697: Home and the Scan with other lists sheet count a CSV list's targets as its import accepted them.
    scanLists->setAcceptedRowsLookup([files](const QString& path) {
        const int rows = files->countedRows(path);
        return rows >= 0 ? rows : ScanListsModel::kRowsUnknown;
    });
}

// The screen preferences are storage; the policy is the host's (#574). It runs in
// the platform layer because Qt's event loop is stopped exactly when the policy
// must act: with the screen off, when a call has to wake it. Applied here on
// every process start because the platform keeps no copy of anyone's QSettings,
// and again on every change.
static void
wire_screen_policy(DecoderHost* host, const AppPrefs* prefs) {
    const auto applyScreenPolicy = [host, prefs]() {
        host->setScreenPolicy(prefs->screenMode(), prefs->screenDelaySec());
    };
    applyScreenPolicy();
    QObject::connect(prefs, &AppPrefs::screenPolicyChanged, host, applyScreenPolicy);
}

// Issue #708: History keeps reading the published rings while Qt is paused in the background.
static CallHistoryModel*
make_history(QQmlApplicationEngine& engine) {
    auto* history = new CallHistoryModel(&engine);
    history->setHistoryTapSource(&dsd_app_history_tap_copy);
    return history;
}

// Issue #940: the I/Q capture store, beside the call recordings in the same roots, published as "captures". It follows
// the host's session state (a folder that is not a complete capture cannot be deleted while a session runs), and a capture
// start asks it last, just before the host, whether the reserved folder and the space are still there. Save and Share
// take only a pair it holds, and the host's end of each lets the pair go.
static void
wire_captures(QQmlApplicationEngine& engine, DecoderHost* host, SessionArgsBuilder* sessionArgs) {
    auto* captures = new CaptureStore(host->recordingRoots(), json_store_root(), &engine);
    const QPointer<CaptureStore> guarded(captures);
    sessionArgs->setCaptureAdmission([guarded](const QString& path, int maxMb) {
        return guarded ? guarded->admit(path, maxMb) : QStringLiteral("gone");
    });
    host->setCaptureSelectionLookup([guarded](int selection, DecoderHost::CaptureTransferFiles* files) {
        return guarded && guarded->transferFiles(selection, files);
    });
    QObject::connect(host, &DecoderHost::captureTransferFinished, captures,
                     [captures](int selection, int result) { captures->transferEnded(selection, result); });
    QObject::connect(host, &DecoderHost::captureShareFinished, captures,
                     [captures](int selection, bool) { captures->releaseTransfer(selection); });
    const auto report = [captures, host]() {
        captures->hostReport(host->sessionStateKnown(), static_cast<int>(host->sessionState()));
    };
    report();
    QObject::connect(host, &DecoderHost::sessionStateChanged, captures, report);
    QObject::connect(host, &DecoderHost::sessionStateKnownChanged, captures, report);
    engine.rootContext()->setContextProperty(QStringLiteral("captures"), captures);
}

// Issue #708: the call recording store indexes the recordings, History asks it which rows have one, and the session
// starters ask it for each session's folder. It follows the host's session reports, holding every journal until the
// host knows its state (a decoder that kept running while the UI was recreated is only learnt at the first poll), and
// serves the host's playback, export and share. The storage limit asks the saved systems which recordings they play and
// keeps those; on the library that the programs share, it asks that instead. Created after History so it outlives it: History holds it as its recording provider.
static RecordingStore*
wire_recordings(QQmlApplicationEngine& engine, DecoderHost* host, const AppPrefs* prefs,
                const SavedSystemsModel* systems, CallHistoryModel* history, SessionArgsBuilder* sessionArgs,
                ScanListStarter* scanListStarter) {
    auto* recordings = new RecordingStore(&engine);
    recordings->setRoots(host->recordingRoots());
    recording_store_follow_limit(recordings, prefs);
    recording_store_follow_systems(recordings, systems);
    history->setRecordingProvider(recordings);
    QObject::connect(recordings, &RecordingStore::recordingFragmentsChanged, history,
                     &CallHistoryModel::recordingFragmentsChanged);
    sessionArgs->setRecordingSessions(recordings);
    scanListStarter->setRecordingSessions(recordings);
    recording_store_follow_host(recordings, host);
    recording_store_serve_host(recordings, host);
    recordings->start();
    wire_captures(engine, host, sessionArgs);
    return recordings;
}

// History's Export…. Made after History and the recording store, so it is destroyed after them (the engine's children
// go in creation order); its writer's job holds only the file's bytes, never either of them.
static CallHistoryExporter*
make_history_export(QQmlApplicationEngine& engine, const DecoderHost* host, CallHistoryModel* history) {
    return new CallHistoryExporter(host, history, &engine);
}

// Issue #708: what call recording is doing, and why a recording switch was refused.
static RecordingStatus*
wire_recording_status(QQmlApplicationEngine& engine, DecoderHost* host, UiController* controller,
                      CommandBridge* commands) {
    auto* recordingStatus = new RecordingStatus(&engine);
    controller->setRecordingStatus(recordingStatus);
    commands->setRecordingStatus(recordingStatus);
    recording_status_follow_host(recordingStatus, host);
    return recordingStatus;
}

// The call log, the two views that filter it, History's export and its playlist (issue #909, over the view both
// History screens share). Each view that shows the call log owns its filter state: the history tab's search and pills
// must not silently filter the monitor's recent-calls pane.
static void
publish_history_context(QQmlContext* context, CallHistoryModel* history, CallHistoryExporter* historyExport,
                        DecoderHost* host, QObject* owner) {
    auto* historyView = new CallHistoryFilterModel(owner);
    historyView->setSourceModel(history);
    auto* monitorView = new CallHistoryFilterModel(owner);
    monitorView->setSourceModel(history);
    auto* historyPlaylist = new CallHistoryPlaylist(historyView, history, host, owner);
    context->setContextProperty(QStringLiteral("callHistory"), history);
    context->setContextProperty(QStringLiteral("historyView"), historyView);
    context->setContextProperty(QStringLiteral("monitorView"), monitorView);
    context->setContextProperty(QStringLiteral("historyExport"), historyExport);
    context->setContextProperty(QStringLiteral("historyPlaylist"), historyPlaylist);
}

// The session's unit activity log and the Activity screen's filter over it, fed by the controller's tick.
static void
publish_unit_activity(QQmlContext* context, UiController* controller, QObject* owner) {
    auto* activity = new UnitActivityModel(owner);
    auto* activityView = new UnitActivityFilterModel(owner);
    activityView->setSourceModel(activity);
    controller->setUnitActivity(activity);
    context->setContextProperty(QStringLiteral("unitActivity"), activity);
    context->setContextProperty(QStringLiteral("activityView"), activityView);
}

// Discussion #900 F3: the DMR Tier III Channels sheet's rows, fed by the controller's tick while the sheet is open, and
// the saved systems the bridge keeps an applied channel edit on.
static void
publish_dmr_channels(QQmlContext* context, UiController* controller, CommandBridge* commands,
                     SavedSystemsModel* systems, QObject* owner) {
    commands->setSavedSystems(systems);
    auto* channels = new DmrChannelsModel(owner);
    controller->setDmrChannels(channels);
    context->setContextProperty(QStringLiteral("dmrChannels"), channels);
}

// Issue #800: the map's tracks, fed by the controller's tick (and by their own background tap while the app is away),
// and the List's view of the ones the age filter shows.
static void
publish_positions(QQmlContext* context, UiController* controller, QObject* owner) {
    auto* positions = new PositionModel(owner);
    auto* positionView = new PositionFilterModel(owner);
    positionView->setSourceModel(positions);
    controller->setPositions(positions);
    context->setContextProperty(QStringLiteral("positions"), positions);
    context->setContextProperty(QStringLiteral("positionView"), positionView);
}

// Issue #708: the call recording store and status, to QML.
static void
publish_recording_context(QQmlContext* context, RecordingStore* recordings, RecordingStatus* recordingStatus) {
    context->setContextProperty(QStringLiteral("recordings"), recordings);
    context->setContextProperty(QStringLiteral("recordingStatus"), recordingStatus);
}

// The C++ types QML instantiates.
static void
register_qml_types() {
    // WP-D4: cancellation observes pointer, keyboard and shortcut input.
    qmlRegisterType<dsd_qt::SiteInteractionGuard>("DsdNeo", 1, 0, "SiteInteractionGuard");
    // Issue #902: the one gate between input and controls that turn unreachable (key_gate.h).
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    // #786: the roaming executor's enums (SiteRoaming.Following, …); its one instance is the siteRoaming property.
    qmlRegisterUncreatableType<dsd_qt::SiteRoaming>("DsdNeo", 1, 0, "SiteRoaming",
                                                    QStringLiteral("siteRoaming is the app's one roaming executor"));
    qmlRegisterType<SpectrumTraceItem>("DsdNeo", 1, 0, "SpectrumTrace");
    qmlRegisterType<WaterfallItem>("DsdNeo", 1, 0, "Waterfall");
    // Issue #800: the map canvas and its tile loader (one per map screen; off until the user turns tiles on).
    qmlRegisterType<MapViewItem>("DsdNeo", 1, 0, "MapView");
    qmlRegisterType<MapTileWorker>("DsdNeo", 1, 0, "MapTileSource");
}

// A restore the user confirmed applies before any model reads a store it replaces (#580), so the restored data goes
// through the loaders, migrations and pruning below like any other start's. Before it, and before anything opens a
// settings file, a settings file Qt could not read whole is kept, or else this run's settings go to a scratch copy and
// the restore waits (issue #828).
backup::ApplyResult
recover_settings_and_apply_restore(const DecoderHost* host) {
    recover_settings_files();
    return settle_restore(host);
}

backup::ApplyResult
settle_restore(const DecoderHost* host) {
    const dsd_library::Source lists = dsd_library::source();
    if (lists != DSD_APP_LISTS_OLD) {
        backup::ApplyResult left;
        left.outcome = lists == DSD_APP_LISTS_LIBRARY ? backup::ApplyOutcome::None : backup::ApplyOutcome::Deferred;
        return left;
    }
    if (backup::pending_confirmed() != backup::Confirmed::No && !own_lists_refusal().isEmpty()) {
        return {backup::ApplyOutcome::Deferred,
                QCoreApplication::translate("BackupApply", "Your lists may be shared now, so the restore waits for the "
                                                           "next start"),
                {}};
    }
    backup::ApplyEnv env;
    env.engineBusy = [host]() { return host != nullptr && host->engineBusy(); };
    return backup::apply_pending_restore(env);
}

void
prune_missing_csv_paths(ImportedFilesModel* importedFiles, SavedSystemsModel* systems, ScanListsModel* scanLists) {
    if (importedFiles->shared()) {
        importedFiles->cleanUpShared();
        return;
    }
    // The library drops rows whose stored copy vanished behind the app's back;
    // saved systems that still point at one would build a `-G <missing>` argv and
    // fail to start with a parse error naming the input settings, not the file.
    // Reconciled here because the library cannot: it loads in its constructor,
    // and it has no business knowing what references it.
    QStringList gone = importedFiles->takePrunedPaths();
    // The library saves its prune before anything here runs, so a clear that fails is not in the next launch's
    // pruned list. Every reference into the library to a file that is gone is cleared as well, which retries it at
    // each launch until it saves (issue #801). Files outside the library are the user's own and stay named, and so
    // does a file whose absence is not confirmed (a folder that cannot be searched for now, issue #828).
    const QString root = QDir::cleanPath(ImportedFilesModel::libraryRoot()) + QLatin1Char('/');
    for (const QString& path : systems->csvPaths() + scanLists->csvPaths()) {
        if (!gone.contains(path) && QDir::cleanPath(path).startsWith(root) && json_store_definitely_missing(path)) {
            gone.append(path);
        }
    }
    bool saved = true;
    for (const QString& path : gone) {
        // A pruned file the user made (a saved talkgroup list) never described a site: its systems keep theirs. Only
        // the launch that prunes a row knows its origin (issue #903); any other file counts as RadioReference's.
        saved = systems->clearCsvPath(path, !importedFiles->prunedUserFile(path)) && saved;
        saved = scanLists->clearCsvPath(path) && saved;
    }
    if (!saved) {
        LOG_WARN("Could not clear references to removed library files; they are retried at the next launch.\n");
    }
}

/* How the person reads and types: forms finish the keyboard's composing word before reading their fields (issue #718),
   views that order or keep what a screen reader is given ask whether one is on (issue #782), and the RadioReference
   sign-in forms are described to the platform's password manager support. */
static void
publish_input_context(QQmlContext* context, DecoderHost* host, RadioReferenceModel* radioReference, AppPrefs* prefs,
                      QObject* owner) {
    context->setContextProperty(QStringLiteral("inputCommit"), new InputCommit(owner));
    context->setContextProperty(QStringLiteral("textOrder"), new TextOrder(owner));
    context->setContextProperty(QStringLiteral("screenReader"), new ScreenReaderState(owner));
    context->setContextProperty(QStringLiteral("signInAutofill"),
                                new SignInAutofill(host, radioReference, prefs, owner));
}

/* What every screen may read that no model owns: the version, how the person reads and types, and the files this run
   could not read (issue #828), whose list is process-lifetime rather than the engine's, so a dismissal holds while the
   app runs. */
static void
publish_app_context(QQmlContext* context, DecoderHost* host, RadioReferenceModel* radioReference, AppPrefs* prefs,
                    QObject* owner) {
    context->setContextProperty(QStringLiteral("appVersionText"), QString::fromUtf8(GIT_TAG));
    publish_input_context(context, host, radioReference, prefs, owner);
    context->setContextProperty(QStringLiteral("storeNotices"), StoreNotices::instance());
    const dsd_env_value config("DSD_NEO_CONFIG");
    const bool hasVariable = config.c_str() != nullptr && config.c_str()[0] != '\0';
    context->setContextProperty(QStringLiteral("libraryNotices"), new LibraryNotices(hasVariable, owner));
}

/* The RadioReference import, the password the user asked to keep for it (#1160), and the service that names the saved
   systems' places from the same account (created after both, which it follows). */
static void
publish_radio_reference(QQmlContext* context, DecoderHost* host, RadioReferenceModel* radioReference, AppPrefs* prefs,
                        SavedSystemsModel* systems, QObject* owner) {
    context->setContextProperty(QStringLiteral("radioReference"), radioReference);
    context->setContextProperty(QStringLiteral("rrSavedPassword"),
                                new RrSavedPassword(host, radioReference, prefs, owner));
    context->setContextProperty(QStringLiteral("rrPlaces"), new RrPlaceService(radioReference, systems, owner));
}

// The entries of the user's config file, which start only beside the library that the programs share.
static ConfigEntriesModel*
make_config_entries(QObject* owner) {
    const bool shown = dsd_library::source() == DSD_APP_LISTS_LIBRARY;
    return new ConfigEntriesModel(shown ? &dsd_session::config_entries : ConfigEntriesModel::Read(), owner);
}

/* Listen's shortcuts, and its saved-system cards (one per site group, searched and sorted), Nearest offered where the
   platform can take a location fix. */
static void
publish_listen(QQmlContext* context, ListenPins* pins, SavedSystemsModel* systems, AppPrefs* prefs,
               ImportedFilesModel* importedFiles, const DecoderHost* host, QObject* owner) {
    context->setContextProperty(QStringLiteral("listenPins"), pins);
    auto* cards = new SavedSystemCards(systems, prefs, importedFiles, owner);
    cards->setLocationSupported(host->locationSupported());
    context->setContextProperty(QStringLiteral("savedSystemCards"), cards);
    context->setContextProperty(QStringLiteral("configEntries"), make_config_entries(owner));
}

/* #800: the one-shot location broker every "use my location" goes through (the RadioReference nearby lookup among
   them), and the continuous location feed GPS roaming and the map share. Both after the RadioReference model, so the
   model, which gives its request up as it goes, goes before them. */
static LocationFeed*
publish_location(QQmlContext* context, DecoderHost* host, RadioReferenceModel* radioReference, QObject* owner) {
    auto* requests = new LocationRequests(owner);
    requests->setHost(host);
    radioReference->setLocationRequests(requests);
    context->setContextProperty(QStringLiteral("locationRequests"), requests);
    auto* feed = new LocationFeed(owner);
    feed->setHost(host);
    context->setContextProperty(QStringLiteral("locationFeed"), feed);
    return feed;
}

/* GPS site roaming (#786): its executor, over the host the session runs on and the location feed it shares with the
   map (#800). Main.qml feeds it the session and carries out its switches. */
static void
publish_site_roaming(QQmlContext* context, DecoderHost* host, AppPrefs* prefs, SavedSystemsModel* systems,
                     LocationFeed* feed, const SessionArgsBuilder* sessionArgs, QObject* owner) {
    auto* roaming = new SiteRoaming(prefs, systems, owner);
    roaming->setLocationFeed(feed);
    roaming->setHost(host);
    // Issue #1044: a switch whose start would be refused keeps the session it would leave; no builder, no switch.
    const QPointer<const SessionArgsBuilder> guarded(sessionArgs);
    roaming->setStartCheck([guarded](const QVariantMap& site) {
        return guarded.isNull() ? QStringLiteral("Its settings could not be checked.")
                                : guarded->startRefusalText(site, QStringLiteral("saved"));
    });
    context->setContextProperty(QStringLiteral("siteRoaming"), roaming);
}

ListenPins*
load_listen_pins(AppPrefs* prefs, ImportedFilesModel* importedFiles, SavedSystemsModel* systems,
                 ScanListsModel* scanLists, QObject* owner) {
    auto* pins = new ListenPins(prefs, systems, scanLists, owner);
    prune_missing_csv_paths(importedFiles, systems, scanLists);
    return pins;
}

static DiagnosticsLogModel*
make_diagnostics(QQmlApplicationEngine& engine) {
    DiagnosticsLog::installTap();
    // The log is process-lifetime and never destroyed, so its last records are made durable here (or, on Android, by
    // main()'s final flush after the teardown, which this only asks to start).
    QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                     [] { DiagnosticsLog::flushAtQuit(); });
    return new DiagnosticsLogModel(nullptr, &engine);
}

// Issue #832: the one import worker the library, the replay imports and the backup's restore reads share. No import
// has started yet, so whatever an earlier run staged is stale; the sweep runs after a restore has applied and before
// the service exists. The service is the engine's child before the models that use it, so it goes before them: no
// commit reaches a model that is being destroyed.
static ImportService*
start_imports(QQmlApplicationEngine& engine, const DecoderHost* host) {
    ImportService::sweepStaging();
    return new ImportService(host->importTransport(), &engine);
}

ReplayStore*
load_replays(DecoderHost* host, ImportService* imports, SavedSystemsModel* systems, backup::ApplyOutcome restore,
             QObject* owner) {
    auto* replays = new ReplayStore(host, imports, owner);
    systems->setReplayStore(replays);
    // A restore still waiting (Deferred) or stopped part-way (Stuck) may yet replace saved_systems.json, so what it
    // names now says nothing about what the user keeps.
    if (backup::restore_settled(restore)) {
        replays->reclaim(*systems, systems->storeLoaded());
    }
    replays->migrateCachedReplays(systems);
    return replays;
}

// Issue #903: the talkgroups each saved system was heard on. Made after History, so it is destroyed after it (the
// engine's children go in creation order) and takes what History's teardown still ingests. It follows the saved
// systems through heard_talkgroups_follow_systems(), and History hands it each verified talkgroup it ingests: the ones
// the spill folded at History's construction too, now that the owner policy is in place. The Talkgroups screen shows the
// viewed system's remembered talkgroups from it.
static HeardTalkgroupStore*
wire_heard_talkgroups(QQmlApplicationEngine& engine, UiController* controller, SavedSystemsModel* systems,
                      CallHistoryModel* history, TalkgroupListModel* talkgroups, backup::ApplyOutcome restore) {
    auto* heard = new HeardTalkgroupStore(QLatin1String(HeardTalkgroupStore::kFileName), &engine);
    heard_talkgroups_follow_systems(heard, systems, restore);
    controller->setHeardTalkgroups(heard);
    history->setHeardSink(heard);
    talkgroups->setHeardStore(heard);
    // A forget or clear first makes the spill History folded unable to come back, and is refused when it cannot.
    heard->setBeforeEdit(history->spillSettler());
    return heard;
}

// Issue #830: the close before a restart, refused while the import worker or a backup job would be cut short.
static RestartCloser*
make_restart_closer(DecoderHost* host, const ImportService* imports, const BackupModel* backupModel, QObject* owner) {
    return new RestartCloser(
        host, [imports] { return imports->busy(); }, [backupModel] { return backupModel->busy(); }, owner);
}

/* The settings, and with them whether this run has the welcome pages. */
static AppPrefs*
make_prefs(QObject* owner) {
    auto* prefs = new AppPrefs(owner);
    if (!prefs->onboardingDone() && has_something_to_start()) {
        prefs->passWelcome();
    }
    if (has_scan_lists_alone()) {
        prefs->openListenOn(QStringLiteral("scanLists"));
    }
    return prefs;
}

static ScanListsModel*
load_scan_lists(AppPrefs* prefs, QObject* owner) {
    auto* scanLists = new ScanListsModel(owner);
    if (scanLists->uidsRepaired()) {
        prefs->forgetCompanionsNow(); // also where they have to stay stored
    }
    return scanLists;
}

bool
ui_load(QQmlApplicationEngine& engine, DecoderHost* host, const backup::ApplyResult* restore) {
    const backup::ApplyResult restoreOutcome = restore != nullptr ? *restore : recover_settings_and_apply_restore(host);
    auto* imports = start_imports(engine, host);
    load_fonts(engine.rootContext());

    auto* metrics = new MetricsModel(&engine);
    auto* network = new P25NetworkModel(&engine); // WP-F2
    auto* commands = make_command_bridge(engine, metrics);
    auto* diagnostics = make_diagnostics(engine);
    auto* prefs = make_prefs(&engine);
    // #831: the restore reads its document on the import worker; the save writes through a transport of its own.
    auto* backupModel = new BackupModel(host, imports, host->importTransport(), restoreOutcome, &engine);
    auto* restartCloser = make_restart_closer(host, imports, backupModel, &engine);
    session_args_set_desktop_window(host->closeQuits());
    auto* sessionArgs = new SessionArgsBuilder(prefs, &engine);
    auto* systems = new SavedSystemsModel(&engine);
    auto* replays = load_replays(host, imports, systems, restoreOutcome.outcome, &engine);
    wire_saved_systems(sessionArgs, systems);

    // WP-S1: persisted lists and the pre-start validation facade.
    auto* scanLists = load_scan_lists(prefs, &engine);
    auto* scanListStarter = new ScanListStarter(prefs, systems, &engine);
    auto* importedFiles = new ImportedFilesModel(host, imports, &engine);
    wire_target_files(scanListStarter, scanLists, importedFiles);
    wire_library_replace(importedFiles, systems, backupModel, prefs);
    auto* decryptionProfiles =
        wire_decryption_profiles(engine, host, systems, scanLists, sessionArgs, scanListStarter, commands, metrics);
    auto* history = make_history(engine);
    auto* recordings = wire_recordings(engine, host, prefs, systems, history, sessionArgs, scanListStarter);
    auto* historyExport = make_history_export(engine, host, history);
    auto* talkgroups = new TalkgroupListModel(history, &engine);
    auto* talkgroupView = new TalkgroupFilterModel(&engine);
    talkgroupView->setSourceModel(talkgroups);
    auto* spectrum = new SpectrumModel(&engine);
    auto* knownFrequencies = new KnownFrequencyIndex(systems, scanLists, &engine);
    auto* signalSearch = make_signal_search(&engine, host, knownFrequencies, sessionArgs, metrics, prefs);
    auto* radioReference = new RadioReferenceModel(prefs, importedFiles, host, &engine);
    auto* controller = new UiController(host, metrics, history, talkgroups, &engine);
    controller->setCommandBridge(commands);
    controller->setP25Network(network); // WP-F2
    auto* recordingStatus = wire_recording_status(engine, host, controller, commands);
    wire_attachment(host, controller, prefs, systems, scanLists);
    wire_heard_talkgroups(engine, controller, systems, history, talkgroups, restoreOutcome.outcome);

    auto* listenPins = load_listen_pins(prefs, importedFiles, systems, scanLists, &engine);

    wire_screen_policy(host, prefs);

    /* Register the C++ types QML instantiates before loading their importers. */
    register_qml_types();

    // Integration slots: register later packages' owned context objects here,
    // before QML loads. Keeping these in one place prevents parallel packages
    // from creating duplicate owners or reading the decoder snapshot separately.
    // Location context registration (location package).
    // Trunk-scan context registration (scan package).
    // Diagnostics context registration (diagnostics package; exclude keys/location).
    // Recording/playback context registration (media packages).
    QQmlContext* context = engine.rootContext();
    controller->setDiagnosticsLog(diagnostics);
    context->setContextProperty(QStringLiteral("diagnosticsLog"), diagnostics);
    context->setContextProperty(QStringLiteral("decoderHost"), host);
    context->setContextProperty(QStringLiteral("metrics"), metrics);
    context->setContextProperty(QStringLiteral("p25Network"), network); // WP-F2
    context->setContextProperty(QStringLiteral("commands"), commands);
    context->setContextProperty(QStringLiteral("uiController"), controller);
    context->setContextProperty(QStringLiteral("prefs"), prefs);
    context->setContextProperty(QStringLiteral("backup"), backupModel);
    context->setContextProperty(QStringLiteral("restartCloser"), restartCloser);
    context->setContextProperty(QStringLiteral("decryptionProfiles"), decryptionProfiles);
    context->setContextProperty(QStringLiteral("sessionArgs"), sessionArgs);
    context->setContextProperty(QStringLiteral("savedSystems"), systems);
    context->setContextProperty(QStringLiteral("scanLists"), scanLists);
    context->setContextProperty(QStringLiteral("scanListStarter"), scanListStarter);
    context->setContextProperty(QStringLiteral("importedFiles"), importedFiles);
    context->setContextProperty(QStringLiteral("replayFiles"), replays);
    publish_radio_reference(context, host, radioReference, prefs, systems, &engine);
    publish_history_context(context, history, historyExport, host, &engine);
    publish_recording_context(context, recordings, recordingStatus);
    publish_unit_activity(context, controller, &engine);
    publish_dmr_channels(context, controller, commands, systems, &engine);
    publish_positions(context, controller, &engine);
    context->setContextProperty(QStringLiteral("talkgroups"), talkgroups);
    context->setContextProperty(QStringLiteral("talkgroupView"), talkgroupView);
    context->setContextProperty(QStringLiteral("spectrum"), spectrum);
    context->setContextProperty(QStringLiteral("knownFrequencies"), knownFrequencies);
    publish_listen(context, listenPins, systems, prefs, importedFiles, host, &engine);
    LocationFeed* locationFeed = publish_location(context, host, radioReference, &engine);
    publish_site_roaming(context, host, prefs, systems, locationFeed, sessionArgs, &engine);
    context->setContextProperty(QStringLiteral("signalSearch"), signalSearch);
    publish_app_context(context, host, radioReference, prefs, &engine);

    engine.load(QUrl(QStringLiteral("qrc:/dsdneo/qml/Main.qml")));
    if (engine.rootObjects().isEmpty()) {
        return false;
    }

    controller->start();
    return true;
}

} // namespace dsd_qt
