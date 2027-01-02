// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QStandardPaths>
#include <QStringList>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/app_control/signal_search_rows.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/signal_search.h>
#include <iterator>
#include <memory>
#include <stddef.h>
#include <utility>
#include <vector>
#include "app_prefs.h"
#include "decoder_host.h"
#include "document_save_transport.h"
#include "json_store.h"
#include "known_frequency_index.h"
#include "metrics_model.h"
#include "pending_export.h"
#include "session_args.h"
#include "signal_search_export.h"
#include "signal_search_model.h"
#include "store_notices.h"
#include "teardown_trace.h"

class QIODevice;

namespace dsd_qt {
static QVariantMap
airspyMap(const dsd_airspy_config& a) {
    return {{QStringLiteral("serial"), QString::fromLatin1(a.serial)},
            {QStringLiteral("sample_rate"), a.sample_rate},
            {QStringLiteral("gain_mode"), QString::fromLatin1(a.gain_mode == 2   ? "manual"
                                                              : a.gain_mode == 1 ? "linearity"
                                                                                 : "sensitivity")},
            {QStringLiteral("sensitivity_gain"), a.sensitivity_gain},
            {QStringLiteral("linearity_gain"), a.linearity_gain},
            {QStringLiteral("lna_gain"), a.lna_gain},
            {QStringLiteral("mixer_gain"), a.mixer_gain},
            {QStringLiteral("vga_gain"), a.vga_gain},
            {QStringLiteral("lna_agc"), a.lna_agc},
            {QStringLiteral("mixer_agc"), a.mixer_agc},
            {QStringLiteral("bias_tee"), a.bias_tee}};
}

static QVariantMap
rangeMap(const dsd_signal_search_range& r) {
    return {{QStringLiteral("name"), QString::fromUtf8(r.name)},
            {QStringLiteral("startMHz"), QString::number(r.start_hz / 1e6, 'f', 6)},
            {QStringLiteral("endMHz"), QString::number(r.end_hz / 1e6, 'f', 6)},
            {QStringLiteral("stepNum"), r.step_num},
            {QStringLiteral("stepDen"), r.step_den},
            {QStringLiteral("bandwidth"), r.bandwidth_hz},
            {QStringLiteral("enabled"), r.enabled != 0},
            {QStringLiteral("am"), r.am != 0},
            {QStringLiteral("digital"), r.digital},
            {QStringLiteral("gainSet"), r.gain_set != 0},
            {QStringLiteral("gainAuto"), r.gain_auto != 0},
            {QStringLiteral("gain"), r.gain_tenth_db / 10.0},
            {QStringLiteral("sensitivity"), r.sensitivity_db},
            {QStringLiteral("minimumSet"), r.minimum_set != 0},
            {QStringLiteral("minimum"), r.minimum_dbfs},
            {QStringLiteral("squelchMode"), r.squelch_mode},
            {QStringLiteral("squelchMargin"), r.squelch_margin_db},
            {QStringLiteral("squelchLevel"), r.squelch_dbfs},
            {QStringLiteral("probe"), r.probe_ms / 1000},
            {QStringLiteral("visit"), r.max_visit_ms / 1000},
            {QStringLiteral("airspyGainSet"), r.airspy_gain_set != 0},
            {QStringLiteral("airspy"), airspyMap(r.airspy)}};
}

static bool
parseRangeNumbers(const QVariantMap& m, dsd_signal_search_range* r) {
    auto integer = [&](const char* key, int* value) -> bool {
        bool ok = false;
        double v = m.value(QString::fromLatin1(key)).toDouble(&ok);
        if (!ok || !std::isfinite(v) || v < INT32_MIN || v > INT32_MAX || std::abs(v - std::round(v)) > 1e-8) {
            return false;
        }
        *value = (int)v;
        return true;
    };
    int num = 0, den = 0, bw = 0, probe = 0, visit = 0;

    const struct {
        const char* key;
        int* value;
    } fields[] = {{"stepNum", &num},
                  {"stepDen", &den},
                  {"bandwidth", &bw},
                  {"digital", &r->digital},
                  {"sensitivity", &r->sensitivity_db},
                  {"minimum", &r->minimum_dbfs},
                  {"squelchMode", &r->squelch_mode},
                  {"squelchMargin", &r->squelch_margin_db},
                  {"squelchLevel", &r->squelch_dbfs},
                  {"probe", &probe},
                  {"visit", &visit}};

    if (!std::all_of(std::begin(fields), std::end(fields),
                     [&](const auto& field) { return integer(field.key, field.value); })) {
        return false;
    }
    if (num <= 0 || den <= 0 || bw <= 0 || probe < 2 || probe > 10 || visit < 0 || visit > 600) {
        return false;
    }
    r->step_num = (uint32_t)num;
    r->step_den = (uint32_t)den;
    r->bandwidth_hz = (uint32_t)bw;
    r->probe_ms = probe * 1000;
    r->max_visit_ms = visit * 1000;
    return true;
}

static bool
parseRangeFrequencies(const QVariantMap& m, dsd_signal_search_range* r) {
    for (const auto& key : {QStringLiteral("startMHz"), QStringLiteral("endMHz")}) {
        bool ok = false;
        double f = m.value(key).toDouble(&ok) * 1e6;
        if (!ok || !std::isfinite(f) || f < 1 || f > UINT32_MAX) {
            return false;
        }
        if (key == QStringLiteral("startMHz")) {
            r->start_hz = (uint32_t)std::llround(f);
        } else {
            r->end_hz = (uint32_t)std::llround(f);
        }
    }
    return true;
}

static QString
parseRange(const QVariantMap& m, dsd_signal_search_range* r) {
    dsd_signal_search_range_default(r);
    QByteArray name = m.value(QStringLiteral("name")).toString().trimmed().toUtf8();
    if (name.isEmpty() || name.size() >= 64 || name.contains('\n') || name.contains('\r')) {
        return QObject::tr("Use a range name of 1 to 63 UTF-8 bytes.");
    }
    DSD_SNPRINTF(r->name, sizeof(r->name), "%s", name.constData());
    if (!parseRangeFrequencies(m, r)) {
        return QObject::tr("Enter a valid start and end frequency in MHz.");
    }
    if (!parseRangeNumbers(m, r)) {
        return QObject::tr("Check the numeric range settings.");
    }
    r->enabled = m.value(QStringLiteral("enabled")).toBool();
    r->am = m.value(QStringLiteral("am")).toBool();
    r->gain_set = m.value(QStringLiteral("gainSet")).toBool();
    r->gain_auto = m.value(QStringLiteral("gainAuto")).toBool();
    bool ok = false;
    double gain = m.value(QStringLiteral("gain")).toDouble(&ok) * 10;
    if (!ok || !std::isfinite(gain) || gain < -100 || gain > 1000) {
        return QObject::tr("Enter a valid gain.");
    }
    r->gain_tenth_db = (int)std::llround(gain);
    r->minimum_set = m.value(QStringLiteral("minimumSet")).toBool();
    r->airspy_gain_set = m.value(QStringLiteral("airspyGainSet")).toBool();
    const auto airspy = m.value(QStringLiteral("airspy")).toMap();
    for (auto it = airspy.cbegin(); it != airspy.cend(); ++it) {
        if (dsd_airspy_config_set(&r->airspy, (QStringLiteral("airspy_") + it.key()).toLatin1().constData(),
                                  it.value().toString().toLatin1().constData())) {
            return QObject::tr("Check the Airspy gain settings.");
        }
    }
    char error[192];
    return dsd_signal_search_validate(r, error, sizeof(error)) ? QString::fromUtf8(error) : QString();
}

/* A range saved when a dynamic squelch took 0 to 2 dB ran with the 3 dB the receiver clamps those margins to: it
   loads with that margin rather than failing validation and being dropped. */
static QVariantMap
storedRange(QVariantMap m) {
    /* Only the whole numbers parseRangeNumbers() takes: a fraction or an out-of-range value is not rounded into one. */
    auto whole = [&](const QString& key, double* value) {
        bool ok = false;
        *value = m.value(key).toDouble(&ok);
        return ok && std::isfinite(*value) && std::abs(*value - std::round(*value)) <= 1e-8;
    };
    double mode = 0, margin = 0;
    const bool dynamic = whole(QStringLiteral("squelchMode"), &mode) && mode > -0.5 && mode < 2.5
                         && dsd_squelch_mode_is_dynamic((int)std::round(mode));
    if (dynamic && whole(QStringLiteral("squelchMargin"), &margin) && margin > -0.5
        && margin < DSD_SQUELCH_MARGIN_MIN_DB) {
        m[QStringLiteral("squelchMargin")] = (int)DSD_SQUELCH_MARGIN_MIN_DB;
    }
    return m;
}

bool
SignalSearchModel::storedRangeRow(const QVariantMap& stored, QVariantMap* range) {
    dsd_signal_search_range r;
    if (!parseRange(storedRange(stored), &r).isEmpty()) {
        return false;
    }
    *range = rangeMap(r);
    return true;
}

static constexpr const char kRangesSetting[] = "search/ranges";

/* The ranges of @p stored that can be read, and in @p at where each is. */
static QVariantList
shownRanges(const QJsonArray& stored, QList<qsizetype>* at) {
    QVariantList out;
    for (qsizetype i = 0; i < stored.size(); ++i) {
        QVariantMap range;
        if (SignalSearchModel::storedRangeRow(stored.at(i).toObject().toVariantMap(), &range)) {
            out.append(range);
            if (at != nullptr) {
                at->append(i);
            }
        }
    }
    return out;
}

SignalSearchModel::SignalSearchModel(DecoderHost* host, KnownFrequencyIndex* index, QObject* parent)
    : QObject(parent), m_host(host), m_index(index) {
    if (m_shared.used()) {
        showShared(true);
        m_shared.whenRead(this, [this](const QStringList& changed) {
            if (changed.contains(QLatin1String(kRangesSetting))) {
                showShared(true);
                Q_EMIT rangesChanged();
            }
        });
    } else {
        m_ranges = shownRanges(json_store_load_array(QStringLiteral("signal-search-ranges.json")), nullptr);
        if (m_ranges.isEmpty()) {
            m_ranges.append(defaultRange());
        }
    }
    // The version 1 journal's name: the store writes signal-search-history.v2 beside it, migrating from it once, and
    // keeps the avoid list (backed up as kAvoidsFileName) at signal-search-history.v1.avoids.json.
    QString path = json_store_path(QStringLiteral("signal-search-history.v1"));
    QDir().mkpath(QFileInfo(path).absolutePath());
    dsd_app_signal_search_store_open(path.toUtf8().constData());
    m_timer.setInterval(250);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (armSessionUp() && m_host->sessionState() == DecoderHost::Running) {
            submitArm();
        }
        refresh();
    });
    if (m_index) {
        connect(m_index, &KnownFrequencyIndex::changed, this, [this] {
            m_revision = UINT64_MAX;
            m_historyRevision = UINT64_MAX;
            refresh();
        });
    }
    /* The model lives as long as the QML engine, so its writer never goes before the app's teardown: a writer destroyed
       with a save running aborts its transport, which on Android stops every document copy in the process. */
    m_export = std::make_unique<PendingExport>(
        m_host ? m_host->saveTransport() : std::make_shared<DocumentSaveTransport>(),
        QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/signal-search-export"), this,
        [this](int token, bool ok) { Q_EMIT exportFinished(token, ok); });
    if (m_host) {
        connect(m_host, &DecoderHost::sessionStateChanged, this, &SignalSearchModel::followSession);
        /* Admission is open by then. The host can report it ahead of the phase it arrives with, while Starting. */
        connect(m_host, &DecoderHost::sessionInitialized, this, [this] {
            if (armSessionUp()) {
                submitArm();
            }
        });
    }
    m_timer.start();
    refresh();
}

