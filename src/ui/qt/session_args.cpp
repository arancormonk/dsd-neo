// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <type_traits>
#include <utility>
#include "app_receiver.h"
#include "decoder_host.h"
#include "decryption_profile_provider.h"
#include "freq_mhz.h"
#include "json_store.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_start.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QByteArray>
#include <QDir>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QVariant>
#include <QtGlobal>

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/runtime/log.h>

#include "app_prefs.h"

namespace dsd_qt {

quint32
session_args_freq_hz(const QString& freqMhz) {
    /* The start path splices "<text>M" into the rtl spec; freq_mhz_hz() reads it so, shared with the saved systems. */
    return freq_mhz_hz(freqMhz);
}

bool
session_args_freq_valid(const QString& freqMhz) {
    return session_args_freq_hz(freqMhz) != 0U;
}

bool
session_args_rtl_serial_valid(const QString& serial) {
    return app_receiver_rtl_serial_valid(serial);
}

QString
session_args_endpoint_error(const QString& host, const QVariant& port) {
    return app_receiver_endpoint_error(host, port);
}

QByteArray
session_args_dmr_channels_csv(const QVariantMap& system) {
    std::vector<dsd_session::DmrChannel> channels;
    for (const QVariant& row : SavedSystemsModel::validDmrChannels(system.value("dmrChannels"))) {
        const QVariantMap entry = row.toMap();
        channels.push_back({entry.value("lpcn").toInt(), entry.value("hz").toLongLong()});
    }
    return channels.empty() ? QByteArray() : QByteArray::fromStdString(dsd_session::dmr_channels_csv(channels));
}

SessionArgsBuilder::SessionArgsBuilder(const AppPrefs* prefs, QObject* parent) : QObject(parent), m_prefs(prefs) {
    if (m_prefs != nullptr) {
        connect(m_prefs, &AppPrefs::extraArgsChanged, this, &SessionArgsBuilder::extraArgsSetPauseHoldChanged);
        connect(m_prefs, &AppPrefs::extraArgsChanged, this, &SessionArgsBuilder::extraArgsSetPrerollChanged);
    }
}

SessionArgsBuilder::~SessionArgsBuilder() = default;

void
SessionArgsBuilder::setSavedSystems(const SavedSystemsModel* systems) {
    m_systems = systems;
}

/* The UI's thread alone reads and sets it. */
static bool g_desktop_window = false;

void
session_args_set_desktop_window(bool desktop) {
    g_desktop_window = desktop;
}

SessionArgPrefs
session_args_prefs(const AppPrefs* prefs) {
    SessionArgPrefs out;
    out.desktopWindow = g_desktop_window;
    if (prefs != nullptr) {
        out.settingsUnread = !prefs->settingsProblem().isEmpty();
        out.gainDb = prefs->gainDb();
        out.ppm = prefs->ppm();
        out.bandwidthKhz = prefs->bandwidthKhz();
        out.biasTee = prefs->biasTee();
        out.skipEncrypted = prefs->skipEncrypted();
        out.persistTgLockouts = prefs->persistTgLockouts();
        out.autoPpm = prefs->autoPpm();
        out.relaxedCrc = prefs->relaxedCrc();
        out.hangtimeSec = prefs->hangtimeSec();
        out.extraArgs = prefs->extraArgs();
        out.recordCalls = prefs->recordCalls();
        out.recordUnknownOnly = prefs->recordUnknownOnly();
        out.analogMaxGapMs = prefs->analogMaxGapMs();
        out.analogPrerollMs = prefs->analogPrerollMs();
        out.squelchDefault = prefs->squelch();
        out.appReceiver = app_receiver_from_map(prefs->appReceiver());
    }
    return out;
}

QVariantMap
SessionArgsBuilder::resolved(const QVariantMap& system, const SessionArgPrefs& prefs) const {
    QVariantMap input = session_args_apply_app_receiver(system, prefs.appReceiver);
    if (input.value(QStringLiteral("signalSearch")).toBool() && !input.contains(QStringLiteral("searchRanges"))
        && m_searchRanges) {
        input.insert(QStringLiteral("searchRanges"), m_searchRanges());
    }
    return input;
}

bool
SessionArgsBuilder::resolveEncryption(QVariantMap* input, const QString& keySourceUid, SessionArgsError* error,
                                      QString* profileError) const {
    if (profileError != nullptr) {
        profileError->clear();
    }
    if (m_systems && !input->contains(QStringLiteral("encKeyValue"))) {
        const QString source = keySourceUid.isEmpty() ? input->value(QStringLiteral("uid")).toString() : keySourceUid;
        input->insert(QStringLiteral("encKeyValue"), m_systems->keyValueForUid(source));
    }
    const QString profile = input->value(QStringLiteral("decryptionProfileUid")).toString();
    if (profile.isEmpty()) {
        return true;
    }
    QString refusal;
    const QVariantMap configuration = m_profiles ? m_profiles->configuration(profile, &refusal) : QVariantMap();
    if (!refusal.isEmpty() || configuration.isEmpty()) {
        if (error) {
            *error = SessionArgsError::KeyType;
        }
        if (profileError != nullptr) {
            *profileError = std::move(refusal);
        }
        return false;
    }
    for (auto i = configuration.cbegin(); i != configuration.cend(); ++i) {
        input->insert(i.key(), i.value());
    }
    return true;
}

QStringList
SessionArgsBuilder::buildArgs(const QVariantMap& system, const SessionArgPrefs& prefs, SessionArgsError* error,
                              QString* profileError, SessionArgsFault* fault) const {
    QVariantMap input = resolved(system, prefs);
    if (!resolveEncryption(&input, QString(), error, profileError)) {
        return {};
    }
    return session_args_build(input, prefs, error, nullptr, fault);
}

QVariantMap
SessionArgsBuilder::receiverOptionConflict(const QVariantMap& system, const QString& kind) const {
    return session_args_receiver_option_conflict(system, kind, session_args_prefs(m_prefs));
}

QString
SessionArgsBuilder::savedRowError(const QVariantMap& system, const QString& keySourceUid) const {
    QVariantMap input = system;
    SessionArgsError error = SessionArgsError::None;
    QString profileError;
    if (!resolveEncryption(&input, keySourceUid, &error, &profileError)) {
        return profileError.isEmpty() ? session_args_error_text(error) : profileError;
    }
    return session_args_saved_row_error(input, session_args_prefs(m_prefs));
}

QVariantMap
SessionArgsBuilder::build(const QVariantMap& system, const QString& kind) const {
    SessionArgsError error = SessionArgsError::None;
    QString profileError;
    SessionArgsFault fault;
    QVariantMap input;
    SessionArgPrefs prefs;
    (void)startCandidate(system, kind, &error, &profileError, &fault, &input, &prefs);
    return dsd_qt::verdict(error, input, prefs, profileError, fault);
}

QStringList
SessionArgsBuilder::startCandidate(const QVariantMap& system, const QString& kind, SessionArgsError* error,
                                   QString* profileError, SessionArgsFault* fault, QVariantMap* input,
                                   SessionArgPrefs* prefs) const {
    SessionArgPrefs used = session_args_prefs(m_prefs);
    QVariantMap resolvedInput = resolved(system, used);
    addStartPaths(&resolvedInput, &used, kind);
    SessionArgsError refused = SessionArgsError::None;
    QStringList args = buildArgs(resolvedInput, used, &refused, profileError, fault);
    if (error != nullptr) {
        *error = refused;
    }
    if (input != nullptr) {
        *input = std::move(resolvedInput);
    }
    if (prefs != nullptr) {
        *prefs = std::move(used);
    }
    return args;
}

QString
SessionArgsBuilder::startRefusalText(const QVariantMap& map, const QString& kind) const {
    const QVariantMap preflight = preflightError(map);
    if (!preflight.isEmpty()) {
        return preflight.value(QStringLiteral("message")).toString();
    }
    const QVariantMap built = build(map, kind);
    return built.value(QStringLiteral("ok")).toBool() ? QString() : built.value(QStringLiteral("errorText")).toString();
}

void
SessionArgsBuilder::addStartPaths(QVariantMap* input, SessionArgPrefs* prefs, const QString& kind) const {
    if (kind == QLatin1String("saved") && m_systems != nullptr) {
        const QString uid = SavedSystemsModel::canonicalUid(input->value(QStringLiteral("uid")).toString());
        if (!uid.isEmpty() && m_systems->rowForUid(uid) >= 0) {
            QVariantMap channels = *input;
            channels.insert(QStringLiteral("dmrChannels"), m_systems->dmrChannels(uid));
            const QString path = SavedSystemsModel::dmrChannelsFilePath(uid);
            /* One too long for the decoder is left out, as the start leaves it out (prepareDmrChannels()), rather than
               refused by the decoder's value check (issue #1037). */
            if (!session_args_dmr_channels_csv(channels).isEmpty()
                && static_cast<size_t>(path.toUtf8().size()) < sizeof(dsd_opts::dmr_chan_overrides_file)) {
                input->insert(QStringLiteral("dmrChanOverridesPath"), path);
            }
        }
    }
    if (m_recordingSessions != nullptr && prefs->recordingFolder.isEmpty()) {
        // A stand-in: the folder a start records into is absolute, and only its name goes into the argv.
        prefs->recordingFolder = QDir::rootPath() + QStringLiteral("dsd-neo-recordings");
    }
}

namespace {

/* Saved system @p uid's failure episode for its channels file. @p failed: this start could not
   pass them (the episode stays, so a dismissed notice stays dismissed while they keep failing); otherwise a start handed
   the host an argv that passes them, or that has none to pass, and a failure before it is over, so the next one is a
   new episode. For the whole process, as the notice list is. */
quint64
dmr_channels_episode(const QString& uid, bool failed) {
    struct Episode {
        quint64 number = 0;
        bool failed = false;
    };

    static std::mutex lock;
    static QHash<QString, Episode> episodes;
    const std::lock_guard<std::mutex> locker(lock);
    Episode& episode = episodes[uid];
    if (!failed && episode.failed) {
        ++episode.number;
    }
    episode.failed = failed;
    return episode.number;
}

/* The notice list's name for saved system @p uid's channels file. */
QString
dmr_channels_notice_name(const QString& uid) {
    return QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv");
}

/* Discussion #900 F3: saved system @p uid's channels file could not be written (@p reason), so its start goes on without
   them. Logged, and posted on the notice list Home's card shows, one per system's file and failure episode. */
void
note_dmr_channels_unwritten(const QString& uid, const QString& reason) {
    const QString name = dmr_channels_notice_name(uid);
    LOG_WARN("%s could not be written (%s): the saved system starts without its DMR Tier III channels.\n",
             qUtf8Printable(name), qUtf8Printable(reason));
    json_store_post_notice({name, reason, QString(), dmr_channels_episode(uid, true)});
}

/* Whether the decoder can take @p path as --dmr-chan-overrides (its field, NUL included). */
bool
dmr_channels_path_fits(const QString& path) {
    return static_cast<size_t>(path.toUtf8().size()) < sizeof(dsd_opts::dmr_chan_overrides_file);
}

/* A start handed the host an argv with saved system @p uid's channels, or with none to pass: a failure before it is over.
   Its notice is withdrawn, so the next failure is a new notice whether or not this one was dismissed. Nothing for an
   empty @p uid: no saved system's start, or one whose channels could not be passed. */
void
note_dmr_channels_passed(const QString& uid) {
    if (uid.isEmpty()) {
        return;
    }
    (void)dmr_channels_episode(uid, false);
    json_store_withdraw_notice(dmr_channels_notice_name(uid));
}

} // namespace

QString
SessionArgsBuilder::prepareDmrChannels(QVariantMap* input) const {
    QString uid = SavedSystemsModel::canonicalUid(input->value(QStringLiteral("uid")).toString());
    if (uid.isEmpty()) {
        return {};
    }
    // The saved system's own entries, not whatever copy of them the map the start was handed carries.
    if (m_systems != nullptr && m_systems->rowForUid(uid) >= 0) {
        input->insert(QStringLiteral("dmrChannels"), m_systems->dmrChannels(uid));
    }
    const QByteArray csv = session_args_dmr_channels_csv(*input);
    if (csv.isEmpty()) {
        SavedSystemsModel::removeDmrChannelsFile(uid);
        return uid;
    }
    const QString path = SavedSystemsModel::dmrChannelsFilePath(uid);
    QString reason;
    if (!dmr_channels_path_fits(path)) {
        note_dmr_channels_unwritten(uid, QStringLiteral("its path is too long for the decoder"));
        return {};
    }
    if (!SavedSystemsModel::writeDmrChannelsFile(uid, csv, &reason)) {
        note_dmr_channels_unwritten(uid, reason);
        return {};
    }
    input->insert(QStringLiteral("dmrChanOverridesPath"), path);
    return uid;
}

struct SessionArgsBuilder::StartBuild {
    QVariantMap input; /* given its channels */
    QStringList args;
    SessionArgsError error = SessionArgsError::None;
    SessionArgsFault fault;
    QString profileError; /* the last build's (buildArgs()) */
    QString channelsUid;  /* prepareDmrChannels()' answer for a saved system's start, else empty */
    bool recording = false;
    RecordingHold hold; /* of the recording folder: the start's until the host has the argv */
};

QVariantMap
SessionArgsBuilder::buildForStart(const QVariantMap& input, SessionArgPrefs* prefs, const DecoderHost* host,
                                  const QString& kind, const CaptureStart* capture, const SharedStart& shared,
                                  StartBuild* out) const {
    out->input = input;
    out->args = buildArgs(input, *prefs, &out->error, &out->profileError, &out->fault);
    // Discussion #900 F3: a saved system starts with its own Tier III channels; Explore and a search with none.
    if (out->error == SessionArgsError::None && kind == QLatin1String("saved")) {
        out->channelsUid = prepareDmrChannels(&out->input);
        out->args = buildArgs(out->input, *prefs, &out->error, &out->profileError, &out->fault);
    }
    QVariantMap refused = lastLook(*out, shared);
    if (!refused.isEmpty()) {
        return refused;
    }
    out->recording = out->error == SessionArgsError::None && host != nullptr && m_recordingSessions != nullptr;
    if (out->recording) {
        buildForRecording(prefs, kind, out);
    }
    return out->error == SessionArgsError::None ? admitCapture(capture, out->recording, host) : QVariantMap();
}

void
SessionArgsBuilder::buildForRecording(SessionArgPrefs* prefs, const QString& kind, StartBuild* out) const {
    // A saved system records into its own folder; Explore and Signal search share one, whatever uid the map carries.
    // The folder goes into the argv, so the system is built again with it once it is known valid.
    const QString uid = out->input.value(QStringLiteral("uid")).toString();
    const bool saved = kind == QLatin1String("saved") && !uid.isEmpty();
    // What it plays can be one of the recordings the store manages.
    for (const QString& played : session_args_played_files(out->input, *prefs)) {
        m_recordingSessions->holdInput(played);
    }
    const QString folder =
        m_recordingSessions->beginSession(saved ? QStringLiteral("saved") : QStringLiteral("explore"), uid,
                                          out->input.value(QStringLiteral("name")).toString());
    out->hold = m_recordingSessions->takeSessionHold();
    // Built again either way: with no folder, an extra -P would record outside the app's storage and is refused.
    // Gate r4 K3: the prefs the final build ran with, so the verdict names who fixes a refusal of them (an
    // extra -P with no storage is the app's own extra options').
    prefs->recordingFolder = folder;
    prefs->recordingUnavailable = folder.isEmpty();
    out->args = buildArgs(out->input, *prefs, &out->error, &out->profileError, &out->fault);
}

void
SessionArgsBuilder::endUnstartedRecording(bool recording, bool started, const DecoderHost* host) const {
    // A recording begins only for a start that has a host (buildForStart()): one that is not there went in that start.
    if (recording && !started && (host == nullptr || !host->sessionActive())) {
        m_recordingSessions->endSession();
    }
}

QVariantMap
SessionArgsBuilder::start(const QVariantMap& system, DecoderHost* host, const QString& kind) const {
    return startSession(system, host, kind, false, -1, -1);
}

QVariantMap
SessionArgsBuilder::start(const QVariantMap& system, DecoderHost* host, const QString& kind,
                          qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) const {
    return startSession(system, host, kind, true, expectedStopGeneration, expectedForegroundEpoch);
}

namespace {

/* A start refused before the host was asked: @p error and its sentence @p text. */
QVariantMap
start_refused(const QString& error, const QString& text) {
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), error},
            {QStringLiteral("errorText"), text},
            {QStringLiteral("started"), false},
            {QStringLiteral("superseded"), false}};
}

