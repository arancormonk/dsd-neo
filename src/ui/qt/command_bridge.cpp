// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QChar>
#include <QCoreApplication>
#include <QFile>
#include <QLatin1String>
#include <QMap>
#include <QStringList>
#include <QVariant>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <stddef.h>
#include <utility>
#include "command_bridge.h"

#include <QByteArray>
#include <QDir>
#include <QMetaType>
#include <QTemporaryFile>
#include "json_store.h"
// WP0's C export payload uses a flexible array; only its fixed header is read in C++.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/id_pattern.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/app_control/recording_view.h>
#include <dsd-neo/app_control/scan_row_view.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/squelch.h>
#include <stdint.h>

#include <atomic>
#include <cstring>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <memory>
#include "decode_mode_flag.h"
#include "decryption_profile_provider.h"
#include "recording_status.h"
#include "saved_systems_model.h"
#include "scan_avoid_list_model.h"
#include "session_args.h"
#include "shared_lists.h"
#include "shared_start.h"
#include "shown_action_token.h"

namespace dsd_qt {

namespace {

/** COALESCED is success too: the queue merged this submit into a pending one. */
bool
accepted(int status) {
    return status == DSD_APP_COMMAND_SUBMIT_QUEUED || status == DSD_APP_COMMAND_SUBMIT_COALESCED;
}

/** @brief Submit the recording setting @p command with @p value; a negative @p value is none to send. False only when
 *         the queue refused it. */
bool
send_setting_unless_none(int command, int value) {
    return value < 0 || accepted(dsd_app_command_set_i32(command, value));
}

} // namespace

CommandBridge::CommandBridge(QObject* parent) : QObject(parent) {
    /* Answers published before this bridge existed were never its own. */
    dsd_app_dmr_channel_set_result latest = {};
    m_dmrChannelCursor = dsd_app_dmr_channel_set_result_get(&latest) ? latest.sequence : 0U;
    /* Discussion #900 F3: an edit the decoder applied just before the app quits (Android's activity teardown exits the
       event loop with a poll still due) is kept on its saved system here, while this bridge, the saved systems and the
       QML that says the outcome are all still alive: main() destroys them once the loop returned. */
    if (QCoreApplication* app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, &CommandBridge::pollDmrChannelResults);
    }
}

CommandBridge::~CommandBridge() = default;

// WP-D1: typed policy edits; backend owns bounds, aliases and version validation.
namespace {

/* The row a single-row edit names (B14): the listed row's table index, its kind and its key. tableIndex -1 is a
 * heard-only ID or a bounds-only edit; a pattern row (non-empty pattern, 0/0 bounds) always carries its index. The
 * pattern's characters are the decoder's to judge. */
struct TalkgroupRowToken {
    int32_t index = -1;
    uint8_t kind = DSD_APP_TG_ROW_EXACT;
    QByteArray pattern;
};

bool
makeTalkgroupRowToken(unsigned int start, unsigned int end, int tableIndex, const QString& pattern,
                      TalkgroupRowToken* out) {
    if (end < start || tableIndex < -1) {
        return false;
    }
    out->index = tableIndex;
    out->pattern = pattern.toUtf8();
    if (out->pattern.isEmpty()) {
        out->kind = start != end ? DSD_APP_TG_ROW_RANGE : DSD_APP_TG_ROW_EXACT;
        return true;
    }
    out->kind = DSD_APP_TG_ROW_PATTERN;
    return tableIndex >= 0 && start == 0 && end == 0 && out->pattern.size() < DSD_ID_PATTERN_TEXT_MAX
           && !out->pattern.contains('\0');
}

template <typename Payload>
void
applyTalkgroupRowToken(const TalkgroupRowToken& token, Payload* p) {
    p->table_index = token.index;
    p->kind = token.kind;
    DSD_MEMCPY(p->pattern, token.pattern.constData(), static_cast<size_t>(token.pattern.size()));
}

/* The row an edit names: its bounds, the list version it was captured at and its row token parts. */
struct TalkgroupRowRef {
    unsigned int start;
    unsigned int end;
    const QString& context;
    unsigned int generation;
    int tableIndex;
    const QString& pattern;
};

/* The values an edit sets; `fields` says which of them apply. */
struct TalkgroupRowValues {
    const QString& name;
    bool listen;
    int priority;
    bool preempt;
    uint32_t fields;
    bool record;
};

bool
submitTalkgroupRow(const TalkgroupRowRef& row, const TalkgroupRowValues& values) {
    bool ok = false;
    dsd_app_tg_row_payload p = {};
    p.policy_context = row.context.toULongLong(&ok);
    const QByteArray utf8 = values.name.toUtf8();
    TalkgroupRowToken token;
    if (!ok || !makeTalkgroupRowToken(row.start, row.end, row.tableIndex, row.pattern, &token) || values.priority < 0
        || values.priority > 100 || utf8.size() >= static_cast<qsizetype>(sizeof p.name) || utf8.contains('\0')) {
        return false;
    }
    applyTalkgroupRowToken(token, &p);
    p.id_start = row.start;
    p.id_end = row.end;
    p.policy_generation = row.generation;
    p.fields = values.fields;
    p.listen = values.listen;
    p.priority = values.priority;
    p.preempt = values.preempt;
    p.record = values.record ? 1U : 0U;
    DSD_MEMCPY(p.name, utf8.constData(), static_cast<size_t>(utf8.size()));
    return accepted(dsd_app_command_submit(DSD_APP_CMD_TG_ROW_SET, &p, sizeof p));
}

/* The row field one setTalkgroupPolicy() change edits; 0 for a key it does not know or a value of the wrong kind. */
uint32_t
talkgroup_change_field(const QString& key, const QVariant& value) {
    if (key == QStringLiteral("name") && value.typeId() == QMetaType::QString) {
        return DSD_APP_TG_FIELD_NAME;
    }
    if (key == QStringLiteral("listening") && value.typeId() == QMetaType::Bool) {
        return DSD_APP_TG_FIELD_LISTEN;
    }
    if (key == QStringLiteral("preempt") && value.typeId() == QMetaType::Bool) {
        return DSD_APP_TG_FIELD_PREEMPT;
    }
    if (key == QStringLiteral("record") && value.typeId() == QMetaType::Bool) {
        return DSD_APP_TG_FIELD_RECORD;
    }
    if (key == QStringLiteral("priority")) {
        bool ok = false;
        const double priority = value.toDouble(&ok);
        if (!ok || !(priority >= 0 && priority <= 100) || std::fmod(priority, 1.0) != 0.0) {
            return 0U;
        }
        return DSD_APP_TG_FIELD_PRIORITY;
    }
    return 0U;
}
} // namespace

bool
CommandBridge::setTalkgroupPolicy(unsigned int idStart, unsigned int idEnd, const QString& context,
                                  unsigned int generation, const QVariantMap& changes, int tableIndex,
                                  const QString& pattern) const {
    uint32_t fields = 0;
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        const uint32_t field = talkgroup_change_field(it.key(), it.value());
        if (field == 0U) {
            return false;
        }
        fields |= field;
    }
    if (!fields) {
        return false;
    }
    const QString name = changes.value(QStringLiteral("name")).toString();
    return submitTalkgroupRow(
        {idStart, idEnd, context, generation, tableIndex, pattern},
        {name, changes.value(QStringLiteral("listening")).toBool(), changes.value(QStringLiteral("priority")).toInt(),
         changes.value(QStringLiteral("preempt")).toBool(), fields, changes.value(QStringLiteral("record")).toBool()});
}