/* An arm waits for one decoder session: the one up when it was made (a paused search's Resume), or else the next one
   to come up, since Signal search arms before it asks for the start, and a USB grant can hold that start while the host
   stays Idle. That session's end ends the arm, whether or not the start went in; it never carries into another. */
void
SignalSearchModel::followSession() {
    const DecoderHost::SessionState state = m_host->sessionState();
    if (state == DecoderHost::Starting || state == DecoderHost::Running) {
        m_armSessionSeen = m_armed;
        if (state == DecoderHost::Running) {
            submitArm();
        }
    } else if (state != DecoderHost::Idle || m_armSessionSeen) {
        disarm(); // Stopping or Failed, or Idle after the session came up
    }
}

bool
SignalSearchModel::armSessionUp() const {
    if (!m_armed || !m_armSessionSeen || m_host == nullptr) {
        return false;
    }
    const DecoderHost::SessionState state = m_host->sessionState();
    return state == DecoderHost::Starting || state == DecoderHost::Running;
}

/* Running does not mean the decoder takes commands yet. The Android engine thread reports Running a moment before its
   dsd_app_frontend_runtime_start() opens command admission (and a session winding down closes admission before Running
   drops), so a submission can be refused. A refused one queues nothing: the arm stays for the next chance, the host's
   initialization signal (which follows the admission edge) or a status tick while Running. An accepted one ends the
   arm, so the search is started once. */
void
SignalSearchModel::submitArm() {
    if (m_armed && dsd_app_signal_search_start(&m_pending) >= 0) {
        disarm();
    }
}

void
SignalSearchModel::disarm() {
    m_armed = false;
    m_armSessionSeen = false;
}