/* A start's expectation that is a read that failed. */
bool
expectation_unreadable(bool expects, qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) {
    return expects && (expectedStopGeneration < 0 || expectedForegroundEpoch < 0);
}

/* The sentence a capture the store's last check refused (@p code) shows. */
QString
capture_space_text(const QString& code) {
    if (code == QLatin1String("space")) {
        return QStringLiteral(
            "There is no longer room for this I/Q capture: it needs its limit plus 200 MiB free. Free "
            "up some storage or choose a smaller limit, then try again.");
    }
    if (code == QLatin1String("unknownSpace")) {
        return QStringLiteral("DSD-neo could not read how much storage is free, so it did not start the I/Q capture. "
                              "Try again.");
    }
    return QStringLiteral("The I/Q capture's folder is no longer there. Try Start and record I/Q again.");
}

} // namespace

QVariantMap
SessionArgsBuilder::startRecording(const QVariantMap& system, DecoderHost* host, const QString& capturePath,
                                   int maxMb) const {
    const CaptureStart capture{capturePath, maxMb};
    return startSession(system, host, QStringLiteral("saved"), false, -1, -1, &capture);
}

QString
SessionArgsBuilder::captureRefusal(const QVariantMap& system) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return session_args_capture_route_error(resolved(system, prefs), prefs);
}