bool
CommandBridge::renameTalkgroup(unsigned int idStart, unsigned int idEnd, const QString& context,
                               unsigned int generation, const QString& name, int tableIndex,
                               const QString& pattern) const {
    return submitTalkgroupRow({idStart, idEnd, context, generation, tableIndex, pattern},
                              {name, false, 0, false, DSD_APP_TG_FIELD_NAME, false});
}

bool
// cppcheck-suppress functionStatic // Q_INVOKABLE: QML submits additions through this context object.
CommandBridge::addTalkgroup(unsigned int idStart, unsigned int idEnd, const QString& context, unsigned int generation,
                            const QString& name, bool listen, int priority, bool preempt, bool record) const {
    const QString noPattern;
    return submitTalkgroupRow({idStart, idEnd, context, generation, -1, noPattern},
                              {name, listen, priority, preempt,
                               DSD_APP_TG_FIELD_NAME | DSD_APP_TG_FIELD_LISTEN | DSD_APP_TG_FIELD_PRIORITY
                                   | DSD_APP_TG_FIELD_PREEMPT
                                   | (listen ? static_cast<uint32_t>(DSD_APP_TG_FIELD_RECORD) : 0U),
                               record});
}

bool
CommandBridge::removeTalkgroup(unsigned int idStart, unsigned int idEnd, const QString& context,
                               unsigned int generation, int tableIndex, const QString& pattern) const {
    bool ok = false;
    dsd_app_tg_range_payload p = {};
    p.policy_context = context.toULongLong(&ok);
    TalkgroupRowToken token;
    if (!ok || !makeTalkgroupRowToken(idStart, idEnd, tableIndex, pattern, &token)) {
        return false;
    }
    applyTalkgroupRowToken(token, &p);
    p.id_start = idStart;
    p.id_end = idEnd;
    p.policy_generation = generation;
    return accepted(dsd_app_command_submit(DSD_APP_CMD_TG_ROW_REMOVE, &p, sizeof p));
}

bool
CommandBridge::saveTalkgroupList(const QString& context, unsigned int generation, const QString& path) const {
    bool ok = false;
    const uint64_t version = context.toULongLong(&ok);
    const QByteArray utf8 = path.toUtf8();
    if (!ok || utf8.isEmpty() || utf8.size() >= 1024 || utf8.contains('\0')) {
        return false;
    }
    QByteArray payload(static_cast<qsizetype>(offsetof(dsd_app_tg_export_payload, path)) + utf8.size() + 1, '\0');
    DSD_MEMCPY(payload.data() + offsetof(dsd_app_tg_export_payload, policy_context), &version, sizeof version);
    DSD_MEMCPY(payload.data() + offsetof(dsd_app_tg_export_payload, policy_generation), &generation, sizeof generation);
    DSD_MEMCPY(payload.data() + offsetof(dsd_app_tg_export_payload, path), utf8.constData(),
               static_cast<size_t>(utf8.size()));
    return accepted(
        dsd_app_command_submit(DSD_APP_CMD_TG_LIST_EXPORT, payload.constData(), static_cast<size_t>(payload.size())));
}

// End WP-D1.

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::toggleMute() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_TOGGLE_MUTE));
}

bool
CommandBridge::holdTalkgroup(unsigned int talkgroup) {
    const bool queued = accepted(dsd_app_command_set_u32(DSD_APP_CMD_TG_HOLD_SET, static_cast<uint32_t>(talkgroup)));
    if (queued) {
        Q_EMIT operatorIntentSubmitted(talkgroup != 0 ? QStringLiteral("hold") : QStringLiteral("release"));
    }
    return queued;
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::lockoutCall(const QString& action) const {
    dsd_app_call_action_payload shown;
    return shownActionFromToken(action, &shown)
           && accepted(dsd_app_command_call_action(DSD_APP_CMD_LOCKOUT_SLOT, &shown));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::skipCall(const QString& action) const {
    dsd_app_call_action_payload shown;
    return shownActionFromToken(action, &shown) && accepted(dsd_app_command_call_action(DSD_APP_CMD_SKIP_SLOT, &shown));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setTalkgroupListening(unsigned int idStart, unsigned int idEnd, bool listen, const QString& context,
                                     unsigned int generation, int tableIndex, const QString& pattern) const {
    dsd_app_tg_listen_payload payload;
    DSD_MEMSET(&payload, 0, sizeof(payload));
    TalkgroupRowToken token;
    bool ok = context.isEmpty();
    payload.policy_context = ok ? 0U : context.toULongLong(&ok);
    if (!ok || !makeTalkgroupRowToken(idStart, idEnd, tableIndex, pattern, &token)
        || (tableIndex >= 0 && context.isEmpty())) {
        return false;
    }
    applyTalkgroupRowToken(token, &payload);
    payload.policy_generation = context.isEmpty() ? 0U : generation;
    payload.id_start = idStart;
    payload.id_end = idEnd;
    payload.listen = listen ? 1 : 0;
    return accepted(dsd_app_command_set_tg_listen(&payload));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE entry point.
CommandBridge::setPersistTgLockouts(bool persist) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET, persist ? 1 : 0));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE entry point.
CommandBridge::setRelaxedCrc(bool on) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_AGGR_SYNC_TOGGLE, on ? 1 : 0));
}

void
CommandBridge::noteRecording(const QString& refusal) const {
    if (m_recordingStatus != nullptr) {
        if (refusal.isEmpty()) {
            m_recordingStatus->noteSent();
        } else {
            m_recordingStatus->noteRefusal(refusal);
        }
    }
}

bool
CommandBridge::recordingSessionLive(dsd_app_recording_view* view) const {
    // A view stays readable after its run ends, so whether a session is on comes from the host (through the status).
    if (m_recordingStatus != nullptr && !m_recordingStatus->sessionActive()) {
        noteRecording(QStringLiteral("no-session"));
        return false;
    }
    // Until the run is up the view is the last run's, whose folder and mode say nothing of this session's. A
    // process's first run publishes none until then: that session is starting too, not missing.
    if (m_recordingStatus != nullptr && !m_recordingStatus->runUp()) {
        noteRecording(QStringLiteral("starting"));
        return false;
    }
    if (dsd_app_recording_view_get(view) != 1) {
        noteRecording(QStringLiteral("no-session"));
        return false;
    }
    return true;
}

bool
CommandBridge::setRecordCalls(bool on, bool unknownOnly, int analogMaxGapMs, int analogPrerollMs) const {
    dsd_app_recording_view view{};
    if (!recordingSessionLive(&view)) {
        return false;
    }
    // Never record-on into a session the app gave no folder: it would record outside the app's storage.
    if (on && view.journal_named == 0U) {
        noteRecording(QStringLiteral("storage-unavailable"));
        return false;
    }
    // Nothing either way in a session recording to the user's own static WAV: a start would close it, and so would a
    // stop. The preference applies at the next start.
    if (view.mode == DSD_APP_RECORDING_MODE_STATIC) {
        noteRecording(QStringLiteral("static-wav"));
        return false;
    }
    // On: the analog pause hold, the NFM pre-roll and unknown-only first, so the first call recorded already follows
    // them, and the start last. Off: the stop first, so a refused second submit never leaves the session recording
    // more than it did (unknown-only cleared, the stop refused). The stop is the switch: once it is in, unknown-only
    // follows best effort, as it applies only while calls record and a later start sends it first, and the status
    // keeps describing the stop. The hold and the pre-roll are left as they are: the decoder uses them only while
    // calls record, and a later start sends them again. A negative hold or pre-roll is none to send: the session's
    // own stands (one its extra options set).
    if (on) {
        const bool sent = send_setting_unless_none(DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET, analogMaxGapMs)
                          && send_setting_unless_none(DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET, analogPrerollMs)
                          && accepted(dsd_app_command_set_i32(DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET, unknownOnly ? 1 : 0))
                          && accepted(dsd_app_command_submit(DSD_APP_CMD_WAV_START, nullptr, 0));
        if (sent) {
            noteRecording(QString());
        }
        return sent;
    }
    if (!accepted(dsd_app_command_submit(DSD_APP_CMD_WAV_STOP, nullptr, 0))) {
        return false;
    }
    noteRecording(QString());
    if (accepted(dsd_app_command_set_i32(DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET, 0)) && m_recordingStatus != nullptr) {
        m_recordingStatus->noteFollowUp(DSD_APP_CMD_WAV_STOP, DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET);
    }
    return true;
}