/* The foreground service can outlive the entire QML engine on Android. Its native
   journal worker stays alive until process shutdown; a replacement model reattaches. */
SignalSearchModel::~SignalSearchModel() {
    const TeardownStage stage("~SignalSearchModel");
    /* Here, inside the timed stage: a save still running is aborted and waited for (DocumentExportWriter). */
    m_export.reset();
    dsd_app_signal_search_store_flush();
}

QVariantMap
// cppcheck-suppress functionStatic -- Q_INVOKABLE entry point on the QML context object.
SignalSearchModel::defaultRange() const {
    dsd_signal_search_range r;
    dsd_signal_search_range_default(&r);
    return rangeMap(r);
}

bool
SignalSearchModel::persistRanges(const QVariantList& list) {
    const QVariantMap refusal = own_lists_refusal();
    if (!refusal.isEmpty()) {
        rangesDone(refusal.value(QStringLiteral("text")).toString());
        return false;
    }
    QJsonArray array;
    for (const auto& r : list) {
        array.append(QJsonObject::fromVariantMap(r.toMap()));
    }
    if (!json_store_save_array(QStringLiteral("signal-search-ranges.json"), array)) {
        rangesDone(tr("Ranges could not be saved. Check available storage and try again."));
        return false;
    }
    m_ranges = list;
    Q_EMIT rangesChanged();
    rangesDone(QString());
    return true;
}

void
SignalSearchModel::rangesDone(const QString& failure) {
    // A retry that saved ends only its own failure.
    const bool tell = !failure.isEmpty() || (!m_rangesError.isEmpty() && m_error == m_rangesError);
    m_rangesError = failure;
    if (tell) {
        m_error = failure;
        Q_EMIT changed();
    }
}

void
SignalSearchModel::showShared(bool suggest) {
    m_stored = m_shared.value(QLatin1String(kRangesSetting), QVariant()).toJsonArray();
    m_storedAt.clear();
    m_ranges = shownRanges(m_stored, &m_storedAt);
    if (m_ranges.isEmpty() && suggest) {
        m_ranges.append(defaultRange());
    }
}

/* Saves @p next in the place of the library's ranges, for the form @p form if there is one. Refused, the page has what is
   stored now. */
bool
SignalSearchModel::shareRanges(const QJsonArray& next, const OpenedRecord& form) {
    QStringList others;
    return rangesShared(m_shared.save({{QLatin1String(kRangesSetting), next}}, &others, form));
}

/* Finds out what became of an open save, and shows the ranges that are stored then. False while that cannot be told. */
bool
SignalSearchModel::settled() {
    if (!m_shared.isOpen()) {
        return true;
    }
    const QVariantMap busy = m_shared.settle();
    return busy.isEmpty() || rangesShared(busy);
}

QVariant
// cppcheck-suppress functionStatic -- Q_INVOKABLE entry point on the QML context object.
SignalSearchModel::openForm() const {
    return QVariant::fromValue(std::make_shared<RangeForm>());
}

/* Shows what a save came to, and says why it was refused. */
bool
SignalSearchModel::rangesShared(const QVariantMap& answer) {
    const bool saved = answer.value(QStringLiteral("ok")).toBool();
    showShared(!saved);
    Q_EMIT rangesChanged();
    const QString text = answer.value(QStringLiteral("text")).toString();
    if (!saved) {
        LOG_WARN("The setting %s: %s\n", kRangesSetting, qUtf8Printable(text));
    }
    rangesDone(saved ? QString() : text);
    return saved;
}

/* Whether @p range is among the stored ranges, and was not so in @p before: of a list that another program changed as well
   that tells that the save with it arrived. */
bool
SignalSearchModel::isNew(const QVariantMap& range, const dsd_library::Row& before) const {
    return m_ranges.contains(QVariant(range))
           && !shownRanges(settings_object(before).value(QLatin1String(kRangesSetting)).toArray(), nullptr)
                   .contains(QVariant(range));
}

/* Adds @p range, or puts it in the place of the row @p row, which the form showed as @p opened. What @p form saved before
   without an answer is its range when it arrived. */
QString
SignalSearchModel::shareForm(int row, const QVariantMap& range, const QVariantMap& opened, RangeForm* form) {
    if (!settled()) {
        return m_error;
    }
    if (form->base && (opened_row(form->settings) != form->base || isNew(form->range, *form->base))) {
        row = static_cast<int>(m_ranges.indexOf(QVariant(form->range)));
        return shareRange(row, range, form->range, form);
    }
    if (row >= 0) {
        return shareRange(row, range, opened, form);
    }
    if (m_ranges.size() >= DSD_SEARCH_MAX_RANGES) {
        return tr("Up to 16 ranges are supported."); // the other program can have added some since
    }
    QJsonArray next = m_stored;
    next.append(QJsonObject::fromVariantMap(range));
    return shareFormRanges(next, range, form);
}

QString
SignalSearchModel::shareFormRanges(const QJsonArray& next, const QVariantMap& range, RangeForm* form) {
    form->settings = m_shared.open();
    form->base = opened_row(form->settings);
    form->range = range;
    return shareRanges(next, form->settings) ? QString() : m_error;
}

QString
SignalSearchModel::shareRange(int row, const QVariantMap& range, const QVariantMap& opened, RangeForm* form) {
    qsizetype at = row;
    QVariantMap before;
    if (storedRangeRow(opened, &before) && m_ranges.value(at).toMap() != before) {
        at = m_ranges.indexOf(QVariant(before)); // the other program has put them in another order
    }
    if (at < 0 || at >= m_ranges.size()) {
        return tr("Another program changed or removed this range. Close this form and open the range again.");
    }
    QJsonArray next = m_stored;
    if (m_storedAt.isEmpty()) {
        next.append(QJsonObject::fromVariantMap(range));
    } else {
        const qsizetype place = m_storedAt.at(at);
        QJsonObject edited = next.at(place).toObject(); // with what this version does not know
        for (auto it = range.cbegin(); it != range.cend(); ++it) {
            edited.insert(it.key(), QJsonValue::fromVariant(it.value()));
        }
        next[place] = edited;
    }
    return shareFormRanges(next, range, form);
}

QString
SignalSearchModel::saveRange(int row, const QVariantMap& value, const QVariantMap& opened) {
    dsd_signal_search_range r;
    QString validationError = parseRange(value, &r);
    if (!validationError.isEmpty()) {
        return validationError;
    }
    if (m_shared.used() && row >= -1) {
        RangeForm alone;
        const auto form = value.value(QStringLiteral("form")).value<std::shared_ptr<RangeForm>>();
        return shareForm(row, rangeMap(r), opened, form ? form.get() : &alone);
    }
    if (row < 0 && m_ranges.size() >= DSD_SEARCH_MAX_RANGES) {
        return tr("Up to 16 ranges are supported.");
    }
    auto list = m_ranges;
    if (row >= 0 && row < list.size()) {
        list[row] = rangeMap(r);
    } else if (row == -1) {
        list.append(rangeMap(r));
    } else {
        return tr("This range is no longer available.");
    }
    return persistRanges(list) ? QString() : m_error;
}