QVariantMap
SessionArgsBuilder::takeCapture(const QVariantMap& input, const CaptureStart* capture, SessionArgPrefs* prefs) const {
    if (capture == nullptr) {
        return {};
    }
    const QString route = capture->maxMb > 0 && !capture->path.isEmpty()
                              ? session_args_capture_route_error(input, *prefs)
                              : QStringLiteral("The I/Q capture could not be set up. Try again.");
    if (!route.isEmpty()) {
        return start_refused(QStringLiteral("iq-capture-route"), route);
    }
    prefs->iqCapturePath = capture->path;
    prefs->iqCaptureMaxMb = capture->maxMb;
    return {};
}

QVariantMap
SessionArgsBuilder::startSession(const QVariantMap& system, DecoderHost* host, const QString& kind, bool expects,
                                 qint64 expectedStopGeneration, qint64 expectedForegroundEpoch,
                                 const CaptureStart* capture) const {
    if (expectation_unreadable(expects, expectedStopGeneration, expectedForegroundEpoch)) {
        // A value that could not be read: guessing "no user stop" could start over the user's Stop, and guessing "still
        // in the foreground" could start while the app is hidden.
        return start_refused(QStringLiteral("stop-generation"), DecoderHost::stopGenerationUnreadableText());
    }
    QVariantMap refused;
    const std::unique_ptr<SharedStart> shared = beginShared(system, kind, host, &refused);
    if (!shared) {
        return refused;
    }
    // Issue #924: one prefs snapshot for the whole start: the receiver it runs on, every build and the verdict.
    SessionArgPrefs prefs = session_args_prefs(m_prefs);
    const QVariantMap input = resolved(system, prefs);
    // Issue #940: startRecording()'s capture rides this start only; its route is checked before any build begins a
    // recording.
    refused = takeCapture(input, capture, &prefs);
    if (!refused.isEmpty()) {
        return refused;
    }
    // What it holds is the start's: it goes to the host with the argv, and back at every other way out of here.
    StartBuild ready;
    refused = buildForStart(input, &prefs, host, kind, capture, *shared, &ready);
    if (!refused.isEmpty()) {
        return refused;
    }
    auto result = dsd_qt::verdict(ready.error, input, prefs, ready.profileError, ready.fault);
    // Noted only for a start that goes to the host: the build with the folder can still refuse it, as a scan list's can.
    const bool asked = ready.error == SessionArgsError::None && host != nullptr;
    if (!ready.args.isEmpty()) {
        result.insert(QStringLiteral("receiver"), session_args_receiver_of_map(input));
    }
    if (asked) {
        host->noteStartAttempt(input.value(QStringLiteral("sourceType")).toString());
        // The argv that goes to the host passes the saved channels (or has none to pass): a failure before is over.
        note_dmr_channels_passed(ready.channelsUid);
        host->offerSessionHold(std::move(ready.hold));
    }
    const QPointer<DecoderHost> there(host);
    bool started =
        asked
        && (expects ? host->startWithStopExpectation(ready.args, expectedStopGeneration, expectedForegroundEpoch)
                    : host->start(ready.args));
    shared->end(started);
    if (there.isNull()) {
        started = false; // what heard of the start deleted it, and nothing is asked of it any more
    } else {
        there->offerSessionHold({});
    }
    endUnstartedRecording(ready.recording, started, there);
    result.insert(QStringLiteral("started"), started);
    if (expects) {
        // Only the host's answer to this start: a flag left from an earlier one says nothing of a build error.
        result.insert(QStringLiteral("superseded"), asked && !started && !there.isNull() && there->startSuperseded());
    }
    retainProfile(system, started, there);
    return result;
}