bool
CommandBridge::setRecordUnknownOnly(bool on) const {
    return sendWhileRecording(DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET, on ? 1 : 0);
}

bool
CommandBridge::setAnalogRecordMaxGap(int ms) const {
    return sendWhileRecording(DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET, ms);
}

bool
CommandBridge::setAnalogRecordPreroll(int ms) const {
    return sendWhileRecording(DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET, ms);
}

bool
CommandBridge::sendWhileRecording(int command, int value) const {
    dsd_app_recording_view view{};
    if (!recordingSessionLive(&view)) {
        return false;
    }
    // Whether the session records each call, a switch still applying counted as done. That is the queue's latest
    // switch, not the view's latest command: a setting sent behind a start names itself there, and the start is still
    // on its way. A toggle or a config's recording still applying counts as recording: sent, a setting changes nothing
    // while no call records, and kept back it would be lost if one does.
    const int queued = view.pending_switch_id;
    const bool recording =
        queued == 0 ? view.per_call != 0U : queued != DSD_APP_CMD_WAV_STOP && queued != DSD_APP_CMD_WAV_STATIC_OPEN;
    if (!recording) {
        return true;
    }
    // Sent, it is the command the status shows applying, or refused (under Signal search), like Record calls.
    const bool sent = accepted(dsd_app_command_set_i32(command, value));
    if (sent) {
        noteRecording(QString());
    }
    return sent;
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE entry point.
CommandBridge::clearTemporaryTgAvoids(const QString& context) const {
    bool valid = false;
    const uint64_t value = context.toULongLong(&valid);
    return valid && accepted(dsd_app_command_submit(DSD_APP_CMD_TG_SESSION_AVOID_CLEAR, &value, sizeof value));
}

bool
CommandBridge::setAllTalkgroupsListening(bool listen, const QString& tag) const {
    dsd_app_tg_listen_all_payload payload;
    DSD_MEMSET(&payload, 0, sizeof(payload));
    payload.listen = listen ? 1 : 0;
    DSD_SNPRINTF(payload.tags, sizeof(payload.tags), "%s", tag.toUtf8().constData());
    return accepted(dsd_app_command_set_tg_listen_all(&payload));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearEncLockouts() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_ENC_LOCKOUT_CLEAR));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setScanHold(bool hold, const QString& action) const {
    dsd_app_scan_action_payload shown;
    if (!shownActionFromToken(action, &shown)) {
        return false;
    }
    shown.hold = hold ? 1U : 0U;
    return accepted(dsd_app_command_scan_action(DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::avoidScanChannel(const QString& action) const {
    dsd_app_scan_action_payload shown;
    return shownActionFromToken(action, &shown)
           && accepted(dsd_app_command_scan_action(DSD_APP_CMD_SCAN_AVOID, &shown));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearScanAvoids() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_SCAN_AVOID_CLEAR));
}

void
CommandBridge::setScanAvoids(ScanAvoidListModel* list) {
    m_scanAvoids = list;
}

bool
CommandBridge::restoreScanAvoid(const QString& key) const {
    if (m_scanAvoids == nullptr) {
        return false;
    }
    const QVariantMap entry = m_scanAvoids->entry(key);
    dsd_app_scan_avoid_remove_payload payload;
    return !entry.isEmpty() && scanAvoidIdentity(entry, &payload)
           && accepted(dsd_app_command_scan_avoid_remove(&payload));
}

namespace {

/* A 64-bit identity field: a decimal string, as QML and the avoid list carry it. */
bool
parse_u64_field(const QVariantMap& entry, const char* name, uint64_t* out) {
    bool ok = false;
    *out = entry.value(QLatin1String(name)).toString().toULongLong(&ok, 10);
    return ok;
}

bool
scan_avoid_lcn_identity(const QVariantMap& entry, dsd_app_scan_avoid_remove_payload* out) {
    bool ok = false;
    const int row = entry.value("row").toInt(&ok);
    if (!ok || row < 0 || !parse_u64_field(entry, "instance", &out->instance)
        || !parse_u64_field(entry, "listRev", &out->list_rev)
        || !parse_u64_field(entry, "frequencyHz", &out->frequency_hz)) {
        return false;
    }
    out->row = row;
    return true;
}

bool
scan_avoid_trunk_identity(const QVariantMap& entry, dsd_app_scan_avoid_remove_payload* out) {
    bool ok = false;
    const qulonglong session = entry.value("session").toULongLong(&ok);
    const QByteArray target = entry.value("targetId").toString().toUtf8();
    /* Checked before any narrowing; an id that would reach the decoder cut short, or not fit, is refused. */
    if (!ok || session == 0U || session > UINT32_MAX || target.isEmpty() || target.contains('\0')
        || static_cast<size_t>(target.size()) >= sizeof(out->target_id)) {
        return false;
    }
    out->session = static_cast<uint32_t>(session);
    std::memcpy(out->target_id, target.constData(), static_cast<size_t>(target.size()));
    out->row = -1;
    return true;
}

} // namespace

bool
CommandBridge::scanAvoidIdentity(const QVariantMap& entry, dsd_app_scan_avoid_remove_payload* out) {
    if (out == nullptr) {
        return false;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    bool ok = false;
    const int kind = entry.value("kind").toInt(&ok);
    bool parsed = false;
    if (ok && kind == DSD_APP_SCAN_AVOID_KIND_LCN) {
        parsed = scan_avoid_lcn_identity(entry, out);
    } else if (ok && kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN) {
        parsed = scan_avoid_trunk_identity(entry, out);
    }
    if (!parsed) {
        DSD_MEMSET(out, 0, sizeof(*out));
        return false;
    }
    out->kind = static_cast<uint32_t>(kind);
    return true;
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::previousChannel() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_CHANNEL_CYCLE_PREV));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::nextChannel() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_CHANNEL_CYCLE));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::resumeScan() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_SCAN_RESUME));
}

bool
CommandBridge::tuneHz(unsigned int hz) const {
    return accepted(dsd_app_command_set_u32(DSD_APP_CMD_RTL_SET_FREQ, static_cast<uint32_t>(hz)));
}

bool
CommandBridge::manualTuneHz(unsigned int hz) {
    const bool queued = accepted(dsd_app_command_set_u32(DSD_APP_CMD_MANUAL_TUNE, static_cast<uint32_t>(hz)));
    if (queued) {
        Q_EMIT operatorIntentSubmitted(QStringLiteral("manualTune"));
    }
    return queued;
}