/* Whether the page's rows are what is stored, for a change that means one of them by its place. When an open save is found
   out about first they can be others: then the page shows them, and the user asks again. */
bool
SignalSearchModel::isStillAt(int row) {
    const QVariantList shown = m_ranges;
    if (!settled()) {
        return false;
    }
    if (m_ranges == shown || (m_ranges.size() == shown.size() && m_ranges.value(row) == shown.value(row))) {
        return true;
    }
    rangesDone(tr("The ranges changed meanwhile. Nothing was changed here."));
    return false;
}

void
SignalSearchModel::removeRange(int row) {
    if (row < 0 || row >= m_ranges.size() || !isStillAt(row)) {
        return;
    }
    if (m_shared.used()) {
        QJsonArray next = m_stored;
        if (!m_storedAt.isEmpty()) {
            next.removeAt(m_storedAt.at(row));
        }
        shareRanges(next);
        return;
    }
    auto list = m_ranges;
    list.removeAt(row);
    persistRanges(list);
}

void
SignalSearchModel::moveRange(int row, int direction) {
    const int to = row + direction;
    if (row < 0 || row >= m_ranges.size() || to < 0 || to >= m_ranges.size() || !isStillAt(row)) {
        return;
    }
    if (m_shared.used()) {
        QJsonArray next = m_stored;
        for (int at = row, step = to < row ? -1 : 1; at != to; at += step) { // one that is not shown keeps its place
            const QJsonValue passed = next.at(m_storedAt.at(at + step));
            next[m_storedAt.at(at + step)] = next.at(m_storedAt.at(at));
            next[m_storedAt.at(at)] = passed;
        }
        shareRanges(next);
        return;
    }
    auto list = m_ranges;
    list.move(row, to);
    persistRanges(list);
}

bool
SignalSearchModel::resumesPaused(const dsd_signal_search_status& live) const {
    return live.phase == DSD_SEARCH_PAUSED && live.owned && m_host != nullptr
           && m_host->sessionState() == DecoderHost::Running;
}

QString
SignalSearchModel::resumeRefusal() const {
    return m_resumeCheck ? m_resumeCheck(m_ranges) : QString();
}

QString
SignalSearchModel::arm() {
    return arm(m_ranges);
}

QString
SignalSearchModel::arm(const QVariantList& given) {
    /* Each attempt replaces the last, and a refused one leaves nothing armed: m_pending is rebuilt as it is checked, so
       an earlier arm left standing would start a half-built configuration when the session comes up. */
    disarm();
    if (given.isEmpty()) {
        return tr("Add a range before searching.");
    }
    m_pending = {};
    /* A Resume restarts the paused search under its own session, so its hits keep numbering on. Only while that search
       still holds the tuner in the running decoder session: m_status can be a status tick old, and a start after a Stop
       that reused the ID would number its hits from 1 again and overwrite that session's history. */
    dsd_signal_search_status live{};
    dsd_app_signal_search_status_get(&live, nullptr, 0);
    const uint64_t newest = std::max(m_session, live.session_id);
    m_pending.session_id = (uint64_t)(dsd_realtime_now_s() * 1000000);
    if (m_pending.session_id <= newest) {
        m_pending.session_id = newest + 1;
    }
    if (resumesPaused(live)) {
        m_pending.session_id = live.session_id;
        // A Resume runs on the session's receiver: ranges edited while paused are checked against it, as Start does.
        const QString refusal = resumeRefusal();
        if (!refusal.isEmpty()) {
            return refusal;
        }
    }
    int enabled = 0;
    for (const auto& v : given) {
        if (m_pending.range_count >= DSD_SEARCH_MAX_RANGES) {
            return tr("Up to 16 ranges are supported.");
        }
        auto& r = m_pending.ranges[m_pending.range_count];
        QString validationError = parseRange(v.toMap(), &r);
        if (!validationError.isEmpty()) {
            return validationError;
        }
        enabled += r.enabled;
        ++m_pending.range_count;
    }
    if (!enabled) {
        return tr("Enable at least one range.");
    }
    /* The engine's own aggregate rules, so a start it would reject is never submitted (the channel total included). */
    char configError[192];
    if (dsd_signal_search_validate_config(&m_pending, configError, sizeof(configError)) != 0) {
        return QString::fromUtf8(configError);
    }
    m_armed = true;
    m_armSessionSeen = m_host != nullptr && m_host->sessionActive();
    m_error.clear();
    if (m_host != nullptr && m_host->sessionState() == DecoderHost::Running) {
        submitArm();
    }
    return {};
}

/* The range value for TETRA identification. The runtime names it DSD_SEARCH_DIGITAL_TETRA and validates it; this is
   the one place the model reads it. */
static constexpr int kDigitalTetra = 10;

int
SignalSearchModel::searchBandwidthKhz() const {
    const bool tetra = std::any_of(m_ranges.cbegin(), m_ranges.cend(), [](const QVariant& value) {
        const QVariantMap range = value.toMap();
        return range.value(QStringLiteral("enabled")).toBool() && !range.value(QStringLiteral("am")).toBool()
               && range.value(QStringLiteral("digital")).toInt() == kDigitalTetra;
    });
    return tetra ? 72 : 48;
}

void
SignalSearchModel::cancelArm() {
    disarm();
}

bool
SignalSearchModel::control(int action, const QString& session, const QString& hit) {
    dsd_signal_search_control c{};
    c.action = action;
    c.session_id = session.toULongLong();
    c.hit_id = hit.toULongLong();
    if (dsd_app_signal_search_control(&c) < 0) {
        m_error = tr("The decoder did not accept this action.");
        Q_EMIT changed();
        return false;
    }
    return true;
}

bool
SignalSearchModel::unavoid(uint32_t frequency) {
    dsd_signal_search_control c{};
    c.action = DSD_SEARCH_ACTION_UNAVOID;
    c.session_id = m_session;
    c.frequency_hz = frequency;
    if (dsd_app_signal_search_control(&c) < 0) {
        m_error = tr("The decoder did not accept this action.");
        Q_EMIT changed();
        return false;
    }
    return true;
}

/* A frequency a control can carry: a whole, positive Hz value. Rounded through long long: long is 32 bits on Windows,
   and a frequency above 2.147 GHz would overflow it. */
static bool
controlFrequency(double frequency, uint32_t* hz) {
    if (!std::isfinite(frequency) || frequency < 1 || frequency > UINT32_MAX) {
        return false;
    }
    *hz = (uint32_t)std::llround(frequency);
    return true;
}