namespace {

/* @p profiles, which can be null, for SharedStart. */
SharedStart::RecordOf
record_of(const DecryptionProfileProvider* profiles) {
    return profiles == nullptr ? SharedStart::RecordOf()
                               : [profiles](const QString& uid) { return profiles->startRecord(uid); };
}

} // namespace

std::unique_ptr<SharedStart>
SessionArgsBuilder::recordsOfLists(const QVariantList& lists, const SavedSystemsModel* systems,
                                   const DecryptionProfileProvider* profiles) {
    SharedStart::RecordOf system;
    if (systems != nullptr) {
        system = [systems](const QString& uid) { return systems->getByUid(uid); };
    }
    return SharedStart::ofLists(lists, system, record_of(profiles));
}

std::unique_ptr<SharedStart>
SessionArgsBuilder::recordsOf(const QVariantMap& map, const QString& kind, const QVariantList& companions) const {
    if (kind == QLatin1String("scan")) {
        return recordsOfLists(QVariantList{map} + companions, m_systems, m_profiles);
    }
    auto shared = kind == QLatin1String("saved") ? SharedStart::ofSystem(map) : std::make_unique<SharedStart>();
    shared->useNamed(dsd_library::Store::Profiles, map.value(QStringLiteral("decryptionProfileUid")).toString(),
                     record_of(m_profiles), map.value(QStringLiteral("uid")).toString());
    return shared;
}