bool
CommandBridge::releaseTuner() {
    const bool queued = accepted(dsd_app_command_action(DSD_APP_CMD_TUNER_RELEASE));
    if (queued) {
        Q_EMIT operatorIntentSubmitted(QStringLiteral("releaseTuner"));
    }
    return queued;
}

bool
CommandBridge::setTrunking(bool on) {
    const bool queued = accepted(dsd_app_command_set_i32(DSD_APP_CMD_TRUNK_SET, on ? 1 : 0));
    if (queued) {
        Q_EMIT operatorIntentSubmitted(on ? QStringLiteral("trunkingOn") : QStringLiteral("trunkingOff"));
    }
    return queued;
}

bool
CommandBridge::setTunerGain(int gain_db) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_GAIN, static_cast<int32_t>(gain_db)));
}

namespace {

/* Issue #899: the next squelch request's tag, a positive int, so QML compares it with the metrics reading as the same
   number; process-wide, so no two requests share one across sessions. */
uint32_t
nextSquelchRequest() {
    static std::atomic<quint32> next{1};
    uint32_t id = next.fetch_add(1) & 0x7fffffffU;
    if (!id) {
        id = next.fetch_add(1) & 0x7fffffffU;
    }
    return id;
}

/* Submit a configured-default squelch setting, tagged: its tag once queued (the decoder answers it through
   MetricsModel::configuredSquelchRequestAnswered), 0 when the queue refused it. */
int
submitSquelchSetting(dsd_app_squelch_setting_payload payload) {
    payload.request_id = nextSquelchRequest();
    if (!accepted(dsd_app_command_submit(DSD_APP_CMD_RTL_SET_SQL_SETTING, &payload, sizeof payload))) {
        return 0;
    }
    return static_cast<int>(payload.request_id);
}

/* A dynamic setting for the configured default: AUTO with its margin, or NOISE with its quieting. */
int
submitDynamicSquelch(int mode, int marginDb) {
    if (marginDb < DSD_SQUELCH_MARGIN_MIN_DB || marginDb > DSD_SQUELCH_MARGIN_MAX_DB) {
        return 0;
    }
    dsd_app_squelch_setting_payload payload = {};
    payload.mode = mode;
    payload.margin_db = marginDb;
    return submitSquelchSetting(payload);
}

} // namespace

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setSquelchDb(double db) const {
    if (!std::isfinite(db)) {
        return 0;
    }
    /* As DSD_APP_CMD_RTL_SET_SQL_DB stores it (svc_rtl_set_sql_db()): 0 dB or more is off, anything below a threshold
       in dB. Sent as the whole setting so the request carries its tag. */
    dsd_app_squelch_setting_payload payload = {};
    payload.mode = DSD_SQUELCH_MODE_LEVEL;
    payload.level = db >= 0.0 ? 0.0 : dsd_squelch_level_from_sql(db);
    return submitSquelchSetting(payload);
}

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setSquelchAuto(int marginDb) const {
    return submitDynamicSquelch(DSD_SQUELCH_MODE_AUTO, marginDb);
}

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setSquelchNoise(int marginDb) const {
    return submitDynamicSquelch(DSD_SQUELCH_MODE_NOISE, marginDb);
}

QVariant
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::restoreSquelchLevel() const {
    dsd_app_squelch_view view{};
    if (dsd_app_squelch_view_get(dsd_app_get_latest_opts_snapshot(), dsd_app_get_latest_snapshot(), &view) != 0) {
        return {};
    }
    dsd_app_squelch_setting_payload payload = {};
    payload.mode = DSD_SQUELCH_MODE_LEVEL;
    payload.level = view.configured_level;
    const int request = submitSquelchSetting(payload);
    if (!request) {
        return {};
    }
    int whole_db = 0;
    const bool whole = dsd_squelch_level_is_whole_db(payload.level, &whole_db) == 1;
    QVariantMap asked;
    asked.insert(QStringLiteral("request"), request);
    asked.insert(QStringLiteral("off"), dsd_squelch_is_off(payload.level) != 0);
    asked.insert(QStringLiteral("whole"), whole);
    asked.insert(QStringLiteral("db"), whole ? whole_db : 0);
    return asked;
}

bool
CommandBridge::setNfmBandwidthHz(int hz) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_NFM_BANDWIDTH_SET, static_cast<int32_t>(hz)));
}

bool
CommandBridge::setAmBandwidthHz(int hz) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_AM_BANDWIDTH_SET, static_cast<int32_t>(hz)));
}

bool
CommandBridge::setToneFilter(int mode, const QString& list) const {
    const QByteArray utf8 = list.toUtf8();
    /* A list with a NUL in it would reach the decoder cut short; the setter refuses one too long to carry. */
    if (utf8.contains('\0')) {
        return false;
    }
    return accepted(dsd_app_command_set_tone_filter(static_cast<int32_t>(mode), utf8.constData()));
}

QString
CommandBridge::toneFilterError(int mode, const QString& list) const {
    const QByteArray utf8 = list.toUtf8();
    if (utf8.contains('\0')) {
        return tr("the list holds a NUL character");
    }
    dsd_tone_set set;
    char why[DSD_TONE_LIST_ERROR_SIZE] = "";
    if (dsd_tone_filter_check(mode, utf8.constData(), &set, why, sizeof why) == 0) {
        return {};
    }
    return QString::fromUtf8(why);
}

bool
CommandBridge::setAirspy(const QString& key, const QString& value) const {
    const QByteArray k = (QStringLiteral("airspy_") + key).toUtf8();
    const QByteArray v = value.toUtf8();
    dsd_app_airspy_setting_payload p{};
    if (k.contains('\0') || v.contains('\0') || k.size() >= (qsizetype)sizeof p.key
        || v.size() >= (qsizetype)sizeof p.value) {
        return false;
    }
    DSD_SNPRINTF(p.key, sizeof p.key, "%s", k.constData());
    DSD_SNPRINTF(p.value, sizeof p.value, "%s", v.constData());
    return accepted(dsd_app_command_submit(DSD_APP_CMD_AIRSPY_SET, &p, sizeof p));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setPpm(int ppm) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_PPM, static_cast<int32_t>(ppm)));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setModulation(int modulation) const {
    if (modulation < 0 || modulation > 2) {
        return false;
    }
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_MOD_SET, static_cast<int32_t>(modulation)));
}

bool
CommandBridge::setDecodeMode(int mode) const {
    return accepted(dsd_app_command_set_i32(DSD_APP_CMD_DECODE_MODE_SET, static_cast<int32_t>(mode)));
}

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::decodeModeForFlag(const QString& flag) const {
    return decode_mode_for_flag(flag);
}

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::cycleHistoryMode() const {
    return dsd_app_frontend_history_cycle_mode();
}

bool
CommandBridge::importChannelMap(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, path.toUtf8().constData()));
}

bool
CommandBridge::importP25Bandplan(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_P25_BANDPLAN, path.toUtf8().constData()));
}

bool
CommandBridge::importGroupList(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, path.toUtf8().constData()));
}

bool
CommandBridge::reloadGroupList(const QString& path) const {
    if (path.isEmpty()) {
        return accepted(dsd_app_command_action(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD));
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, path.toUtf8().constData()));
}

bool
CommandBridge::reloadChannelMap(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD, path.toUtf8().constData()));
}