bool
SignalSearchModel::avoidFrequency(const QString& session, double frequency) {
    dsd_signal_search_control c{};
    c.action = DSD_SEARCH_ACTION_AVOID_FREQUENCY;
    c.session_id = session.toULongLong();
    if (!m_owned || c.session_id != m_session || !controlFrequency(frequency, &c.frequency_hz)) {
        return false;
    }
    if (dsd_app_signal_search_control(&c) < 0) {
        m_error = tr("The decoder did not accept this action.");
        Q_EMIT changed();
        return false;
    }
    return true;
}

/* A history row's permanent avoid changes the store alone, on this thread: the store sets the runtime's permanent
   list, which a running search takes at its next tick and leaves a visit to the frequency at once, so no decoder action
   is needed, and none can be lost or refused at the Stop edge (issue #828). */
bool
SignalSearchModel::avoidPermanently(double frequency) {
    uint32_t hz = 0;
    if (!controlFrequency(frequency, &hz)) {
        return false;
    }
    const int saved = dsd_app_signal_search_permanent_avoid(hz);
    const QString refusal = saved == DSD_APP_SEARCH_AVOID_FULL ? tr("The permanent avoid list is full")
                            : saved < 0                        ? tr("This frequency cannot be avoided")
                                                               : QString();
    if (refusal != m_error) {
        m_error = refusal;
        Q_EMIT changed();
    }
    refresh();
    return saved >= 0;
}

/* The store alone, as avoidPermanently(): a running search lifts the frequency at its next tick. */
void
SignalSearchModel::removeAvoid(double frequency) {
    if (std::isfinite(frequency) && frequency > 0 && frequency <= UINT32_MAX) {
        dsd_app_signal_search_avoid_remove((uint32_t)frequency);
        /* The list has room again, so a refusal for being full no longer holds. */
        if (m_error == tr("The permanent avoid list is full")) {
            m_error.clear();
            Q_EMIT changed();
        }
        refresh();
    }
}

bool
SignalSearchModel::removeSessionAvoid(double frequency) {
    if (!m_owned || !std::isfinite(frequency) || frequency <= 0 || frequency > UINT32_MAX) {
        return false;
    }
    return unavoid((uint32_t)frequency);
}

/* The recording journal's `search` key for this detection, from the integers (issue #809). The journal never names a
 * zero id, so neither does this: the live hit with no detection current reads empty, not "0:0". */
static QString
recordingKey(const dsd_signal_search_hit& h) {
    if (h.session_id == 0U || h.hit_id == 0U) {
        return {};
    }
    return QStringLiteral("%1:%2").arg(h.session_id).arg(h.hit_id);
}

/* The width a detection's saved names match at: its bandwidth, or its range's step when that is narrower. */
static double
matchWidth(const dsd_signal_search_hit& h) {
    double width = h.bandwidth_hz;
    if (h.step_num && h.step_den) {
        width = std::min(width, (double)h.step_num / h.step_den);
    }
    return width;
}

QVariantList
SignalSearchModel::knownMatches(uint32_t frequency, double width) const {
    return m_index ? m_index->lookup(frequency, width) : QVariantList();
}

/* A detection's saved names as the screen labels them (`knownLabel`) and the export writes them. */
static QString
knownLabel(const QStringList& names) {
    return names.join(QStringLiteral(" / "));
}

/* The decode flag a confirmed detection of @p protocol is saved and explored with; "" for a protocol this build does
   not decode. TETRA decodes trunked (TMO) and direct mode (DMO) cells alike with -fT (issue #748). */
static QString
confirmedDecodeFlag(const QString& protocol) {
    static const QHash<QString, QString> flags{
        {QStringLiteral("P25"), QStringLiteral("-ft")},    {QStringLiteral("DMR"), QStringLiteral("-fs")},
        {QStringLiteral("NXDN"), QStringLiteral("-fa")},   {QStringLiteral("D-STAR"), QStringLiteral("-fd")},
        {QStringLiteral("NXDN48"), QStringLiteral("-fi")}, {QStringLiteral("NXDN96"), QStringLiteral("-fn")},
        {QStringLiteral("dPMR"), QStringLiteral("-fm")},   {QStringLiteral("M17"), QStringLiteral("-fz")},
        {QStringLiteral("YSF"), QStringLiteral("-fy")},    {QStringLiteral("ProVoice"), QStringLiteral("-fp")},
        {QStringLiteral("TETRA"), QStringLiteral("-fT")},  {QStringLiteral("TETRA DMO"), QStringLiteral("-fT")}};
    return flags.value(protocol);
}

/* The saved-system receiver a detection's recorded input names (issue #748 B18): "usb" for an RTL-SDR, "rtltcp",
   "airspy", by the engine's own spec checks; "" for one the app cannot open (SoapySDR, which the backend searches
   with, or any other input). */
static QString
receiverKind(const QByteArray& spec) {
    const char* dev = spec.constData();
    if (dsd_opts_audio_in_dev_is_airspy_spec(dev)) {
        return QStringLiteral("airspy");
    }
    if (dsd_opts_audio_in_dev_is_rtltcp_spec(dev)) {
        return QStringLiteral("rtltcp");
    }
    return dsd_opts_audio_in_dev_is_rtl_spec(dev) ? QStringLiteral("usb") : QString();
}

/* Why a detection made on @p spec cannot be saved or explored here: its receiver is none the app opens. "" when it is
   one, or when no receiver was recorded (the session's source stands). */
static QString
receiverRefusal(const QString& spec) {
    const QByteArray dev = spec.toUtf8();
    if (spec.isEmpty() || !receiverKind(dev).isEmpty()) {
        return {};
    }
    return dsd_opts_audio_in_dev_is_soapy_spec(dev.constData())
               ? QObject::tr("Found on a SoapySDR receiver, which this app cannot open")
               : QObject::tr("Found on a receiver this app cannot open");
}

/* Why a detection cannot be saved or explored here (Save as system, Explore here): a receiver the app cannot open
   (issue #748 B18), else a confirmed protocol this build does not decode, such as one a newer build stored in the
   history (B6). "" when both can go ahead. */
static QString
handoffRefusal(const QString& spec, bool confirmed, const QString& protocol) {
    QString receiver = receiverRefusal(spec);
    if (!receiver.isEmpty() || !confirmed || protocol.isEmpty() || !confirmedDecodeFlag(protocol).isEmpty()) {
        return receiver;
    }
    return QObject::tr("This version cannot decode %1").arg(protocol);
}