std::unique_ptr<SharedStart>
SessionArgsBuilder::beginShared(const QVariantMap& system, const QString& kind, DecoderHost* host,
                                QVariantMap* refusal) const {
    std::unique_ptr<SharedStart> shared = recordsOf(system, kind, {});
    if (std::unique_ptr<SharedStart> begun = SharedStart::take(*shared)) {
        return begun;
    }
    StartRefusal why;
    if (shared->begin(host, &why)) {
        return shared;
    }
    *refusal = start_refused(QStringLiteral("library"), why.text);
    if (why.text.isEmpty()) { // busy: nothing is wrong with the start, and it is told as one that the host did not take
        refusal->insert(QStringLiteral("ok"), true);
        refusal->insert(QStringLiteral("error"), QString());
    }
    return nullptr;
}

namespace {

/* @p refusal of a start of @p lists, or of a system for an empty list, as beginStart() gives it. */
QVariantMap
records_refusal(const StartRefusal& refusal, const QVariantList& lists) {
    const QString text = refusal.saidOf(lists);
    return {{QStringLiteral("error"), lists.isEmpty() ? QStringLiteral("library") : text},
            {QStringLiteral("errorText"), text},
            {QStringLiteral("uid"), refusal.uid},
            {QStringLiteral("category"), QStringLiteral("item")}};
}

} // namespace