bool
CommandBridge::importKeys(const QString& path, bool hex) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(hex ? DSD_APP_CMD_IMPORT_KEYS_HEX : DSD_APP_CMD_IMPORT_KEYS_DEC,
                                               path.toUtf8().constData()));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearChannelMap() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_IMPORT_CHANNEL_MAP_CLEAR));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearGroupList() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearKeys() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_IMPORT_KEYS_CLEAR));
}

bool
CommandBridge::importSrcList(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    return accepted(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_SRC_LIST, path.toUtf8().constData()));
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::clearSrcList() const {
    return accepted(dsd_app_command_action(DSD_APP_CMD_IMPORT_SRC_LIST_CLEAR));
}

// WP-D2: QString/QML copies cannot promise erasure. Wipe owned UTF-8 and wire copies.
bool
CommandBridge::applyEncryptionKey(const QString& type, const QString& value) const {
    dsd_app_key_direct_payload payload = {};
    if (type == QLatin1String("basic")) {
        payload.key_type = DSD_APP_KEY_TYPE_BASIC;
    } else if (type == QLatin1String("hex")) {
        payload.key_type = DSD_APP_KEY_TYPE_HEX;
    } else if (type == QLatin1String("rc4")) {
        payload.key_type = DSD_APP_KEY_TYPE_RC4;
    } else if (type == QLatin1String("scrambler")) {
        payload.key_type = DSD_APP_KEY_TYPE_SCRAMBLER;
    } else if (type == QLatin1String("m17Scrambler")) {
        payload.key_type = DSD_APP_KEY_TYPE_M17_SCRAMBLER;
    } else if (type == QLatin1String("m17Aes")) {
        payload.key_type = DSD_APP_KEY_TYPE_M17_AES;
    } else {
        return false;
    }
    QString normalized = session_args_key_value_normalize(type, value);
    QByteArray bytes = normalized.toUtf8();
    DSD_SECURE_ZERO(normalized.data(), static_cast<size_t>(normalized.size()) * sizeof(QChar));
    const bool fits = bytes.size() < static_cast<qsizetype>(sizeof payload.value) && !bytes.contains('\0');
    int result = DSD_APP_COMMAND_SUBMIT_REJECTED;
    if (fits) {
        DSD_MEMCPY(payload.value, bytes.constData(), static_cast<size_t>(bytes.size()));
        result = dsd_app_command_submit(DSD_APP_CMD_KEY_DIRECT_SET, &payload, sizeof payload);
    }
    DSD_SECURE_ZERO(bytes.data(), static_cast<size_t>(bytes.size()));
    DSD_SECURE_ZERO(&payload, sizeof payload);
    return accepted(result);
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::setForceKeyMode(int mode) const {
    return mode >= 0 && mode <= 2 && accepted(dsd_app_command_set_i32(DSD_APP_CMD_FORCE_KEY_SET, mode));
}

void
CommandBridge::acknowledgeDecryptionResult(quint64 requestId) {
    if (requestId == m_pendingKeyRequest) {
        m_pendingKeyRequest = 0;
    }
}

int
CommandBridge::scanRowFieldSquelch() {
    return DSD_SCAN_ROW_FIELD_SQUELCH;
}

int
CommandBridge::scanRowFieldWidth() {
    return DSD_SCAN_ROW_FIELD_WIDTH;
}

int
CommandBridge::scanRowFieldTone() {
    return DSD_SCAN_ROW_FIELD_TONE;
}

int
CommandBridge::scanRowFieldGain() {
    return DSD_SCAN_ROW_FIELD_GAIN;
}

int
CommandBridge::scanRowEditSet() {
    return DSD_SCAN_ROW_EDIT_SET;
}

int
CommandBridge::scanRowEditInherit() {
    return DSD_SCAN_ROW_EDIT_INHERIT;
}

int
CommandBridge::scanRowEditReset() {
    return DSD_SCAN_ROW_EDIT_RESET;
}

int
CommandBridge::squelchModeLevel() {
    return DSD_SQUELCH_MODE_LEVEL;
}

int
CommandBridge::squelchModeAuto() {
    return DSD_SQUELCH_MODE_AUTO;
}

int
CommandBridge::squelchModeNoise() {
    return DSD_SQUELCH_MODE_NOISE;
}

int
CommandBridge::squelchMarginMinDb() {
    return DSD_SQUELCH_MARGIN_MIN_DB;
}

int
CommandBridge::squelchMarginMaxDb() {
    return DSD_SQUELCH_MARGIN_MAX_DB;
}

int
CommandBridge::squelchMarginDefaultDb() {
    return DSD_SQUELCH_MARGIN_DEFAULT_DB;
}

namespace {
QVariantMap
receivePolicyMap(const dsd_receive_policy& policy) {
    QVariantList filters, names;
    for (int kind = 0; kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        char allow[DSD_RECEIVE_LIST_MAX + 1], block[DSD_RECEIVE_LIST_MAX + 1];
        (void)dsd_receive_set_format(kind, &policy.filters[kind].allow, allow, sizeof allow);
        (void)dsd_receive_set_format(kind, &policy.filters[kind].block, block, sizeof block);
        filters.append(QVariantMap{{"enabled", policy.filters[kind].enabled != 0},
                                   {"allow", QString::fromUtf8(allow)},
                                   {"block", QString::fromUtf8(block)}});
    }
    for (unsigned int i = 0; i < policy.names.count; i++) {
        const auto& rule = policy.names.rules[i];
        char value[32];
        (void)dsd_receive_value_format(rule.kind, rule.value, value, sizeof value);
        names.append(QVariantMap{{"kind", qMin(static_cast<int>(rule.kind), 4)},
                                 {"value", QString::fromUtf8(value)},
                                 {"name", QString::fromUtf8(rule.name)}});
    }
    return {{"filters", filters}, {"names", names}};
}

QString
receivePayload(int kind, bool enabled, const QString& allow, const QString& block, const QVariantList& names,
               dsd_app_receive_payload* out) {
    *out = {};
    out->kind = kind;
    out->enabled = enabled;
    const QByteArray a = allow.toUtf8(), b = block.toUtf8();
    if (a.contains('\0') || b.contains('\0') || a.size() >= static_cast<qsizetype>(sizeof out->allow)
        || b.size() >= static_cast<qsizetype>(sizeof out->block)) {
        return QStringLiteral("The identifier list is too long or contains a NUL character.");
    }
    DSD_MEMCPY(out->allow, a.constData(), static_cast<size_t>(a.size()));
    DSD_MEMCPY(out->block, b.constData(), static_cast<size_t>(b.size()));
    dsd_receive_policy checked{};
    char why[160] = "";
    if (kind == DSD_RECEIVE_FILTER_COUNT) {
        for (const QVariant& item : names) {
            const QVariantMap rule = item.toMap();
            const QByteArray text =
                (rule.value("value").toString() + QLatin1Char('=') + rule.value("name").toString()).toUtf8();
            if (text.contains('\0')
                || dsd_receive_name_add(&checked.names, rule.value("kind").toInt(), text.constData(), why,
                                        sizeof why)) {
                return why[0] ? QString::fromUtf8(why) : QStringLiteral("A name contains a NUL character.");
            }
        }
        if (dsd_receive_names_format(&checked.names, out->names, sizeof out->names) < 0) {
            return QStringLiteral("The naming table is too long.");
        }
    }
    return dsd_receive_edit_parse(&checked, kind, enabled, out->allow, out->block, out->names, why, sizeof why)
               ? QString::fromUtf8(why)
               : QString();
}
} // namespace

QVariantMap
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::receiveContext() const {
    dsd_receive_policy policy{};
    dsd_scan_mode_configured_receive(dsd_app_get_latest_opts_snapshot(), dsd_app_get_latest_snapshot(), &policy);
    return receivePolicyMap(policy);
}

int
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::receiveField(int kind) const {
    return kind >= 0 && kind <= DSD_RECEIVE_FILTER_COUNT ? DSD_SCAN_ROW_FIELD_SLOT << kind : 0;
}

QString
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::receiveError(int kind, bool enabled, const QString& allow, const QString& block,
                            const QVariantList& names) const {
    dsd_app_receive_payload payload{};
    return receivePayload(kind, enabled, allow, block, names, &payload);
}

bool
CommandBridge::setReceive(int kind, bool enabled, const QString& allow, const QString& block, const QVariantList& names,
                          const QVariantMap& row, int action) const {
    dsd_app_receive_payload payload{};
    if (action == DSD_SCAN_ROW_EDIT_SET && !receivePayload(kind, enabled, allow, block, names, &payload).isEmpty()) {
        return false;
    }
    if (row.value("active").toBool()) {
        dsd_app_scan_row_edit_payload edit{};
        edit.scanner = row.value("scanner").toInt();
        edit.session = static_cast<uint32_t>(row.value("session").toULongLong());
        edit.row = row.value("row").toInt();
        edit.mode = row.value("mode").toInt();
        edit.field = receiveField(kind);
        edit.action = action;
        edit.receive = payload;
        const auto target = row.value("target").toString().toUtf8();
        if (target.contains('\0') || target.size() >= static_cast<qsizetype>(sizeof edit.target_id)) {
            return false;
        }
        DSD_MEMCPY(edit.target_id, target.constData(), static_cast<size_t>(target.size()));
        return accepted(dsd_app_command_scan_row_edit(&edit));
    }
    return action == DSD_SCAN_ROW_EDIT_SET
           && accepted(dsd_app_command_submit(DSD_APP_CMD_RECEIVE_SET, &payload, sizeof payload));
}

QVariantMap
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::scanRowContext() const {
    const dsd_opts* opts = dsd_app_get_latest_opts_snapshot();
    dsd_app_scan_row_view view{};
    (void)dsd_app_scan_row_view_get(opts, dsd_app_get_latest_snapshot(), &view);
    /* The tone policy below comes from the options snapshot: only one taken under this row's scope is the row's. */
    if (!view.active || !view.opts_match) {
        return {{"active", false}};
    }
    /* The tone policy the row runs now, its own or the configured one it follows: what a "this channel" tone editor
       opens on. */
    char list[DSD_APP_TONE_FILTER_LIST_SIZE] = "";
    (void)dsd_tone_set_format(&opts->analog_tone_set, list, sizeof list);
    return {{"active", true},
            {"scanner", view.scanner},
            {"session", static_cast<qulonglong>(view.session)},
            {"row", view.row},
            {"mode", static_cast<int>(view.mode)},
            {"target", QString::fromUtf8(view.target_id)},
            {"label", QString::fromUtf8(view.label)},
            {"editable", static_cast<int>(view.editable)},
            {"key", QStringLiteral("%1:%2:%3").arg(view.scanner).arg(view.session).arg(view.row)},
            {"toneMode", opts->analog_tone_filter},
            {"receive", receivePolicyMap(opts->receive)},
            {"toneList", QString::fromUtf8(list)}};
}

bool
// cppcheck-suppress functionStatic -- Q_INVOKABLE members cannot be static (Qt meta-object)
CommandBridge::editScanRow(const QVariantMap& context, int field, int action, const QVariantMap& value) const {
    if (!context.value("active").toBool()) {
        return false;
    }
    dsd_app_scan_row_edit_payload payload = {};
    payload.session = static_cast<uint32_t>(context.value("session").toULongLong());
    payload.scanner = context.value("scanner").toInt();
    payload.row = context.value("row").toInt();
    payload.mode = context.value("mode").toInt();
    payload.field = field;
    payload.action = action;
    payload.squelch_db = value.value("squelchDb").toInt();
    payload.squelch_mode = value.value("squelchMode", static_cast<int>(DSD_SQUELCH_MODE_LEVEL)).toInt();
    payload.squelch_margin_db = value.value("squelchMarginDb").toInt();
    payload.width_hz = value.value("widthHz").toInt();
    payload.tone_mode = value.value("toneMode").toInt();
    payload.gain_db = value.value("gainDb").toInt();
    const QByteArray target = context.value("target").toString().toUtf8();
    const QByteArray list = value.value("toneList").toString().toUtf8();
    /* Text that would reach the decoder cut short, or not fit, is refused here. */
    if (target.contains('\0') || list.contains('\0') || static_cast<size_t>(target.size()) >= sizeof(payload.target_id)
        || static_cast<size_t>(list.size()) >= sizeof(payload.tone_list)) {
        return false;
    }
    std::memcpy(payload.target_id, target.constData(), static_cast<size_t>(target.size()));
    std::memcpy(payload.tone_list, list.constData(), static_cast<size_t>(list.size()));
    return accepted(dsd_app_command_scan_row_edit(&payload));
}

QVariantMap
CommandBridge::decryptionContext(const QString& targetId, const QString& keyEpoch) const {
    return {{"session", QString::number(dsd_app_command_session_generation())},
            {"tuning", QString::number(dsd_trunk_tuning_generation())},
            {"target", targetId},
            {"keyEpoch", keyEpoch}};
}

QString
CommandBridge::submitDecryption(const QVariantMap& fields, int scope, const QVariantMap& context) {
    const quint64 session = context.value("session").toString().toULongLong();
    if (m_pendingKeyRequest && m_pendingKeySession != dsd_app_command_session_generation()) {
        m_pendingKeyRequest = 0;
    }
    if (m_pendingKeyRequest || !session) {
        return {};
    }
    static std::atomic<quint64> nextRequest{1};
    dsd_app_decryption_payload payload = {};
    payload.request_id = nextRequest.fetch_add(1);
    if (!payload.request_id) {
        payload.request_id = nextRequest.fetch_add(1);
    }
    payload.session_generation = session;
    payload.tune_generation = context.value("tuning").toString().toULongLong();
    payload.key_epoch = context.value("keyEpoch").toString().toULongLong();
    payload.scope = scope;
    payload.fields = fields.value("fields").toUInt();
    payload.source = fields.value("source").toInt();
    payload.force = fields.value("force").toInt();
    const QStringList types{"basic", "hex", "rc4", "scrambler", "m17Scrambler", "m17Aes"};
    payload.key_type = types.indexOf(fields.value("type").toString());
    const auto copy = [](char* to, size_t capacity, const QString& from) {
        auto bytes = from.toUtf8();
        const bool valid = !bytes.contains('\0') && static_cast<size_t>(bytes.size()) < capacity;
        if (valid) {
            std::memcpy(to, bytes.constData(), static_cast<size_t>(bytes.size()));
        }
        DSD_SECURE_ZERO(bytes.data(), static_cast<size_t>(bytes.size()));
        return valid;
    };
    const bool valid = copy(payload.target_id, sizeof(payload.target_id), context.value("target").toString())
                       && copy(payload.profile_ref, sizeof(payload.profile_ref), fields.value("profile").toString())
                       && copy(payload.keys_hex, sizeof(payload.keys_hex), fields.value("hex").toString())
                       && copy(payload.keys_dec, sizeof(payload.keys_dec), fields.value("dec").toString())
                       && copy(payload.map_file, sizeof(payload.map_file), fields.value("map").toString())
                       && copy(payload.value, sizeof(payload.value), fields.value("value").toString());
    const quint64 id = payload.request_id;
    const bool submitted = valid && dsd_app_command_submit(DSD_APP_CMD_DECRYPTION_APPLY, &payload, sizeof(payload)) > 0;
    DSD_SECURE_ZERO(&payload, sizeof(payload));
    if (!submitted) {
        return {};
    }
    m_pendingKeyRequest = id;
    m_pendingKeySession = session;
    return QString::number(id);
}

QString
CommandBridge::applyDecryptionDraft(const QString& type, const QString& value, bool forceChanged, int force,
                                    const QVariantMap& context) {
    if (!type.isEmpty() && !session_args_key_valid(type, value)) {
        return {};
    }
    const uint32_t fields = (type.isEmpty() ? 0U : static_cast<uint32_t>(DSD_APP_DECRYPTION_MATERIAL))
                            | (forceChanged ? static_cast<uint32_t>(DSD_APP_DECRYPTION_FORCE) : 0U);
    if (!fields) {
        return {};
    }
    const QString normalized = session_args_key_value_normalize(type, value);
    return submitDecryption({{"fields", fields},
                             {"source", DSD_APP_KEY_SOURCE_DIRECT_OVERLAY},
                             {"type", type},
                             {"value", normalized},
                             {"force", force}},
                            DSD_APP_KEY_SCOPE_DEFAULTS, context);
}

QVariantMap
CommandBridge::applyDecryptionProfile(const QString& uid, int scope, const QVariantMap& context) {
    const auto refused = [](const QString& error) { return QVariantMap{{"requestId", QString()}, {"error", error}}; };
    if (!m_profiles) {
        return refused({});
    }
    QString error;
    dsd_library::LiveProfile live;
    SharedStart shared;
    shared.useNamed(
        dsd_library::Store::Profiles, uid, [this](const QString& id) { return m_profiles->startRecord(id); }, uid);
    const StartRefusal refusal = shared.look();
    if (!refusal.text.isEmpty()) {
        return refused(refusal.changed ? tr("The profile was changed meanwhile. Apply it again.")
                                       : tr("Your lists could not be read just now. Try again."));
    }
    const auto config = m_profiles->configuration(uid, &error, &live);
    if (!error.isEmpty() || config.isEmpty()) {
        return refused(error);
    }
    if (live.vendor) {
        return refused(tr("Vendor keystream profiles require Stop and a new standalone session."));
    }
    const QString request =
        submitDecryption({{"fields", DSD_APP_DECRYPTION_MATERIAL | DSD_APP_DECRYPTION_MAP
                                         | (live.force.valid ? static_cast<uint32_t>(DSD_APP_DECRYPTION_FORCE) : 0U)},
                          {"source", live.source},
                          {"type", config.value("encKeyType")},
                          {"value", config.value("encKeyValue")},
                          {"force", live.force.valid ? live.force.value : -1},
                          {"hex", config.value("keysHexCsvPath")},
                          {"dec", config.value("keysDecCsvPath")},
                          {"map", config.value("dmrTgKeyCsvPath")},
                          {"profile", config.value("decryptionProfileRef")}},
                         scope, context);
    if (!request.isEmpty()) {
        m_profiles->retainForSession(uid);
    }
    return {{"requestId", request}, {"error", QString()}};
}

QString
CommandBridge::applyDmrKeyMap(const QString& path, int scope, const QVariantMap& context) {
    return submitDecryption({{"fields", DSD_APP_DECRYPTION_MAP}, {"map", path}}, scope, context);
}

void
CommandBridge::clearSessionInputs() {
    m_selectionFiles.clear();
}

/* One row per item: table_index,kind,start,end,pattern. A listed row (index >= 0) is named by its token, so a range
 * starting at 0 and a pattern row are rows like any; a heard-only item is one non-zero exact ID. */
static bool
write_talkgroup_selection(QTemporaryFile* file, const QVariantList& rows) {
    for (const auto& value : rows) {
        const auto row = value.toMap();
        bool firstOk = false, lastOk = false, indexOk = false;
        const auto first = row.value("first").toUInt(&firstOk);
        const auto last = row.value("last").toUInt(&lastOk);
        const auto index = row.value("index").toInt(&indexOk);
        TalkgroupRowToken token;
        if (!firstOk || !lastOk || !indexOk
            || !makeTalkgroupRowToken(first, last, index, row.value("pattern").toString(), &token)
            || (index < 0 && (!first || first != last))) {
            return false;
        }
        const QByteArray line = QByteArray::number(index) + ',' + QByteArray::number(token.kind) + ','
                                + QByteArray::number(first) + ',' + QByteArray::number(last) + ',' + token.pattern
                                + '\n';
        if (file->write(line) != line.size()) {
            return false;
        }
    }
    return true;
}

bool
CommandBridge::setTalkgroupSelection(bool listening, const QString& context, unsigned int generation,
                                     const QVariantList& rows) {
    if (rows.isEmpty() || static_cast<quint64>(rows.size()) > UINT32_MAX) {
        return false;
    }
    const QString directory = json_store_path(QStringLiteral("pending-selections"));
    if (!QDir().mkpath(directory)) {
        return false;
    }
    auto file = QSharedPointer<QTemporaryFile>::create(directory + QStringLiteral("/tg-XXXXXX.csv"));
    if (!file->open() || !file->setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        return false;
    }
    if (!write_talkgroup_selection(file.data(), rows)) {
        return false;
    }
    if (!file->flush()) {
        return false;
    }
    dsd_app_tg_selection_payload payload = {};
    bool contextOk = false;
    payload.policy_context = context.toULongLong(&contextOk);
    payload.policy_generation = generation;
    payload.count = static_cast<uint32_t>(rows.size());
    payload.listening = listening ? 1 : 0;
    const auto path = file->fileName().toUtf8();
    if (!contextOk || static_cast<size_t>(path.size()) >= sizeof(payload.selection_path)) {
        return false;
    }
    std::memcpy(payload.selection_path, path.constData(), static_cast<size_t>(path.size()));
    file->close();
    if (dsd_app_command_submit(DSD_APP_CMD_TG_SELECTION_SET, &payload, sizeof(payload)) <= 0) {
        return false;
    }
    m_selectionFiles.append(file);
    return true;
}

/* Discussion #900 F3: the Channels sheet's edits. */
namespace {

/* The most requests waiting for an answer: every queued one gets one, so only a lost answer leaves one waiting. */
constexpr qsizetype kDmrChannelRequestsMax = 64;

bool
dmr_channel_args_valid(int lpcn, int op, qint64 hz, int expectedOrigin) {
    const bool lpcnOk = lpcn >= 1 && lpcn <= DSD_UI_DMR_T3_ROWS - 2;
    const bool opOk = op == DSD_UI_DMR_T3_OP_SET || op == DSD_UI_DMR_T3_OP_HIDE || op == DSD_UI_DMR_T3_OP_RESTORE;
    const bool hzOk = op != DSD_UI_DMR_T3_OP_SET || (hz >= DSD_UI_DMR_T3_MIN_HZ && hz <= DSD_UI_DMR_T3_MAX_HZ);
    return lpcnOk && opOk && hzOk && expectedOrigin >= 0 && expectedOrigin <= 255;
}

} // namespace

QString
CommandBridge::dmrChannelResultKey(int code) {
    switch (code) {
        case DSD_APP_DMR_CHANNEL_SET_OK: return QStringLiteral("ok");
        case DSD_APP_DMR_CHANNEL_SET_STALE: return QStringLiteral("stale");
        case DSD_APP_DMR_CHANNEL_SET_TRUNK_SCAN: return QStringLiteral("trunk-scan");
        case DSD_APP_DMR_CHANNEL_SET_INVALID: return QStringLiteral("invalid");
        case DSD_APP_DMR_CHANNEL_SET_FULL: return QStringLiteral("full");
        case DSD_APP_DMR_CHANNEL_SET_SEARCH: return QStringLiteral("search");
        case DSD_APP_DMR_CHANNEL_SET_DROPPED: return QStringLiteral("dropped");
        case DSD_APP_DMR_CHANNEL_SET_OTHER_SYSTEM: return QStringLiteral("other-system");
        case DSD_APP_DMR_CHANNEL_SET_NO_DMR: return QStringLiteral("no-dmr");
        case DSD_APP_DMR_CHANNEL_SET_UNAVAILABLE: return QStringLiteral("unavailable");
        default: return QStringLiteral("unknown");
    }
}

void
CommandBridge::setSavedSystems(SavedSystemsModel* systems) {
    m_savedSystems = systems;
}

bool
CommandBridge::setDmrChannel(int lpcn, int op, qint64 hz, qint64 expectedHz, int expectedOrigin, quint32 generation,
                             const QString& systemUid, const QString& session) {
    if (!dmr_channel_args_valid(lpcn, op, hz, expectedOrigin)) {
        return false;
    }
    dsd_app_dmr_channel_set_payload payload = {};
    if (session.isEmpty()) {
        payload.session_seq = dsd_app_command_session_generation();
    } else {
        bool sessionOk = false;
        payload.session_seq = session.toULongLong(&sessionOk);
        if (!sessionOk) {
            return false;
        }
    }
    payload.request = dsd_app_dmr_channel_request_next();
    payload.generation = generation;
    payload.hz = op == DSD_UI_DMR_T3_OP_SET ? hz : 0;
    payload.expected_hz = expectedHz;
    payload.lpcn = static_cast<uint16_t>(lpcn);
    payload.op = static_cast<uint8_t>(op);
    payload.expected_origin = static_cast<uint8_t>(expectedOrigin);
    if (dsd_app_command_dmr_channel_set(&payload) != DSD_APP_COMMAND_SUBMIT_QUEUED) {
        return false;
    }
    if (m_dmrChannelRequests.size() >= kDmrChannelRequestsMax) {
        m_dmrChannelRequests.removeFirst();
    }
    m_dmrChannelRequests.append(
        {payload.request, lpcn, op, payload.hz, systemUid,
         m_savedSystems ? QVariant::fromValue(m_savedSystems->sharedRecord(systemUid)) : QVariant()});
    m_lastDmrChannelRequest = payload.request;
    Q_EMIT lastDmrChannelRequestChanged();
    return true;
}

QVariantMap
CommandBridge::saveDmrChannelEdit(const QString& systemUid, int lpcn, int op, qint64 hz, const QVariant& opened) {
    return keepDmrChannelEdit({0, lpcn, op, hz, systemUid, opened});
}

QVariantMap
CommandBridge::keepDmrChannelEdit(const DmrChannelRequest& q) {
    bool saved = false;
    QVariantMap shared;
    QString saveError;
    if (q.systemUid.isEmpty()) {
        saveError = QStringLiteral("no-system");
    } else if (m_savedSystems) {
        const auto asked = q.opened.value<OpenedRecord>();
        const QVariantMap kept = m_savedSystems->applyDmrChannelEdit(q.systemUid, q.lpcn, q.op,
                                                                     q.op == DSD_UI_DMR_T3_OP_SET ? q.hz : 0, asked);
        saved = kept.value(QStringLiteral("ok")).toBool();
        if (saved) {
            // What waits for its answer still begins with the system as this edit left it.
            for (DmrChannelRequest& waiting : m_dmrChannelRequests) {
                if (waiting.systemUid == q.systemUid) {
                    waiting.opened = QVariant::fromValue(m_savedSystems->sharedRecord(q.systemUid));
                }
            }
        }
        saveError = kept.value(QStringLiteral("error")).toString();
        const QVariantMap said = m_savedSystems->lastSave();
        if (!said.isEmpty()) {
            const OpenedRecord present = m_savedSystems->sharedRecord(q.systemUid);
            const OpenedRecord opened = saved || !asked ? present : asked;
            shared = {{QStringLiteral("saveText"), said.value(QStringLiteral("text")).toString()},
                      {QStringLiteral("opened"), QVariant::fromValue(opened)}};
            // A row that stays while the lists cannot be read is not what is there now.
            if (present && !m_savedSystems->isUnreadable()
                && said.value(QStringLiteral("reason")) == QLatin1String("clash")) {
                shared.insert(QStringLiteral("present"), QVariant::fromValue(present));
            }
        }
    } else {
        saveError = QStringLiteral("no-store");
    }
    shared.insert(QStringLiteral("saved"), saved);
    shared.insert(QStringLiteral("saveError"), saveError);
    return shared;
}

QVariantMap
CommandBridge::dmrChannelAnswer(const dsd_app_dmr_channel_set_result& r, const DmrChannelRequest& q) {
    QVariantMap answer{{QStringLiteral("saved"), false}, {QStringLiteral("saveError"), QString()}};
    if (r.code == DSD_APP_DMR_CHANNEL_SET_OK && !q.systemUid.isEmpty()) {
        answer = keepDmrChannelEdit(q);
    }
    answer.insert({{QStringLiteral("request"), QVariant::fromValue<quint32>(r.request)},
                   {QStringLiteral("lpcn"), q.lpcn},
                   {QStringLiteral("op"), q.op},
                   {QStringLiteral("hz"), QVariant::fromValue<qint64>(q.hz)},
                   {QStringLiteral("code"), r.code},
                   {QStringLiteral("result"), dmrChannelResultKey(r.code)},
                   {QStringLiteral("revision"), QVariant::fromValue<quint32>(r.revision)},
                   {QStringLiteral("session"), QString::number(r.session_seq)},
                   {QStringLiteral("sequence"), QString::number(r.sequence)},
                   {QStringLiteral("systemUid"), q.systemUid}});
    return answer;
}

void
CommandBridge::pollDmrChannelResults() {
    constexpr int cap = 16;
    dsd_app_dmr_channel_set_result results[cap];
    int n = 0;
    do {
        n = dsd_app_dmr_channel_set_results_since(m_dmrChannelCursor, results, cap);
        for (int i = 0; i < n; ++i) {
            const dsd_app_dmr_channel_set_result& r = results[i];
            m_dmrChannelCursor = qMax(m_dmrChannelCursor, r.sequence);
            const auto mine = std::find_if(m_dmrChannelRequests.begin(), m_dmrChannelRequests.end(),
                                           [&r](const DmrChannelRequest& q) { return q.request == r.request; });
            if (mine == m_dmrChannelRequests.end()) {
                continue;
            }
            const DmrChannelRequest request = std::move(*mine);
            m_dmrChannelRequests.erase(mine);
            m_dmrChannelResult = dmrChannelAnswer(r, request);
            Q_EMIT dmrChannelResultChanged();
            Q_EMIT dmrChannelResultReceived(m_dmrChannelResult);
        }
    } while (n == cap);
}

} // namespace dsd_qt