QVariantMap
SignalSearchModel::hitMap(const dsd_signal_search_hit& h) const {
    auto matches = knownMatches(h.frequency_hz, matchWidth(h));
    const QStringList labels = KnownFrequencyIndex::matchNames(matches);
    return {{QStringLiteral("session"), QString::number(h.session_id)},
            {QStringLiteral("id"), QString::number(h.hit_id)},
            {QStringLiteral("recordingKey"), recordingKey(h)},
            {QStringLiteral("frequency"), h.frequency_hz},
            {QStringLiteral("freqMHz"), QString::number(h.frequency_hz / 1e6, 'f', 6)},
            {QStringLiteral("width"), h.bandwidth_hz},
            {QStringLiteral("power"), h.power_dbfs},
            {QStringLiteral("noise"), h.noise_dbfs},
            {QStringLiteral("confirmed"), h.confirmed != 0},
            {QStringLiteral("ended"), h.ended != 0},
            {QStringLiteral("unresolved"), h.unresolved != 0},
            {QStringLiteral("am"), h.am != 0},
            {QStringLiteral("protocol"), QString::fromUtf8(h.protocol)},
            {QStringLiteral("access"), QString::fromUtf8(h.access)},
            {QStringLiteral("tone"), QString::fromUtf8(h.tone)},
            {QStringLiteral("target"), h.target},
            {QStringLiteral("source"), h.source},
            {QStringLiteral("started"), (qulonglong)h.started_ms},
            {QStringLiteral("targetText"), QString::fromUtf8(h.target_text)},
            {QStringLiteral("sourceText"), QString::fromUtf8(h.source_text)},
            {QStringLiteral("site"), QString::fromUtf8(h.site)},
            {QStringLiteral("slot"), h.slot},
            {QStringLiteral("crypt"), QString::fromUtf8(h.crypt)},
            {QStringLiteral("inputSpec"), QString::fromUtf8(h.input_spec)},
            {QStringLiteral("handoffRefusal"),
             handoffRefusal(QString::fromUtf8(h.input_spec), h.confirmed != 0, QString::fromUtf8(h.protocol))},
            {QStringLiteral("ppm"), h.ppm},
            {QStringLiteral("biasTee"), h.bias_tee != 0},
            {QStringLiteral("airspy"), airspyMap(h.airspy)},
            {QStringLiteral("range"), QString::fromUtf8(h.range_name)},
            {QStringLiteral("gain"), h.gain_tenth_db / 10.0},
            {QStringLiteral("gainAuto"), h.gain_auto != 0},
            {QStringLiteral("matches"), matches},
            {QStringLiteral("knownNames"), labels},
            {QStringLiteral("knownLabel"), knownLabel(labels)}};
}

/* A range bound for the status line: kHz precision at least (118.000), and every digit the bound carries. */
static QString
statusMHz(uint32_t hz) {
    QString text = QString::number(hz / 1e6, 'f', 6);
    while (text.endsWith(QLatin1Char('0')) && text.indexOf(QLatin1Char('.')) < text.size() - 4) {
        text.chop(1);
    }
    return text;
}

/* The store's files as storeFiles() lists them, in the order the screen words them: the version 2 journal (the
   history), the permanent avoids, the version 1 journal. Named as each sits in the app data folder. */
static QVariantList
storeFileList() {
    static const struct {
        int which;
        const char* name;
    } files[] = {{DSD_APP_SEARCH_STORE_HISTORY, "signal-search-history.v2"},
                 {DSD_APP_SEARCH_STORE_AVOIDS, "signal-search-history.v1.avoids.json"},
                 {DSD_APP_SEARCH_STORE_V1, "signal-search-history.v1"}};

    QVariantList list;
    for (const auto& file : files) {
        dsd_app_search_file_load load = DSD_APP_SEARCH_FILE_OK;
        int writeFailed = 0;
        char kept[256] = {0};
        if (dsd_app_signal_search_store_file_state(file.which, &load, &writeFailed, kept, sizeof(kept)) != 0) {
            continue;
        }
        QString state;
        if (load == DSD_APP_SEARCH_FILE_UNREADABLE) {
            state =
                file.which == DSD_APP_SEARCH_STORE_V1 ? QStringLiteral("leftInPlace") : QStringLiteral("unreadable");
        } else if (load == DSD_APP_SEARCH_FILE_KEPT) {
            state = QStringLiteral("kept");
        }
        list.append(QVariantMap{{QStringLiteral("file"), QString::fromLatin1(file.name)},
                                {QStringLiteral("state"), state},
                                {QStringLiteral("kept"), QString::fromUtf8(kept)},
                                {QStringLiteral("writeFailed"), writeFailed != 0}});
    }
    return list;
}

/* What the screen says about one store file: how it loaded, then whether its save is owed. */
static QStringList
storeLines(const QVariantMap& file) {
    const QString name = file.value(QStringLiteral("file")).toString();
    const QString state = file.value(QStringLiteral("state")).toString();
    const QString kept = file.value(QStringLiteral("kept")).toString();
    const bool history = name.endsWith(QLatin1String(".v2"));
    QStringList lines;
    if (state == QLatin1String("leftInPlace")) {
        lines.append(SignalSearchModel::tr(
            "Signal search history from an older version couldn't be read. It was left in place."));
    } else if (state == QLatin1String("unreadable")) {
        lines.append(history ? SignalSearchModel::tr("Signal search history couldn't be read completely, so some "
                                                     "entries may be missing. The file won't be overwritten.")
                             : SignalSearchModel::tr("Signal search permanent avoids couldn't be read completely, so "
                                                     "some entries may be missing. The file won't be overwritten."));
    } else if (state == QLatin1String("kept")) {
        lines.append((history ? SignalSearchModel::tr("Signal search history couldn't be read completely, so some "
                                                      "entries may be missing. The file was kept as %1.")
                              : SignalSearchModel::tr("Signal search permanent avoids couldn't be read completely, so "
                                                      "some entries may be missing. The file was kept as %1."))
                         .arg(kept));
    }
    if (file.value(QStringLiteral("writeFailed")).toBool()) {
        lines.append(history
                         ? SignalSearchModel::tr("Signal search history couldn't be saved. Check available "
                                                 "storage. DSD-neo tries again with the next change.")
                         : SignalSearchModel::tr("Signal search permanent avoids couldn't be saved. Check available "
                                                 "storage. DSD-neo tries again with the next change."));
    }
    return lines;
}

static QVariantList
frequencyList(size_t (*get)(uint32_t*, size_t)) {
    std::vector<uint32_t> frequencies(DSD_SEARCH_MAX_AVOIDS);
    const size_t n = get(frequencies.data(), frequencies.size());
    QVariantList list;
    for (size_t i = 0; i < n; ++i) {
        list.append(frequencies[i]);
    }
    return list;
}

bool
SignalSearchModel::refreshAvoids() {
    const uint64_t revision = dsd_app_signal_search_avoids_revision();
    if (revision == m_avoidsRevision) {
        return false;
    }
    m_avoidsRevision = revision;
    m_avoids = frequencyList(dsd_app_signal_search_avoids_get);
    m_sessionAvoids = frequencyList(dsd_app_signal_search_session_avoids_get);
    return true;
}