QVariantMap
SessionArgsBuilder::beginStart(const QVariantMap& map, const QString& kind, const QVariantList& companions,
                               DecoderHost* host) const {
    if (SharedLists::instance() == nullptr) {
        return {};
    }
    std::unique_ptr<SharedStart> shared = recordsOf(map, kind, companions);
    StartRefusal why;
    if (shared->begin(host, &why)) {
        SharedStart::keep(std::move(shared));
        return {{QStringLiteral("began"), true}};
    }
    if (why.text.isEmpty()) {
        return {{QStringLiteral("busy"), true}};
    }
    return records_refusal(why, kind == QLatin1String("scan") ? QVariantList{map} + companions : QVariantList());
}

void
SessionArgsBuilder::endStart() {
    SharedStart::keep(nullptr);
}

QVariantMap
SessionArgsBuilder::changedStart(const QVariantMap& map, const QString& kind) const {
    const StartRefusal why = recordsOf(map, kind, {})->look();
    return why.text.isEmpty()
               ? QVariantMap()
               : records_refusal(why, kind == QLatin1String("scan") ? QVariantList{map} : QVariantList());
}

QString
SessionArgsBuilder::changedLists() {
    SharedLists* const lists = SharedLists::instance();
    const auto unread = [lists] {
        return lists->isUnread(dsd_library::Store::Systems) || lists->isUnread(dsd_library::Store::ScanLists);
    };
    // Rows that stay since the last reading failed are old ones, though the files are the same.
    if (lists == nullptr || (!unread() && !lists->shown().changed(false))) {
        return QString();
    }
    lists->readAgain();
    return session_sentence(
        {unread() ? dsd_session::MessageId::LibraryStartUnreadable : dsd_session::MessageId::LibraryStartChanged, {}});
}

void
SessionArgsBuilder::lookAtLists(bool content) {
    if (SharedLists* const lists = SharedLists::instance()) {
        lists->lookAgain(content);
    }
}

QVariantMap
SessionArgsBuilder::lookFor(const QString& kind, const QVariant& opened) {
    dsd_library::Saved there;
    if (SharedLists* const lists = SharedLists::instance()) {
        const auto store = kind == QLatin1String("saved")  ? dsd_library::Store::Systems
                           : kind == QLatin1String("scan") ? dsd_library::Store::ScanLists
                                                           : dsd_library::Store::Profiles;
        there.status = lists->lookFor(store, opened.value<OpenedRecord>());
    }
    return shared_answer(there);
}

QVariantMap
SessionArgsBuilder::lastLook(const StartBuild& ready, const SharedStart& shared) {
    const QString changed = ready.error == SessionArgsError::None ? shared.holds().text : QString();
    if (changed.isEmpty()) {
        return {};
    }
    if (!ready.channelsUid.isEmpty()) {
        SavedSystemsModel::removeDmrChannelsFile(ready.channelsUid);
    }
    return start_refused(QStringLiteral("library"), changed);
}

void
SessionArgsBuilder::retainProfile(const QVariantMap& system, bool started, const DecoderHost* host) const {
    if (started && host->sessionActive() && m_profiles) {
        m_profiles->retainForSession(system.value("decryptionProfileUid").toString());
    }
}

QVariantMap
SessionArgsBuilder::admitCapture(const CaptureStart* capture, bool recording, const DecoderHost* host) const {
    // The store's last check runs on the finished argv, just before the host: the build can write files and wait on the
    // recording store meanwhile. A refusal ends the recording session the build began.
    if (capture == nullptr || host == nullptr) {
        return {};
    }
    const QString code =
        m_captureAdmission ? m_captureAdmission(capture->path, capture->maxMb) : QStringLiteral("gone");
    if (code.isEmpty()) {
        return {};
    }
    endUnstartedRecording(recording, false, host);
    return start_refused(QStringLiteral("iq-capture-space"), capture_space_text(code));
}

bool
// cppcheck-suppress functionStatic // Q_INVOKABLE: QML calls this on the sessionArgs context object.
SessionArgsBuilder::freqValid(const QString& freqMhz) const {
    return session_args_freq_valid(freqMhz);
}