/* The window's rows converted for QML, their count, the loading flag and the revision they are of, all read together, so
   none is of another moment than the rest. Rows are few and lists short-lived: QML's engine holds each one it read until
   it collects garbage (#1052). */
void
SignalSearchModel::readHistory() {
    const dsd_app_signal_search_view view = dsd_app_signal_search_history_view((size_t)m_historyWindow);
    const int count = (int)view.count;
    const bool countChanged = count != m_historyCount, loadingChanged = view.loading != m_historyLoading;
    const bool rowsChanged = !m_history.isEmpty() || !view.rows.empty();
    m_historyRevision = view.revision;
    m_historyCount = count;
    m_historyLoading = view.loading;
    m_history.clear();
    for (const dsd_app_signal_search_row& row : view.rows) {
        m_history.append(hitMap(*row));
    }
    if (countChanged) {
        Q_EMIT historyCountChanged();
    }
    if (loadingChanged) {
        Q_EMIT historyLoadingChanged();
    }
    if (rowsChanged) {
        Q_EMIT historyChanged();
    }
}

/* History is copied and converted only when the store changed it (or the saved-frequency labels did), not on every
   status revision: a search publishes those several times a second, the history far less often. */
void
SignalSearchModel::refreshHistory() {
    if (dsd_app_signal_search_history_revision() != m_historyRevision) {
        readHistory();
    }
}

void
SignalSearchModel::setHistoryWindow(int rows) {
    rows = std::clamp(rows, 0, historyWindowMax());
    if (rows == m_historyWindow) {
        return;
    }
    m_historyWindow = rows;
    Q_EMIT historyWindowChanged();
    readHistory();
}

/* The store's files change only at its open, a keep-aside and a save's outcome, so a tick that finds them as they
   were changes nothing. A change is worded for the screen and handed to Home's card (StoreNotices). */
bool
SignalSearchModel::refreshStoreFiles() {
    const QVariantList files = storeFileList();
    if (files == m_storeFiles) {
        return false;
    }
    m_storeFiles = files;
    QStringList lines;
    for (const QVariant& file : files) {
        lines.append(storeLines(file.toMap()));
    }
    m_storeMessage = lines.join(QLatin1Char('\n'));
    StoreNotices::instance()->setSignalSearchFiles(files);
    return true;
}

void
SignalSearchModel::refresh() {
    if (refreshAvoids()) {
        Q_EMIT avoidsChanged();
    }
    refreshHistory();
    if (refreshStoreFiles()) {
        Q_EMIT storeChanged();
    }
    dsd_signal_search_status s{};
    dsd_app_signal_search_status_get(&s, nullptr, 0);
    if (s.revision == m_revision && s.session_id == m_session) {
        return;
    }
    m_revision = s.revision;
    m_session = s.session_id;
    m_owned = s.owned != 0;
    m_status = {{QStringLiteral("phase"), (int)s.phase},
                {QStringLiteral("owned"), s.owned != 0},
                {QStringLiteral("identifying"), s.identifying != 0},
                {QStringLiteral("session"), QString::number(s.session_id)},
                {QStringLiteral("pass"), (qulonglong)s.pass},
                {QStringLiteral("range"), s.range_index},
                {QStringLiteral("rangeName"), QString::fromUtf8(s.range_name)},
                {QStringLiteral("rangeStartMHz"), statusMHz(s.range_start_hz)},
                {QStringLiteral("rangeEndMHz"), statusMHz(s.range_end_hz)},
                {QStringLiteral("channel"), s.channel_index},
                {QStringLiteral("count"), s.channel_count},
                {QStringLiteral("livePowerValid"), s.live_power_valid != 0},
                {QStringLiteral("livePower"), s.live_power_dbfs},
                {QStringLiteral("liveSeq"), (qulonglong)s.live_seq},
                {QStringLiteral("message"), QString::fromUtf8(s.message)},
                {QStringLiteral("overloaded"), s.overloaded != 0},
                {QStringLiteral("overloadRange"), QString::fromUtf8(s.overload_range)},
                {QStringLiteral("hit"), hitMap(s.hit)}};
    Q_EMIT changed();
}

/* A detection's tuner gain as the saved system's gainDb: the whole-dB override a saved session starts with, the -i
   spec's gain field (session_args_build()). There 0 is the tuner's AGC and a manual gain is 1 to 49 dB, so AGC stays 0
   and a manual gain is rounded to the nearest whole dB in that range. A manual 0 or 0.9 dB therefore stays manual, at
   1 dB, rather than becoming AGC, and no fraction is truncated. A detection without a gain leaves the app default. */
static int
savedGainDb(const QVariantMap& hit) {
    if (hit.value(QStringLiteral("gainAuto")).toBool()) {
        return 0;
    }
    bool ok = false;
    const double db = hit.value(QStringLiteral("gain")).toDouble(&ok);
    if (!ok || !std::isfinite(db)) {
        return -1;
    }
    return (int)std::lround(std::clamp(db, 1.0, 49.0));
}

/* The USB serial a recorded `rtl:` spec opens its dongle by, read with the decoder's own device field grammar
   (dsd_rtl_device_field_parse()); empty for an index, no device field or a field the grammar refuses. */
static QString
recordedRtlSerial(const QString& spec) {
    const QStringList fields = spec.split(QLatin1Char(':'));
    const QByteArray field = fields.value(1).toUtf8();
    char serial[DSD_RTL_SERIAL_MAX + 1] = {0};
    if (dsd_rtl_device_field_parse(field.constData(), nullptr, serial, sizeof serial) != DSD_RTL_DEV_SERIAL) {
        return {};
    }
    return QString::fromUtf8(serial);
}