QVariantMap
SessionArgsBuilder::withAppReceiver(const QVariantMap& map) const {
    return session_args_apply_app_receiver(map, session_args_prefs(m_prefs).appReceiver);
}

QVariantMap
SessionArgsBuilder::startReceiver(const QVariantMap& map, bool scanList) const {
    (void)scanList; // A list map resolves as any other (gate r4 R22).
    return session_args_start_receiver(map, session_args_prefs(m_prefs));
}

bool
SessionArgsBuilder::appReceiverApplies(const QVariantMap& map) const {
    return session_args_app_receiver_applies(map, session_args_prefs(m_prefs).appReceiver);
}

QVariantMap
SessionArgsBuilder::preflightError(const QVariantMap& map) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return preflight_error(resolved(map, prefs), prefs);
}

QString
SessionArgsBuilder::endpointError(const QString& host, const QVariant& port) {
    return session_args_endpoint_error(host, port);
}

bool
SessionArgsBuilder::airspySerialValid(const QString& serial) {
    return app_receiver_airspy_serial_valid(serial);
}

QVariantMap
session_args_effective_airspy(const QVariantMap& airspy) {
    QVariantMap effective = app_receiver_airspy_defaults();
    for (const QString& key : app_receiver_airspy_keys()) {
        if (key != QLatin1String("serial") && airspy.contains(key)) {
            effective.insert(key, app_receiver_airspy_value(key, airspy.value(key)));
        }
    }
    // The device: as an Airspy's serial compares, without case; one no text names stays apart from every serial.
    const QVariant serial = app_receiver_airspy_serial_text(airspy.value(QStringLiteral("serial")));
    effective.insert(QStringLiteral("serial"), serial.isNull() ? QStringLiteral("?") : serial.toString().toUpper());
    return effective;
}

QVariantMap
SessionArgsBuilder::effectiveAirspy(const QVariant& airspy) {
    return session_args_effective_airspy(airspy.toMap());
}

QVariant
SessionArgsBuilder::airspySerialText(const QVariant& serial) {
    return app_receiver_airspy_serial_text(serial);
}

QString
SessionArgsBuilder::airspyValue(const QString& key, const QVariant& value) {
    return app_receiver_airspy_value(key, value);
}

QString
SessionArgsBuilder::amBandwidthError(const QString& sourceType, int bandwidthKhz) const {
    const int prefsKhz = m_prefs != nullptr ? m_prefs->bandwidthKhz() : SessionArgPrefs().bandwidthKhz;
    return am_bandwidth_error(sourceType, bandwidthKhz, prefsKhz);
}

bool
SessionArgsBuilder::extraArgsSetPauseHold() const {
    return m_prefs != nullptr && session_args_extra_sets_pause_hold(m_prefs->extraArgs());
}

bool
SessionArgsBuilder::extraArgsSetPreroll() const {
    return m_prefs != nullptr && session_args_extra_sets_preroll(m_prefs->extraArgs());
}

int
SessionArgsBuilder::effectiveBandwidthKhz(const QString& decodeFlag, const QString& sourceType,
                                          int bandwidthKhz) const {
    const int prefsKhz = m_prefs != nullptr ? m_prefs->bandwidthKhz() : SessionArgPrefs().bandwidthKhz;
    return session_args_effective_bandwidth_khz(decodeFlag, sourceType, bandwidthKhz, prefsKhz);
}

QString
SessionArgsBuilder::tetraRateError(const QString& decodeFlag, const QString& sourceType, int bandwidthKhz) const {
    const int prefsKhz = m_prefs != nullptr ? m_prefs->bandwidthKhz() : SessionArgPrefs().bandwidthKhz;
    return tetra_rate_error(decodeFlag, sourceType, bandwidthKhz, prefsKhz);
}

QString
SessionArgsBuilder::keyError(const QString& type, const QString& value, const QString& csvPath, int force,
                             const QString& protocol) {
    return key_error(type, value, csvPath, force, protocol);
}

} // namespace dsd_qt