QVariantMap
SignalSearchModel::systemForHit(const QVariantMap& hit, const QVariantMap& source) const {
    QString spec = hit.value(QStringLiteral("inputSpec")).toString();
    const bool confirmed = hit.value(QStringLiteral("confirmed")).toBool();
    /* A receiver the app cannot open is no other receiver either (issue #748 B18), and no other decoder stands in for a
       protocol this build does not decode (B6): the reason, and no system. */
    const QString refusal = handoffRefusal(spec, confirmed, hit.value(QStringLiteral("protocol")).toString());
    if (!refusal.isEmpty()) {
        return {{QStringLiteral("handoffRefusal"), refusal}};
    }
    QVariantMap result = source;
    if (!spec.isEmpty()) {
        result.clear();
        const QString kind = receiverKind(spec.toUtf8());
        const bool airspy = kind == QLatin1String("airspy");
        result[QStringLiteral("sourceType")] = kind;
        if (kind == QLatin1String("rtltcp")) {
            const auto parts = spec.split(QLatin1Char(':'));
            result[QStringLiteral("host")] = parts.value(1);
            result[QStringLiteral("port")] = parts.value(2).toInt();
        }
        /* The dongle the detection was made on, when its spec chose one by serial: a system for "the first device" could
           open another dongle. An index is no lasting name for one, so it leaves the field unset, as before. */
        const QString rtlSerial = kind == QLatin1String("usb") ? recordedRtlSerial(spec) : QString();
        if (!rtlSerial.isEmpty()) {
            result[QStringLiteral("rtlSerial")] = rtlSerial;
        }
        /* The receiver settings the detection was made with, in the saved-system shape the wizard copies: an Airspy's
           native map (its own bias tee lives there; it takes no PPM), or an RTL's PPM text and bias tee. The tee is
           explicit either way, so a later app-wide default can neither power nor unpower this antenna. */
        if (airspy) {
            result[QStringLiteral("airspy")] = hit.value(QStringLiteral("airspy"));
        } else {
            result[QStringLiteral("ppm")] = QString::number(hit.value(QStringLiteral("ppm")).toInt());
            result[QStringLiteral("biasTee")] = hit.value(QStringLiteral("biasTee")).toBool() ? 1 : 0;
        }
    }
    result[QStringLiteral("freqMhz")] = hit.value(QStringLiteral("freqMHz"));
    QString flag = confirmed
                       ? confirmedDecodeFlag(hit.value(QStringLiteral("protocol")).toString())
                       : (hit.value(QStringLiteral("am")).toBool() ? QStringLiteral("-fM") : QStringLiteral("-fA"));
    result[QStringLiteral("decodeFlag")] = flag;
    /* The DSP rate, whatever the app's default or the search session's: 72 kHz for TETRA, which runs only at a multiple
       of 18 kHz (issue #748), else 48 kHz, so a DMR detection from a 72 kHz search does not inherit 72. Every radio runs
       it as it is, an Airspy's capture rate stepped to it (issue #806), so the width saved below is held to the same
       DSP rate on each. */
    result[QStringLiteral("bandwidthKhz")] = flag == QLatin1String("-fT") ? 72 : 48;
    /* An Airspy's gains are its native map's; the RTL tuner gain the detection records does not describe it. */
    result[QStringLiteral("gainDb")] =
        result.value(QStringLiteral("sourceType")).toString() == QLatin1String("airspy") ? -1 : savedGainDb(hit);
    result[QStringLiteral("trunking")] = false;
    if (!confirmed) {
        result[QStringLiteral("extraArgs")] =
            QStringLiteral("%1 %2")
                .arg(hit.value(QStringLiteral("am")).toBool() ? QStringLiteral("--am-bandwidth-hz")
                                                              : QStringLiteral("--nfm-bandwidth-hz"))
                .arg(hit.value(QStringLiteral("width")).toUInt());
    }
    result[QStringLiteral("searchUnresolved")] = hit.value(QStringLiteral("unresolved"));
    return result;
}

/* What prepareExport() answers. */
static QVariantMap
preparedExport(int token, int count) {
    return {{QStringLiteral("token"), token}, {QStringLiteral("count"), count}};
}

/* The detections file: @p rows with their saved names as hitMap() gives them, looked up in @p known. Runs on the export
   writer's thread, so it reads only what it is given. */
static bool
writeDetections(QIODevice& out, const std::vector<dsd_app_signal_search_row>& rows, const KnownFrequencies& known) {
    signal_search_export::SavedNameCache names;
    return signal_search_export::detections(out, rows, [&known, &names](const dsd_signal_search_hit& h) {
        const double width = matchWidth(h);
        return names.names(h.frequency_hz, width, [&known, &h, width] {
            return knownLabel(KnownFrequencyIndex::matchNames(known.lookup(h.frequency_hz, width)));
        });
    });
}

/* Takes every stored detection and the saved frequencies as they are now; the file is written from them on the writer's
   thread. The count is -1 while the history loads. */
QVariantMap
SignalSearchModel::prepareDetections() {
    const auto view = std::make_shared<const dsd_app_signal_search_view>(dsd_app_signal_search_history_view(SIZE_MAX));
    if (view->loading || view->rows.empty()) {
        return preparedExport(0, view->loading ? -1 : 0);
    }
    const KnownFrequencies known = m_index ? m_index->known() : KnownFrequencies();
    const int token = m_export->hold([view, known](QIODevice& out) { return writeDetections(out, view->rows, known); });
    return preparedExport(token, (int)view->rows.size());
}

/* Both avoid lists as one consistent pair; *count is -1 when they kept changing while read. */
QByteArray
SignalSearchModel::avoidsExport(int* count) const {
    std::vector<uint32_t> permanent, session;
    if (!signal_search_export::readAvoids(signal_search_export::storeAvoids(), &permanent, &session)) {
        *count = -1;
        return {};
    }
    QByteArray file = signal_search_export::avoids(permanent, session, count);
    return *count > 0 ? file : QByteArray();
}

QVariantMap
SignalSearchModel::prepareExport(const QString& kind) {
    m_export->reset();
    if (kind == QLatin1String("detections")) {
        return prepareDetections();
    }
    int count = -1;
    QByteArray file;
    if (kind == QLatin1String("avoids")) {
        file = avoidsExport(&count);
    }
    return preparedExport(count > 0 ? m_export->hold(file) : 0, count);
}

bool
SignalSearchModel::saveExport(int token, const QString& reference) {
    return m_export->save(token, reference);
}

void
SignalSearchModel::discardExport(int token) {
    m_export->discard(token);
}

bool
SignalSearchModel::exportBusy() const {
    return m_export->busy();
}

void
signal_search_follow_limits(QObject* context, const AppPrefs* prefs) {
    const auto apply = [prefs]() {
        (void)dsd_app_signal_search_history_limits((size_t)prefs->searchHistoryRows(), prefs->searchHistoryDays());
    };
    apply();
    QObject::connect(prefs, &AppPrefs::searchHistoryRowsChanged, context, apply);
    QObject::connect(prefs, &AppPrefs::searchHistoryDaysChanged, context, apply);
}

SignalSearchModel*
make_signal_search(QObject* parent, DecoderHost* host, KnownFrequencyIndex* knownFrequencies,
                   SessionArgsBuilder* sessionArgs, const MetricsModel* metrics, const AppPrefs* prefs) {
    if (prefs != nullptr) {
        signal_search_follow_limits(parent, prefs); // first: the model opens the store
    }
    auto* signalSearch = new SignalSearchModel(host, knownFrequencies, parent);
    sessionArgs->setSearchRanges([signalSearch]() { return signalSearch->ranges(); });
    signalSearch->setResumeCheck([metrics](const QVariantList& ranges) {
        return metrics == nullptr ? QString() : session_args_search_resume_error(ranges, metrics->radioSource());
    });
    return signalSearch;
}

} // namespace dsd_qt
