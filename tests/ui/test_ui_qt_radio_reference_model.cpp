// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: RadioReferenceModel, the QML-facing brain of the RadioReference
 * import, driven end to end with no network and no UI. The transport is faked
 * with the byte-exact fixtures under tests/fixtures/radioreference, keyed by the
 * method name and sid sniffed out of the request body, so the browse pipeline,
 * the preview and the import all run against real API responses.
 *
 * House style: no QSignalSpy and no QTRY_* — those live in Qt6::Test, which no
 * target here links and distributions package separately. Signals are counted
 * with a plain lambda, and the queued marshalling from the client's worker
 * thread is pumped with a deadline. */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/radioreference.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <qqml.h>
#include <stdio.h>
#include <stdlib.h>
#include <system_error>
#include <utility>
#include <vector>
#include "../test_support/qt_test_paths.h"

#include "app_prefs.h"
#include "decoder_host.h"
#include "freq_mhz.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "key_gate.h"
#include "location_requests.h"
#include "qml_gc_policy.h"
#include "radio_reference_model.h"
#include "rr_saved_password.h"
#include "teardown_trace_capture.h"
#include "text_order.h"
#ifdef Q_OS_WIN
#include <dsd-neo/platform/file_lock.h>
#endif

#ifndef DSD_NEO_TEST_RR_FIXTURE_DIR
#error "DSD_NEO_TEST_RR_FIXTURE_DIR must be defined by the build"
#endif

/* The library's sources are built to call this for dsd_rename_noreplace() (tests/CMakeLists.txt): a move that is reported as
 * failed, with another file at the new path, so that nothing shows whether it happened. */
#undef dsd_rename_noreplace
extern "C" int dsd_rename_noreplace(const char* from, const char* to, int* out_source_left);

static bool g_moves_untold = false;

extern "C" int
import_test_rename_noreplace(const char* from, const char* to, int* out_source_left) {
    const int rc = dsd_rename_noreplace(from, to, out_source_left);
    if (rc != 0 || !g_moves_untold) {
        return rc;
    }
    QFile file(QString::fromUtf8(to));
    errno = file.open(QIODevice::WriteOnly) && file.write("mine\n") == 5 ? EIO : EINVAL;
    return -1;
}

namespace {

int g_failures = 0;

/* A value that could only have come from the password, so an assertion that it
 * is absent from a user-visible string is a real leak check. */
/* QLatin1String, not QString: its constructor is constexpr and cannot throw, so
 * these need no dynamic initialization. QString converts implicitly where a
 * setter wants one, and QString::contains() takes a QLatin1String directly. */
constexpr QLatin1String kPassword("SENTINEL_PW_9d3");
constexpr QLatin1String kUsername("SENTINEL_USER_4f1");
constexpr QLatin1String kAppKey("SENTINEL_KEY_7b2");

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

void
expect_str(const char* what, const QString& got, const QString& want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got \"%s\", want \"%s\")\n", what, got.toUtf8().constData(),
                    want.toUtf8().constData());
        g_failures++;
    }
}

void
expect_int(const char* what, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %d, want %d)\n", what, got, want);
        g_failures++;
    }
}

class TestHost : public dsd_qt::DecoderHost {
  public:
    qint64 requested = 0;
    qint64 cancelled = 0;

    bool
    locationSupported() const override {
        return true;
    }

    void
    requestCurrentLocation(qint64 id) override {
        requested = id;
    }

    void
    cancelLocationRequest(qint64 id) override {
        cancelled = id;
    }

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return QString();
    }

    bool
    start(const QStringList& argv) override {
        (void)argv;
        return false;
    }

    void
    stop() override {}
};

/* ------------------------------------------------------------------------- */
/* Fake transport                                                             */
/* ------------------------------------------------------------------------- */

struct Fake {
    int calls = 0;
    bool serveFault = false;
    /* As serveFault, for this method alone. */
    QString faultMethod;
    /* Anything but DSD_RR_OK fails the transfer itself with this status, the
     * way a dropped connection does, before any payload is served. */
    dsd_rr_status failWith = DSD_RR_OK;
    QByteArray lastRequest;
    /* Rewrites the served payload, so a case can make the database change under
     * a refresh. Empty `from` leaves every fixture byte-exact. */
    QByteArray replaceFrom;
    QByteArray replaceTo;
    /* More rewrites of the same kind, each applied after the one above. */
    QList<QPair<QByteArray, QByteArray>> replacements;
    /* While held, every transfer waits on the client's worker before it is served, so a case can act between a
     * request and its reply while the event loop runs (the waiting transfers count in `waiting`). */
    std::mutex gate;
    std::condition_variable gateChanged;
    bool held = false;
    int waiting = 0;
};

/* Hold every transfer of @p fake until release() (or the end of the scope). */
class HeldTransfers {
  public:
    explicit HeldTransfers(Fake& fake) : m_fake(fake) {
        const std::lock_guard<std::mutex> lock(m_fake.gate);
        m_fake.held = true;
    }

    ~HeldTransfers() { release(); }

    HeldTransfers(const HeldTransfers&) = delete;
    HeldTransfers& operator=(const HeldTransfers&) = delete;

    void
    release() {
        {
            const std::lock_guard<std::mutex> lock(m_fake.gate);
            m_fake.held = false;
        }
        m_fake.gateChanged.notify_all();
    }

    /* Whether a transfer is waiting at the gate (up to five seconds for one to get there). */
    bool
    waitForTransfer() {
        std::unique_lock<std::mutex> lock(m_fake.gate);
        return m_fake.gateChanged.wait_for(lock, std::chrono::seconds(5), [this]() { return m_fake.waiting > 0; });
    }

  private:
    Fake& m_fake;
};

QByteArray
read_fixture(const QString& leaf) {
    QFile file(QString::fromUtf8(DSD_NEO_TEST_RR_FIXTURE_DIR) + QLatin1Char('/') + leaf);
    if (!file.open(QIODevice::ReadOnly)) {
        DSD_FPRINTF(stderr, "FAIL: cannot open fixture %s\n", leaf.toUtf8().constData());
        g_failures++;
        return QByteArray();
    }
    return file.readAll();
}

/** @brief The SOAP method name, read out of the request envelope. */
QString
method_of(const QByteArray& body) {
    const int start = body.indexOf("<ns1:");
    if (start < 0) {
        return QString();
    }
    const int end = body.indexOf('>', start);
    if (end < 0) {
        return QString();
    }
    return QString::fromUtf8(body.mid(start + 5, end - start - 5));
}

/** @brief The `sid` part's value, or 0 when the message has none. */
int
sid_of(const QByteArray& body) {
    const int start = body.indexOf("<sid ");
    if (start < 0) {
        return 0;
    }
    const int open = body.indexOf('>', start);
    const int close = body.indexOf("</sid>", open);
    if (open < 0 || close < 0) {
        return 0;
    }
    return QString::fromUtf8(body.mid(open + 1, close - open - 1)).toInt();
}

/** @brief Which captured system a sid belongs to. */
QString
suffix_for_sid(int sid) {
    switch (sid) {
        case 6673: return QStringLiteral("p25");
        case 12574: return QStringLiteral("capplus");
        case 8697: return QStringLiteral("dmr_tier3");
        case 12918: return QStringLiteral("nxdn");
        case 220: return QStringLiteral("edacs");
        case 10880: return QStringLiteral("tetra");
        default: return QStringLiteral("dmr_conv");
    }
}

QString
fixture_for(const QString& method, int sid) {
    if (method == QLatin1String("getUserData")) {
        return QStringLiteral("user_data.xml");
    }
    if (method == QLatin1String("getZipcodeInfo")) {
        return QStringLiteral("zipcode_info.xml");
    }
    if (method == QLatin1String("getCountryList")) {
        return QStringLiteral("country_list.xml");
    }
    if (method == QLatin1String("getCountryInfo")) {
        return QStringLiteral("country_info.xml");
    }
    /* getStateInfo serves both the county list and the state-wide system list;
     * the response shape is what tells them apart, not the method. */
    if (method == QLatin1String("getStateInfo")) {
        return QStringLiteral("state_info.xml");
    }
    if (method == QLatin1String("getCountyInfo")) {
        return QStringLiteral("county_info.xml");
    }
    if (method == QLatin1String("getTrsType")) {
        return QStringLiteral("trs_types.xml");
    }
    if (method == QLatin1String("getTrsFlavor")) {
        return QStringLiteral("trs_flavors.xml");
    }
    if (method == QLatin1String("getTrsVoice")) {
        return QStringLiteral("trs_voices.xml");
    }
    if (method == QLatin1String("getTrsTalkgroupCats")) {
        return QStringLiteral("trs_talkgroup_cats_p25.xml");
    }

    const QString suffix = suffix_for_sid(sid);
    if (method == QLatin1String("getTrsDetails")) {
        return QStringLiteral("trs_details_") + suffix + QStringLiteral(".xml");
    }
    if (method == QLatin1String("getTrsSites")) {
        /* The two-repeater system is the ordinary conventional case; the 36-site
         * one is what forces truncation. */
        return sid == 12244 ? QStringLiteral("trs_sites_dmr_conv_small.xml")
                            : QStringLiteral("trs_sites_") + suffix + QStringLiteral(".xml");
    }
    if (method == QLatin1String("getTrsTalkgroups")) {
        return QStringLiteral("trs_talkgroups_") + suffix + QStringLiteral(".xml");
    }
    return QString();
}

int
fake_perform(void* ctx, const dsd_rr_request* req, dsd_rr_response* resp) {
    auto* fake = static_cast<Fake*>(ctx);
    DSD_MEMSET(resp, 0, sizeof(*resp));
    {
        std::unique_lock<std::mutex> lock(fake->gate);
        fake->waiting++;
        fake->gateChanged.notify_all();
        fake->gateChanged.wait(lock, [fake]() { return !fake->held; });
        fake->waiting--;
    }
    fake->calls++;
    fake->lastRequest = QByteArray(req->body, static_cast<int>(req->body_len));
    if (fake->failWith != DSD_RR_OK) {
        resp->status = fake->failWith;
        (void)DSD_SNPRINTF(resp->error, sizeof(resp->error), "%s", "connection refused");
        return -1;
    }

    const QString method = method_of(fake->lastRequest);
    const bool fault = fake->serveFault || (!fake->faultMethod.isEmpty() && fake->faultMethod == method);
    QByteArray payload =
        read_fixture(fault ? QStringLiteral("fault_auth.xml") : fixture_for(method, sid_of(fake->lastRequest)));
    if (!fake->replaceFrom.isEmpty()) {
        payload.replace(fake->replaceFrom, fake->replaceTo);
    }
    for (const auto& edit : fake->replacements) {
        payload.replace(edit.first, edit.second);
    }
    if (payload.isEmpty()) {
        resp->status = DSD_RR_ERR_HTTP;
        (void)DSD_SNPRINTF(resp->error, sizeof(resp->error), "%s", "no fixture for this method");
        return -1;
    }

    /* A fault arrives as HTTP 500 with a text/xml body; classification comes from
     * the faultcode, never from the status. */
    resp->http_status = fault ? 500 : 200;
    resp->body = static_cast<char*>(malloc(static_cast<size_t>(payload.size()) + 1U));
    if (resp->body == nullptr) {
        resp->status = DSD_RR_ERR_NOMEM;
        return -1;
    }
    DSD_MEMCPY(resp->body, payload.constData(), static_cast<size_t>(payload.size()));
    resp->body[payload.size()] = '\0';
    resp->body_len = static_cast<size_t>(payload.size());
    resp->status = DSD_RR_OK;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Harness                                                                    */
/* ------------------------------------------------------------------------- */

/** @brief Run the event loop until the model goes idle or the deadline passes. */
void
pump(const dsd_qt::RadioReferenceModel& model, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (model.busy() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    if (model.busy()) {
        expect("model went idle before the deadline", false);
    }
}

/**
 * @brief A model wired to the fake transport with usable credentials.
 *
 * Declaration order is load-bearing: members are destroyed in reverse, and
 * ~RadioReferenceModel is what joins the client's worker thread. The transport
 * and its context therefore have to be declared BEFORE the model, or the worker
 * outlives the very thing it is calling.
 */
struct Harness {
    TestHost host;
    dsd_qt::AppPrefs prefs;
    dsd_qt::ImportedFilesModel library{&host};
    Fake fake;
    dsd_rr_transport transport{&fake_perform, &fake};
    dsd_qt::LocationRequests requests;
    dsd_qt::RadioReferenceModel model{&prefs, &library, &host};

    Harness() {
        requests.setHost(&host);
        model.setLocationRequests(&requests);
        prefs.setRrUsername(kUsername);
        prefs.setRrAppKey(kAppKey);
        model.setPassword(kPassword);
        model.setTransportForTests(&transport);
    }
};

/**
 * @brief Counts the completions the client's worker queues to the model.
 *
 * Every submitted request ends in exactly one queued call - a cancelled one
 * included - so this is how a case waits for a reply the model has already
 * stopped waiting for: busy() says nothing once a batch is retired, and the
 * point of those cases is what such a late reply does when it lands.
 */
class ReplyCounter : public QObject {
  public:
    explicit ReplyCounter(QObject* model) : m_model(model) { m_model->installEventFilter(this); }

    ~ReplyCounter() override { m_model->removeEventFilter(this); }

    ReplyCounter(const ReplyCounter&) = delete;
    ReplyCounter& operator=(const ReplyCounter&) = delete;

    int replies = 0;

    bool
    eventFilter(QObject* watched, QEvent* event) override {
        if (watched == m_model && event->type() == QEvent::MetaCall) {
            replies++;
        }
        return false;
    }

  private:
    QObject* m_model;
};

/** @brief Run the event loop until @p want replies have been delivered. */
void
await_replies(const ReplyCounter& counter, int want, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (counter.replies < want && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    /* The filter sees the call before it runs; this lets it run. */
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    if (counter.replies < want) {
        expect("the late reply arrived before the deadline", false);
    }
}

/** @brief Whether any warning in a plan contains @p needle. */
bool
warned(const QVariantMap& plan, const QString& needle) {
    const QVariantList warnings = plan.value(QStringLiteral("warnings")).toList();
    return std::any_of(warnings.cbegin(), warnings.cend(),
                       [&needle](const QVariant& warning) { return warning.toString().contains(needle); });
}

/** @brief The bytes of a stored library file. */
QByteArray
read_stored(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        expect("stored file is readable", false);
        return QByteArray();
    }
    return file.readAll();
}

/** @brief The library row of @p type, or -1. */
int
row_of_type(const dsd_qt::ImportedFilesModel& library, const QString& type) {
    for (int row = 0; row < library.rowCount(); row++) {
        if (library.get(row).value(QStringLiteral("type")).toString() == type) {
            return row;
        }
    }
    return -1;
}

int
row_count(const QString& csv) {
    if (csv.isEmpty()) {
        return 0;
    }
    return static_cast<int>(csv.count(QLatin1Char('\n')));
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                      */
/* ------------------------------------------------------------------------- */

void
test_credentials_gate(void) {
    TestHost host;
    dsd_qt::AppPrefs prefs;
    prefs.setRrUsername(QString());
    prefs.setRrAppKey(QString());
    dsd_qt::ImportedFilesModel library(&host);
    dsd_qt::RadioReferenceModel model(&prefs, &library, &host);

    /* Whether a fresh install already has a key is this build's answer, not a
     * constant: a keyed build ships one, a keyless build waits for the user to
     * supply it. Asserted against the build rather than assuming keyless, or
     * this case reads as a pass only in the configuration it happened to be
     * written in. */
    const char* builtin = dsd_rr_builtin_app_key();
    const bool baked = builtin != nullptr && builtin[0] != '\0';
    expect("a fresh install has a key only where one is baked in", model.hasAppKey() == baked);
    expect("credentials are never ready on a fresh install", !model.credentialsReady());

    prefs.setRrAppKey(kAppKey);
    expect("a key is in hand once one is stored", model.hasAppKey());
    expect("credentials still need a username", !model.credentialsReady());

    prefs.setRrUsername(kUsername);
    expect("credentials still need a password", !model.credentialsReady());

    model.setPassword(kPassword);
    expect("credentials complete", model.credentialsReady());

    model.clearPassword();
    expect("clearing the password re-gates", !model.credentialsReady());

    /* A request without credentials must fail loudly rather than reach the wire. */
    model.loadCountries();
    expect("no request runs without credentials", !model.busy());
    expect("missing credentials are reported", model.errorKind() != dsd_qt::RadioReferenceModel::NoError);
    expect("the error names no credential", !model.errorText().contains(kUsername));
}

/* Regression: a value that did not fit was answered with "Enter your RadioReference username and password first." */
void
test_credentials_that_cannot_be_sent(void) {
    const struct {
        const char* name;
        QString username;
        QString password;
        QString appKey;
        bool sent;
        const char* names; /* what the refusal is about */
    } rows[] = {
        {"127 bytes each", QString(127, QLatin1Char('u')), QString(127, QLatin1Char('p')), kAppKey, true, ""},
        {"a long username", QString(128, QLatin1Char('u')), kPassword, kAppKey, false, "username is too long"},
        {"a long password", kUsername, QString(128, QLatin1Char('p')), kAppKey, false, "password is too long"},
        /* Two bytes each in UTF-8: 64 characters are 128 bytes. */
        {"a long password by bytes", kUsername, QString(64, QChar(0xfc)), kAppKey, false, "password is too long"},
        {"a NUL", kUsername, QStringLiteral("ab") + QChar(u'\0') + QStringLiteral("cd"), kAppKey, false,
         "cannot be sent"},
        /* A paste from a file can bring its byte-order mark, which would be sent and then read back without it. */
        {"a byte-order mark", kUsername, QString(QChar(0xfeff)) + kPassword, kAppKey, false, "cannot be sent"},
        {"half a character", QString(QChar(0xd800)) + QLatin1Char('u'), kPassword, kAppKey, false, "cannot be sent"},
        /* A C string would end at the NUL and send another key. */
        {"a NUL in the key", kUsername, kPassword, QStringLiteral("ab") + QChar(u'\0') + QStringLiteral("cd"), false,
         "application key holds"},
        {"a byte-order mark in the key", kUsername, kPassword, QString(QChar(0xfeff)) + kAppKey, false,
         "application key holds"},
        {"a long key", kUsername, kPassword, QString(64, QLatin1Char('k')), false, "application key is too long"},
    };

    const bool baked = dsd_rr_builtin_app_key()[0] != '\0';
    for (const auto& row : rows) {
        if (baked && row.appKey != kAppKey) {
            continue; /* a stored key is ignored where one is built in */
        }
        Harness h;
        h.prefs.setRrUsername(row.username);
        h.prefs.setRrAppKey(row.appKey);
        h.model.setPassword(row.password);
        h.model.checkAccount();
        pump(h.model);
        const bool sent = h.model.accountState() == dsd_qt::RadioReferenceModel::AccountVerified;
        expect(row.name, sent == row.sent);
        expect(row.name, row.sent || h.model.errorText().contains(QLatin1String(row.names)));
        expect("a refusal holds no credential", !h.model.errorText().contains(row.password));
    }
}

void
test_browse_pipeline(void) {
    Harness h;

    int busyChanges = 0;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::busyChanged, &h.model,
                     [&busyChanges]() { busyChanges++; });

    h.model.checkAccount();
    expect("account check goes busy", h.model.busy());
    pump(h.model);
    expect("account check succeeds", h.model.errorKind() == dsd_qt::RadioReferenceModel::NoError);
    expect("busy toggled twice", busyChanges == 2);

    h.model.loadCountries();
    pump(h.model);
    expect_int("236 countries", h.model.countries().size(), 236);
    /* The list arrives alphabetically, so the US is found by coid, not position -
     * which is also how the screen defaults its country picker. */
    QString usName;
    for (const QVariant& row : h.model.countries()) {
        if (row.toMap().value(QStringLiteral("coid")).toInt() == 1) {
            usName = row.toMap().value(QStringLiteral("name")).toString();
        }
    }
    expect_str("coid 1 is the United States", usName, QStringLiteral("United States"));

    h.model.loadCountryStates(1);
    pump(h.model);
    expect_int("54 US states and territories", h.model.states().size(), 54);

    h.model.loadStateCounties(19);
    pump(h.model);
    expect_int("Iowa has 102 counties", h.model.counties().size(), 102);

    h.model.loadCountySystems(841);
    pump(h.model);
    expect_int("Linn County has 24 trunked systems", h.model.systems().size(), 24);

    /* A ZIP only resolves IDs, so the model chains straight into the county's
     * system list rather than making the user ask twice. */
    h.model.loadCountySystems(0);
    pump(h.model);
    const int before = h.fake.calls;
    h.model.lookupZip(QStringLiteral("52401"));
    pump(h.model);
    expect("a zip lookup costs two calls", h.fake.calls == before + 2);
    expect_int("a zip lookup ends on the county's systems", h.model.systems().size(), 24);

    /* Nothing user-visible may carry a credential. */
    expect("status text carries no password", !h.model.statusText().contains(kPassword));
    expect("status text carries no username", !h.model.statusText().contains(kUsername));
    expect("status text carries no app key", !h.model.statusText().contains(kAppKey));
}

void
test_trunked_system(void) {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);

    expect("P25 system loaded", h.model.errorKind() == dsd_qt::RadioReferenceModel::NoError);
    expect("P25 is not conventional", !h.model.conventional());
    expect_int("35 sites", h.model.sites().size(), 35);

    const QVariantMap details = h.model.systemDetails();
    expect_str("system name", details.value(QStringLiteral("name")).toString(), QStringLiteral("SARA Network"));
    expect_str("resolved type", details.value(QStringLiteral("typeDescr")).toString(), QStringLiteral("Project 25"));
    expect_str("resolved flavor", details.value(QStringLiteral("flavorDescr")).toString(), QStringLiteral("Phase II"));
    expect("system is supported", details.value(QStringLiteral("supported")).toBool());
    expect_str("the protocol token names P25", details.value(QStringLiteral("protocolToken")).toString(),
               QStringLiteral("p25"));
    expect("no custom band plan in this capture", !details.value(QStringLiteral("hasCustomBandplan")).toBool());

    const QVariantMap firstSite = h.model.sites().at(0).toMap();
    /* siteNumber, never siteId: two database rows share RF site 1 here. */
    expect_int("first site number", firstSite.value(QStringLiteral("siteNumber")).toInt(), 1);
    expect("first site is simulcast", firstSite.value(QStringLiteral("simulcast")).toBool());
    expect_str("first site control frequency", firstSite.value(QStringLiteral("controlFreqMhz")).toString(),
               QStringLiteral("851.05"));

    const QVariantMap talkgroups = h.model.talkgroupSummary();
    expect_int("1793 talkgroups", talkgroups.value(QStringLiteral("count")).toInt(), 1793);
    expect_int("346 fully encrypted", talkgroups.value(QStringLiteral("encCount")).toInt(), 346);
    expect_int("16 partially encrypted", talkgroups.value(QStringLiteral("partialEncCount")).toInt(), 16);
    expect_int("64 categories", talkgroups.value(QStringLiteral("categories")).toList().size(), 64);
    expect("a talkgroup sample is offered", !talkgroups.value(QStringLiteral("sample")).toList().isEmpty());

    /* The simulcast default comes from the site record and stays overridable, and
     * -^ rides with every P25 map. */
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("plan is importable", plan.value(QStringLiteral("ok")).toBool());
    expect_str("simulcast is detected from the record", plan.value(QStringLiteral("decodeFlag")).toString(),
               QStringLiteral("-mq -^"));
    expect("plan is trunked", plan.value(QStringLiteral("trunking")).toBool());
    expect("plan is not a scan list", !plan.value(QStringLiteral("scanList")).toBool());
    expect_str("plan tunes the control channel", plan.value(QStringLiteral("freqMhz")).toString(),
               QStringLiteral("851.05"));
    expect_int("plan emits the 11-frequency hunt list", row_count(plan.value(QStringLiteral("chanCsvText")).toString()),
               12);
    const QString groupCsv = plan.value(QStringLiteral("groupCsvText")).toString();
    expect("plan opts into talkgroup categories",
           groupCsv.startsWith(QStringLiteral("DEC,Mode,Name,Category,(generated from RadioReference)\n")));
    expect("plan splices the fetched category onto its talkgroup",
           groupCsv.contains(QStringLiteral("\n52007,DE,RESERVOIR RANGRS,Coralville\n")));
    expect("plan warns the map column is a placeholder", warned(plan, QStringLiteral("placeholder")));
    expect("plan has no blocked reason", plan.value(QStringLiteral("blockedReason")).toString().isEmpty());

    QVariantMap options;
    options.insert(QStringLiteral("simulcast"), false);
    const QVariantMap plain = h.model.buildImportPlan(QVariantList{0}, options);
    expect_str("simulcast stays overridable", plain.value(QStringLiteral("decodeFlag")).toString(),
               QStringLiteral("-ft -^"));

    /* A trunked import takes one site and says so. */
    const QVariantMap many = h.model.buildImportPlan(QVariantList{0, 1, 2}, QVariantMap());
    expect_int("a trunked plan uses one site", many.value(QStringLiteral("siteCount")).toInt(), 1);
    expect("extra sites are reported", warned(many, QStringLiteral("only the first selected site")));

    /* Selecting nothing is a blocked plan, not a crash. */
    const QVariantMap empty = h.model.buildImportPlan(QVariantList(), QVariantMap());
    expect("an empty selection is blocked", !empty.value(QStringLiteral("ok")).toBool());
    expect("an empty selection explains itself", !empty.value(QStringLiteral("blockedReason")).toString().isEmpty());
}

void
test_conventional_system(void) {
    Harness h;
    /* 36 single-frequency repeaters, 33 of them distinct. */
    h.model.loadSystem(9340);
    pump(h.model);

    expect("conventional system loaded", h.model.errorKind() == dsd_qt::RadioReferenceModel::NoError);
    expect("the system is conventional", h.model.conventional());
    expect_int("36 repeaters", h.model.sites().size(), 36);

    const QVariantMap repeater = h.model.sites().at(0).toMap();
    /* A repeater list is unreadable without the frequency and colour code; the
     * colour code is display-only, because DMR decodes it off air. */
    expect_str("repeater frequency", repeater.value(QStringLiteral("freqMhz")).toString(), QStringLiteral("146.755"));
    expect_str("repeater description", repeater.value(QStringLiteral("descr")).toString(), QStringLiteral("Waukee"));
    expect("a repeater has no control frequency",
           repeater.value(QStringLiteral("controlFreqMhz")).toString().isEmpty());

    /* Two repeaters produce the scanner list; -Y comes with it. */
    const QVariantMap pair = h.model.buildImportPlan(QVariantList{0, 1}, QVariantMap());
    expect("a two-repeater plan is importable", pair.value(QStringLiteral("ok")).toBool());
    expect("a two-repeater plan is a scan list", pair.value(QStringLiteral("scanList")).toBool());
    expect("a conventional plan is not trunked", !pair.value(QStringLiteral("trunking")).toBool());
    expect_str("two repeaters take -fs -Y", pair.value(QStringLiteral("decodeFlag")).toString(),
               QStringLiteral("-fs -Y"));
    expect_int("two repeaters make a two-row list", row_count(pair.value(QStringLiteral("chanCsvText")).toString()), 3);
    expect_str("the session starts on the first repeater", pair.value(QStringLiteral("freqMhz")).toString(),
               QStringLiteral("146.755"));
    expect("the scan source requirement is surfaced", warned(pair, QStringLiteral("RTL-SDR")));

    /* One repeater is a feature, not a missing file: a one-entry scan list would
     * retune to the frequency it is already on at every hangtime. */
    const QVariantMap single = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("a one-repeater plan is importable", single.value(QStringLiteral("ok")).toBool());
    expect("a one-repeater plan is not a scan list", !single.value(QStringLiteral("scanList")).toBool());
    expect("a one-repeater plan writes no channel map",
           single.value(QStringLiteral("chanCsvText")).toString().isEmpty());
    expect_str("one repeater takes plain -fs", single.value(QStringLiteral("decodeFlag")).toString(),
               QStringLiteral("-fs"));

    /* No ceiling: every distinct repeater frequency lands in the map however
     * long the list grows — pre-2026 builds truncated at 26 rows. These 30
     * repeaters carry 27 distinct frequencies. */
    QVariantList many;
    for (int i = 0; i < 30; i++) {
        many.append(i);
    }
    const QVariantMap uncapped = h.model.buildImportPlan(many, QVariantMap());
    expect_int("all 27 distinct frequencies are emitted",
               row_count(uncapped.value(QStringLiteral("chanCsvText")).toString()), 28);
    expect("no truncation warning", !warned(uncapped, QStringLiteral("scan limit")));
    expect("shared repeater frequencies are reported", warned(uncapped, QStringLiteral("share a frequency")));
}

/** @brief The library rows of @p kind ("chan" or "group"). */
int
library_rows_of(const dsd_qt::ImportedFilesModel& library, const QString& kind) {
    int count = 0;
    for (int i = 0; i < library.rowCount(); ++i) {
        count += library.get(i).value(QStringLiteral("type")).toString() == kind ? 1 : 0;
    }
    return count;
}

/* An import whose file may be in the library after all says so and names it, for one site and for a batch: "could not be
 * added" would be a guess. */
void
test_an_import_that_cannot_be_told() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const int before = h.library.rowCount();
    for (const bool batch : {false, true}) {
        const auto plan = h.model.buildImportPlan({0}, {{"eachSite", batch}});
        expect("untold import: the plan", plan.value("ok").toBool() && plan.value("batch").toBool() == batch);
        g_moves_untold = true;
        const auto result = h.model.performImport(plan, "Untold System", -1);
        g_moves_untold = false;
        expect("untold import: refused", !result.value("ok").toBool() && result.value("error") == "untold");
        const QString detail = result.value("detail").toString();
        const QString name = detail.section(QStringLiteral(" may or may not"), 0, 0);
        expect_str("untold import: the sentence", detail,
                   name + QStringLiteral(" may or may not have been replaced: look at it before you use it."));
        QFile file(dsd_qt::ImportedFilesModel::libraryRoot() + QLatin1Char('/') + name);
        expect("untold import: it names the file", name.startsWith("Untold System") && file.exists() && file.remove());
        expect_int("untold import: nothing is listed", h.library.rowCount(), before);
    }
}

void
test_per_site_import() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const int groupsBefore = library_rows_of(h.library, "group");
    const int chansBefore = library_rows_of(h.library, "chan");
    const auto plan = h.model.buildImportPlan({0, 1}, {{"eachSite", true}});
    expect("multi site plan valid", plan.value("ok").toBool());
    expect("multi site plan is a batch", plan.value("batch").toBool());
    const auto result = h.model.performImport(plan, "Test System", -1);
    const auto rows = result.value("rows").toList();
    expect("multi site import succeeds", result.value("ok").toBool());
    expect("invalid batch selection rejected",
           !h.model.buildImportPlan({-1, 0}, {{"eachSite", true}}).value("ok").toBool());
    expect_int("multi site import returns N rows", rows.size(), 2);
    if (rows.size() == 2) {
        expect_int("database id not RF number", rows[0].toMap().value("rrSiteId").toInt(), 16863);
        expect_int("second database id", rows[1].toMap().value("rrSiteId").toInt(), 23581);
        expect("first site coordinates", rows[0].toMap().value("hasSitePos").toBool());
        expect("exact RR coordinates retained",
               qAbs(rows[0].toMap().value("siteLat").toDouble() - 41.65503) < 1e-8
                   && qAbs(rows[0].toMap().value("siteLon").toDouble() + 91.60244) < 1e-8);
        expect("second site has position", rows[1].toMap().value("hasSitePos").toBool());
        const auto sentinel = h.model.buildImportPlan({h.model.sites().size() - 1}, {});
        expect("sentinel site lacks position", !sentinel.value("hasSitePos").toBool());
        expect("site-specific channel maps",
               rows[0].toMap().value("chanCsvPath") != rows[1].toMap().value("chanCsvPath"));
        /* #962: the talkgroups are the system's, so the batch shares one list. */
        expect("one shared talkgroup list",
               !rows[0].toMap().value("groupCsvPath").toString().isEmpty()
                   && rows[0].toMap().value("groupCsvPath") == rows[1].toMap().value("groupCsvPath"));
        expect_str("batch row named after its site", rows[1].toMap().value("name").toString(),
                   QStringLiteral("Test System — ") + rows[1].toMap().value("siteName").toString());
    }
    expect_int("one group file in the library", library_rows_of(h.library, "group") - groupsBefore, 1);
    expect_int("a channel map per site", library_rows_of(h.library, "chan") - chansBefore, 2);
    expect_int("adopted paths name every file", result.value("adoptedPaths").toList().size(), 3);
    const auto group = h.library.get(h.library.rowForPath(rows.value(0).toMap().value("groupCsvPath").toString()));
    expect_str("the shared list records every site of the batch", group.value("rrSiteIds").toString(),
               QStringLiteral("%1,%2")
                   .arg(rows.value(0).toMap().value("rrSiteId").toInt())
                   .arg(rows.value(1).toMap().value("rrSiteId").toInt()));
}

/* Whether @p freqs is a frequency list as a saved site keeps it: whole Hz (64-bit integers) in the import's range,
 * strictly ascending. */
bool
canonical_freqs(const QVariantList& freqs) {
    for (qsizetype i = 0; i < freqs.size(); ++i) {
        const qint64 hz = freqs.at(i).toLongLong();
        if (freqs.at(i).typeId() != QMetaType::LongLong || hz < dsd_qt::kSiteFreqMinHz || hz > dsd_qt::kSiteFreqMaxHz
            || (i > 0 && freqs.at(i - 1).toLongLong() >= hz)) {
            return false;
        }
    }
    return true;
}

/* D8: every frequency RadioReference lists for a site, whatever its use, kept as whole Hz from 100 kHz up to the
 * engine's ceiling, ascending and each once, with no cap. */
void
test_site_freqs_from_record() {
    std::vector<dsd_rr_site_freq> freqs(70);
    for (size_t i = 0; i < freqs.size(); ++i) {
        DSD_MEMSET(&freqs[i], 0, sizeof freqs[i]);
        freqs[i].freq_hz = 460000000LL - static_cast<long long>(i) * 12500LL;
        freqs[i].is_control = i % 3 == 0 ? 1 : 0;
    }
    freqs[1].freq_hz = freqs[0].freq_hz; /* a repeat */
    freqs[2].freq_hz = 99999;            /* below the range */
    freqs[3].freq_hz = 2147483648LL;     /* above it */
    freqs[4].freq_hz = 100000;           /* the bounds */
    freqs[5].freq_hz = 2147483647LL;
    dsd_rr_site site;
    DSD_MEMSET(&site, 0, sizeof site);
    site.freqs = freqs.data();
    site.freq_count = freqs.size();
    const QVariantList hz = dsd_qt::rr_site_freqs_hz(site);
    expect_int("site freqs: every usable frequency once, no cap", hz.size(), 67);
    expect("site freqs: whole Hz, ascending", canonical_freqs(hz));
    expect("site freqs: the bounds kept",
           hz.value(0).toLongLong() == 100000 && hz.constLast().toLongLong() == 2147483647LL);
    site.freqs = nullptr;
    expect("site freqs: none listed is none", dsd_qt::rr_site_freqs_hz(site).isEmpty());
}

/* Whether @p freqs is a site's frequency list as the model keeps it, holding the site's start frequency @p freqMhz. */
bool
site_freqs_hold(const QVariant& freqs, const QVariant& freqMhz) {
    const QVariantList list = freqs.toList();
    const qint64 start = dsd_qt::freq_mhz_hz(freqMhz.toString());
    return !list.isEmpty() && canonical_freqs(list)
           && std::any_of(list.cbegin(), list.cend(), [start](const QVariant& hz) { return hz.toLongLong() == start; });
}

/* D8: a single-site import and each row of a per-site import carry the site's own frequencies, which differ between
 * sites, and a plan of no site carries none. */
void
test_import_carries_site_freqs() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantMap first = h.model.buildImportPlan({0}, {});
    const QVariantMap second = h.model.buildImportPlan({1}, {});
    expect("import freqs: the plan carries the site's frequencies",
           site_freqs_hold(first.value("rrSiteFreqsHz"), first.value("freqMhz")));
    expect("import freqs: each site its own", site_freqs_hold(second.value("rrSiteFreqsHz"), second.value("freqMhz"))
                                                  && first.value("rrSiteFreqsHz") != second.value("rrSiteFreqsHz"));
    expect("import freqs: as many as it lists at most",
           first.value("rrSiteFreqsHz").toList().size() <= h.model.sites().value(0).toMap().value("freqCount").toInt());
    expect("import freqs: a plan of no site names none", !h.model.buildImportPlan({}, {}).contains("rrSiteFreqsHz"));
    const QVariantMap single = h.model.performImport(first, QStringLiteral("Test System"), -1);
    expect("import freqs: the single import carries them",
           single.value("ok").toBool() && single.value("rrSiteFreqsHz") == first.value("rrSiteFreqsHz"));
    const QVariantMap batch =
        h.model.performImport(h.model.buildImportPlan({0, 1}, {{"eachSite", true}}), QStringLiteral("Test System"), -1);
    const QVariantList rows = batch.value("rows").toList();
    expect("import freqs: each batch row carries its site's",
           rows.size() == 2 && rows.value(0).toMap().value("rrSiteFreqsHz") == first.value("rrSiteFreqsHz")
               && rows.value(1).toMap().value("rrSiteFreqsHz") == second.value("rrSiteFreqsHz"));
}

/* #962: a batch preview hands QML no CSV text, and the talkgroup list is generated once whatever the site count. */
void
test_batch_preview_is_compact() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    QVariantList all;
    for (int i = 0; i < h.model.sites().size() - 1; ++i) {
        all.append(i);
    }
    const auto plan = h.model.buildImportPlan(all, {{"eachSite", true}});
    expect("all-sites batch valid", plan.value("ok").toBool());
    expect("no channel map text in the preview", !plan.contains("chanCsvText"));
    expect("no talkgroup text in the preview", !plan.contains("groupCsvText"));
    expect("no per-site plans in the preview", !plan.contains("plans"));
    const auto sites = plan.value("sites").toList();
    expect_int("a line per site", sites.size(), all.size());
    expect_int("site count", plan.value("siteCount").toInt(), all.size());
    expect("a generated talkgroup list", plan.value("groupGenerated").toBool());
    expect_int("channel maps counted", plan.value("chanMapCount").toInt(), all.size());
    bool texts = false;
    for (const auto& site : sites) {
        texts = texts || site.toMap().contains("chanCsvText") || site.toMap().contains("groupCsvText");
    }
    expect("site lines carry no CSV text", !texts);
    int simulcast = 0;
    for (const auto& site : sites) {
        simulcast += site.toMap().value("simulcast").toBool() ? 1 : 0;
    }
    expect_int("simulcast sites counted", plan.value("simulcastCount").toInt(), simulcast);
    expect_int("site ids on the picker rows", h.model.sites().value(0).toMap().value("siteId").toInt(),
               h.model.buildImportPlan({0}, {}).value("rrSiteId").toInt());
}

/* #962: only the latest preview imports; an older token names texts that are gone. */
void
test_batch_stale_token_refused() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const auto older = h.model.buildImportPlan({0, 1}, {{"eachSite", true}});
    const auto newer = h.model.buildImportPlan({0, 2}, {{"eachSite", true}});
    const int before = h.library.rowCount();
    const auto stale = h.model.performImport(older, "Test System", -1);
    expect("an older batch preview is refused", !stale.value("ok").toBool());
    expect_str("as stale state", stale.value("error").toString(), QStringLiteral("state"));
    expect_int("nothing adopted for a stale preview", h.library.rowCount(), before);
    expect("the current preview imports", h.model.performImport(newer, "Test System", -1).value("ok").toBool());

    // A newer preview of one site retires the batch too.
    const auto batch = h.model.buildImportPlan({0, 1}, {{"eachSite", true}});
    (void)h.model.buildImportPlan({0}, {});
    const int library = h.library.rowCount();
    expect("a batch preview older than a single-site one is refused",
           !h.model.performImport(batch, "Test System", -1).value("ok").toBool() && h.library.rowCount() == library);
}

/* #962 Add sites: a batch that reuses a saved list generates and adopts no talkgroup file. */
void
test_batch_reuses_a_saved_list() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const auto first = h.model.performImport(h.model.buildImportPlan({0}, {}), "Test System", -1);
    const QString saved = first.value("groupCsvPath").toString();
    expect("the card's list exists", !saved.isEmpty());
    const int groups = library_rows_of(h.library, "group");
    const int chans = library_rows_of(h.library, "chan");
    const auto plan = h.model.buildImportPlan({1, 2}, {{"eachSite", true}, {"reuseGroupPath", saved}});
    expect("reuse plan valid", plan.value("ok").toBool());
    expect("reuse is said", plan.value("groupReused").toBool() && !plan.value("groupGenerated").toBool());
    const auto result = h.model.performImport(plan, "Test System", -1);
    const auto rows = result.value("rows").toList();
    expect("reuse import succeeds", result.value("ok").toBool() && rows.size() == 2);
    for (const auto& row : rows) {
        expect_str("each new site uses the saved list", row.toMap().value("groupCsvPath").toString(), saved);
    }
    expect_int("no new group file", library_rows_of(h.library, "group"), groups);
    expect("the reused list is never an adopted path", !result.value("adoptedPaths").toList().contains(saved));
    expect("discarding the batch keeps the reused list",
           h.model.discardImport(result.value("adoptedPaths").toStringList()) && h.library.rowForPath(saved) >= 0);
    expect_int("discarding took the channel maps back", library_rows_of(h.library, "chan"), chans);
}

/* The P25 fixture's last site: its description and, from the record's description to its first frequency, the span the
 * fake can replace to change both (it replaces one span). Read from the fixture, so no tower is named here. */
struct FixtureSite {
    QString descr;
    QByteArray span;
    QByteArray freq;
};

FixtureSite
last_fixture_site() {
    Harness plain;
    plain.model.loadSystem(6673);
    pump(plain.model);
    FixtureSite site;
    site.descr = plain.model.sites().value(plain.model.sites().size() - 1).toMap().value("descr").toString();
    const QByteArray xml = read_fixture(QStringLiteral("trs_sites_p25.xml"));
    const QByteArray name = ">" + site.descr.toUtf8() + "<";
    const QByteArray freqTag("<freq xsi:type=\"xsd:decimal\">");
    const qsizetype from = xml.indexOf(name);
    const qsizetype freqAt = from >= 0 ? xml.indexOf(freqTag, from) : -1;
    const qsizetype freqEnd = freqAt >= 0 ? xml.indexOf('<', freqAt + freqTag.size()) : -1;
    expect("the fixture's last site record", from >= 0 && freqAt > from && freqEnd > freqAt);
    if (freqEnd > freqAt && freqAt > from) {
        site.span = xml.mid(from, freqEnd - from);
        site.freq = xml.mid(freqAt + freqTag.size(), freqEnd - freqAt - freqTag.size());
    }
    return site;
}

QString
shared_id_reason() {
    return QStringLiteral("RadioReference lists another site with this site's id, so it cannot be told apart.");
}

/* The fake's rewrite that gives site @p from of system @p sid the RadioReference id of site @p to, so the two share
 * it. Both ids are read from the fixture. */
QPair<QByteArray, QByteArray>
shared_id_edit(int sid, int from, int to) {
    Harness plain;
    plain.model.loadSystem(sid);
    pump(plain.model);
    const QVariantList sites = plain.model.sites();
    const QByteArray tag("<siteId xsi:type=\"xsd:int\">");
    return {tag + QByteArray::number(sites.value(from).toMap().value("siteId").toInt()) + "<",
            tag + QByteArray::number(sites.value(to).toMap().value("siteId").toInt()) + "<"};
}

/* #962 (D10): a site that cannot be built blocks the batch and is named. */
void
test_batch_names_the_blocking_site() {
    const FixtureSite fixture = last_fixture_site();
    QByteArray noFreq = fixture.span;
    noFreq.chop(fixture.freq.size());
    noFreq += "0";

    Harness h;
    h.fake.replaceFrom = fixture.span;
    h.fake.replaceTo = noFreq;
    h.model.loadSystem(6673);
    pump(h.model);
    const int last = h.model.sites().size() - 1;
    const auto plan = h.model.buildImportPlan({0, last}, {{"eachSite", true}});
    expect("a site with no frequency blocks the batch", !plan.value("ok").toBool());
    expect_str("the blocking site is named", plan.value("blockedSite").toString(), fixture.descr);
    expect("its reason is given", !plan.value("blockedReason").toString().isEmpty());
    expect("a blocked batch is not a question", !plan.value("awaitingSelection").toBool());

    // A site with another site's RadioReference id cannot be saved as a site of its own: the batch names it before
    // any file is written.
    const QVariantList sites = h.model.sites();
    const QByteArray idTag("<siteId xsi:type=\"xsd:int\">");
    Harness twin;
    twin.fake.replaceFrom = idTag + QByteArray::number(sites.value(1).toMap().value("siteId").toInt()) + "<";
    twin.fake.replaceTo = idTag + QByteArray::number(sites.value(0).toMap().value("siteId").toInt()) + "<";
    twin.model.loadSystem(6673);
    pump(twin.model);
    const auto twins = twin.model.buildImportPlan({0, 1}, {{"eachSite", true}});
    expect("a site with another's id blocks the batch", !twins.value("ok").toBool());
    // The id names both records, so the first selected one already cannot be told apart.
    expect_str("and the first selected twin is named", twins.value("blockedSite").toString(),
               sites.value(0).toMap().value("descr").toString());
    expect_str("its reason is given", twins.value("blockedReason").toString(), shared_id_reason());
    expect("and it is no question", !twins.value("awaitingSelection").toBool());

    // A site RadioReference gives no description is named by its number.
    QByteArray noNameNoFreq = noFreq;
    noNameNoFreq.replace(">" + fixture.descr.toUtf8() + "<", "><");
    Harness unnamed;
    unnamed.fake.replaceFrom = fixture.span;
    unnamed.fake.replaceTo = std::move(noNameNoFreq);
    unnamed.model.loadSystem(6673);
    pump(unnamed.model);
    const QString number = unnamed.model.sites().value(last).toMap().value("siteNumber").toString();
    const auto noName = unnamed.model.buildImportPlan({0, last}, {{"eachSite", true}});
    expect_str("a site with no description is named by its number", noName.value("blockedSite").toString(),
               QStringLiteral("Site ") + number);
    expect("its reason is given and it is no question",
           !noName.value("blockedReason").toString().isEmpty() && !noName.value("awaitingSelection").toBool());

    // One with a frequency is imported under that name too: the rows and files take what the review showed.
    Harness labelled;
    labelled.fake.replaceFrom = ">" + fixture.descr.toUtf8() + "<";
    labelled.fake.replaceTo = QByteArrayLiteral("><");
    labelled.model.loadSystem(6673);
    pump(labelled.model);
    const auto named = labelled.model.performImport(labelled.model.buildImportPlan({0, last}, {{"eachSite", true}}),
                                                    "Test System", -1);
    const QString label = QStringLiteral("Site ") + number;
    expect_str("an unnamed site's row is named by its number",
               named.value("rows").toList().value(1).toMap().value("name").toString(),
               QStringLiteral("Test System — ") + label);
    expect_str("and its site name too", named.value("rows").toList().value(1).toMap().value("siteName").toString(),
               label);
}

/*
 * A RadioReference site id is a database key, and every later lookup (a refresh, an Update from RadioReference)
 * finds a site by it. A site whose id another listed site shares cannot be told apart from it, so it is refused
 * whichever entry point imports it; on main, importing the second twin saved the first twin's county and identity.
 */
void
test_shared_site_id_is_refused() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    Harness h;
    h.fake.replacements.append(shared_id_edit(6673, 1, 0));
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantList sites = h.model.sites();
    expect("both twins are marked",
           sites.value(0).toMap().value("idShared").toBool() && sites.value(1).toMap().value("idShared").toBool());
    expect("another site is not", !sites.value(2).toMap().value("idShared").toBool());

    const auto single = h.model.buildImportPlan({1}, {});
    expect("the second twin alone is refused", !single.value("ok").toBool());
    expect_str("with the reason", single.value("blockedReason").toString(), shared_id_reason());
    expect("which is no question", !single.value("awaitingSelection").toBool());
    expect("and it imports nothing", !h.model.performImport(single, "Test System", -1).value("ok").toBool());
    expect_int("no file was adopted", h.library.rowCount(), 0);

    const auto batch = h.model.buildImportPlan({1}, {{"eachSite", true}});
    expect("the second twin as a site of its own is refused", !batch.value("ok").toBool());
    expect_str("and named", batch.value("blockedSite").toString(), sites.value(1).toMap().value("descr").toString());
    expect_str("with the reason", batch.value("blockedReason").toString(), shared_id_reason());

    const auto other = h.model.buildImportPlan({2}, {});
    expect("a site with an id of its own still imports", other.value("ok").toBool());

    // Every chosen repeater is recorded, so a conventional twin is refused the same way. The fixture's first two
    // repeaters are in different counties on different frequencies, so importing the second under the first's id
    // would save the wrong county.
    Harness conv;
    conv.fake.replacements.append(shared_id_edit(9340, 1, 0));
    conv.model.loadSystem(9340);
    pump(conv.model);
    const auto repeater = conv.model.buildImportPlan({1}, {});
    expect("the second repeater twin is refused", !repeater.value("ok").toBool());
    expect_str("with the reason", repeater.value("blockedReason").toString(), shared_id_reason());
    expect("so are both twins together", !conv.model.buildImportPlan({0, 1}, {}).value("ok").toBool());
    expect("another repeater still imports", conv.model.buildImportPlan({2}, {}).value("ok").toBool());
}

/* An id of 0 or less is no id: no twin of another id-less site, never looked up, so the row names no site and the
 * channel map, which records it as it is, is refused a refresh instead of being rebuilt from fewer sites. The import
 * still takes the site's county, read from the record it used. */
void
test_site_id_zero_is_never_looked_up() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    const QByteArray tag("<siteId xsi:type=\"xsd:int\">");
    const auto edit = shared_id_edit(6673, 0, 0);
    Harness h;
    h.fake.replacements.append({edit.first, tag + "0<"});
    h.model.loadSystem(6673);
    pump(h.model);
    expect("an id-less site is no twin", !h.model.sites().value(0).toMap().value("idShared").toBool());
    const auto plan = h.model.buildImportPlan({0}, {});
    expect("an id-less site imports", plan.value("ok").toBool());
    expect_str("its site id is recorded as it is", plan.value("siteIds").toString(), QStringLiteral("0"));
    expect_int("and the row names no site", plan.value("rrSiteId").toInt(), 0);
    {
        Harness plain;
        plain.model.loadSystem(6673);
        pump(plain.model);
        const QVariantMap place = plain.model.buildImportPlan({0}, {}).value("place").toMap();
        expect("the site keeps its county", !place.isEmpty() && plan.value("place").toMap() == place);
    }
    const auto result = h.model.performImport(plan, "Test System", -1);
    expect("the import succeeds", result.value("ok").toBool());
    const int chanRow = row_of_type(h.library, QStringLiteral("chan"));
    expect("its channel map is in the library", chanRow >= 0);
    expect_str("and records the id as it is", h.library.get(chanRow).value("rrSiteIds").toString(),
               QStringLiteral("0"));
    const int calls = h.fake.calls;
    expect("its channel map is refused a refresh", !h.model.refreshRow(chanRow));
    expect_str(
        "which says why", h.model.errorText(),
        QStringLiteral("This channel map includes a site RadioReference gives no id, so it cannot be refreshed."));
    expect_int("before any request", h.fake.calls, calls);

    // A conventional map of two repeaters, the second without an id: rebuilt from the first alone, the second's
    // channels would be lost, so the refresh is refused too.
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    Harness conv;
    conv.fake.replacements.append({shared_id_edit(12244, 1, 1).first, tag + "0<"});
    conv.model.loadSystem(12244);
    pump(conv.model);
    const auto repeaters = conv.model.buildImportPlan({0, 1}, {});
    const QStringList recorded = repeaters.value("siteIds").toString().split(QLatin1Char(','));
    expect("both repeaters recorded, the second as 0",
           recorded.size() == 2 && recorded.value(1) == QStringLiteral("0") && recorded.value(0).toInt() > 0);
    expect("the repeaters import", conv.model.performImport(repeaters, "Test System", -1).value("ok").toBool());
    const int mapRow = row_of_type(conv.library, QStringLiteral("chan"));
    const int before = conv.fake.calls;
    expect("the repeaters' map is refused a refresh", mapRow >= 0 && !conv.model.refreshRow(mapRow));
    expect_str(
        "which says why", conv.model.errorText(),
        QStringLiteral("This channel map includes a site RadioReference gives no id, so it cannot be refreshed."));
    expect_int("before any request", conv.fake.calls, before);

    // A damaged index whose list holds a NUL ("<id>\\u0000,900009") is no complete list: the C check would stop at the
    // NUL and pass the first id alone.
    const QString store = dsd_qt::json_store_path(QStringLiteral("imported_files.json"));
    QByteArray index;
    {
        QFile file(store);
        expect("damaged: the index reads", file.open(QIODevice::ReadOnly));
        index = file.readAll();
    }
    const QByteArray recordedIds = "\"" + repeaters.value("siteIds").toString().toUtf8() + "\"";
    const QByteArray damagedIds = "\"" + recorded.value(0).toUtf8() + "\\u0000,900009\"";
    expect("damaged: the list is in the index", index.contains(recordedIds));
    index.replace(recordedIds, damagedIds);
    {
        QFile file(store);
        expect("damaged: the index is rewritten",
               file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(index) == index.size());
    }
    Harness damaged;
    damaged.model.loadSystem(12244);
    pump(damaged.model);
    const int damagedRow = row_of_type(damaged.library, QStringLiteral("chan"));
    expect("damaged: the list keeps its NUL",
           damagedRow >= 0 && damaged.library.get(damagedRow).value("rrSiteIds").toString().contains(QChar(u'\0')));
    const int damagedCalls = damaged.fake.calls;
    expect("damaged: the map is refused a refresh", damagedRow >= 0 && !damaged.model.refreshRow(damagedRow));
    expect_str(
        "damaged: which says why", damaged.model.errorText(),
        QStringLiteral("This channel map includes a site RadioReference gives no id, so it cannot be refreshed."));
    expect_int("damaged: before any request", damaged.fake.calls, damagedCalls);
}

/* A single import takes its site's id, name and position from the site the builder took, past an invalid index. */
void
test_single_import_skips_an_invalid_leading_index() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantMap site = h.model.sites().value(2).toMap();
    const QVariantMap direct = h.model.buildImportPlan({2}, {});
    for (const QVariantList& selection : {QVariantList{-1, 2}, QVariantList{h.model.sites().size(), 2}}) {
        const QVariantMap plan = h.model.buildImportPlan(selection, {});
        expect("the valid site is imported", plan.value("ok").toBool());
        expect_int("with its id", plan.value("rrSiteId").toInt(), site.value("siteId").toInt());
        expect_str("its name", plan.value("siteName").toString(), site.value("descr").toString());
        expect("and its position",
               plan.value("hasSitePos").toBool() == direct.value("hasSitePos").toBool()
                   && qAbs(plan.value("siteLat").toDouble() - direct.value("siteLat").toDouble()) < 1e-9
                   && qAbs(plan.value("siteLon").toDouble() - direct.value("siteLon").toDouble()) < 1e-9);
    }
}

/* A channel map imported while its id was unique is not refreshed once RadioReference lists a second site with it. */
void
test_refresh_refused_when_its_id_turned_shared() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    // The first record takes the imported site's id, so a first match would rebuild the map from the other tower.
    const auto edit = shared_id_edit(6673, 0, 1);
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    expect("the import succeeds",
           h.model.performImport(h.model.buildImportPlan({1}, {}), "Test System", -1).value("ok").toBool());
    const int chanRow = row_of_type(h.library, QStringLiteral("chan"));
    expect("a channel map row exists", chanRow >= 0);
    if (chanRow < 0) {
        return;
    }
    const QString path = h.library.get(chanRow).value(QStringLiteral("path")).toString();
    const QByteArray before = read_stored(path);
    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });

    h.fake.replacements.append(edit);
    expect("the refresh starts", h.model.refreshRow(chanRow));
    pump(h.model);
    expect("the refresh is refused", !finished.value(QStringLiteral("ok")).toBool());
    expect_str("and says why", h.model.errorText(),
               QStringLiteral("RadioReference now lists more than one site with this file's id, so it was not "
                              "refreshed."));
    expect("the stored file is untouched", read_stored(path) == before);

    // The same file refreshes again once the id names one site.
    h.fake.replacements.clear();
    finished.clear();
    expect("the second refresh starts", h.model.refreshRow(chanRow));
    pump(h.model);
    expect("a unique id still refreshes", finished.value(QStringLiteral("ok")).toBool());
}

/* Add sites on a card that holds an id from before RadioReference listed it twice: both twins read as not told apart,
 * not Saved, and neither Select all nor the counts take them. */
void
test_add_sites_shows_shared_ids_apart() {
    Harness h;
    h.fake.replacements.append(shared_id_edit(6673, 1, 0));
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    QQmlEngine engine;
    engine.rootContext()->setContextProperty("radioReference", &h.model);
    dsd_qt::RrSavedPassword savedPassword(&h.host, &h.model, &h.prefs); /* a host that keeps none */
    engine.rootContext()->setContextProperty("rrSavedPassword", &savedPassword);
    engine.rootContext()->setContextProperty("prefs", &h.prefs);
    engine.rootContext()->setContextProperty("decoderHost", &h.host);
    dsd_qt::TextOrder textOrder;
    engine.rootContext()->setContextProperty("textOrder", &textOrder);
    QQmlComponent component(&engine, QUrl::fromLocalFile(QStringLiteral(DSD_QML_UI_DIR "/RadioReferenceScreen.qml")));
    std::unique_ptr<QObject> screen(component.create());
    expect("shared ids: production screen loads", screen != nullptr);
    if (!screen) {
        return;
    }
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantList sites = h.model.sites();
    const int sharedId = sites.value(0).toMap().value("siteId").toInt();
    auto target = [](const QVariantList& ids) {
        return QVariantMap{{"leadUid", "lead"},      {"rrSid", 6673},       {"groupKey", "6673"},
                           {"title", "Test System"}, {"savedSiteIds", ids}, {"reuseGroupPath", ""},
                           {"reuseName", ""}};
    };
    screen->setProperty("addTarget", target({sharedId}));
    QMetaObject::invokeMethod(screen.get(), "refreshPlan");
    auto call = [&](const char* name, int index) {
        QVariant out;
        QMetaObject::invokeMethod(screen.get(), name, Q_RETURN_ARG(QVariant, out), Q_ARG(QVariant, index));
        return out.toBool();
    };
    expect("shared ids: neither twin is Saved", !call("siteSaved", 0) && !call("siteSaved", 1));
    expect("shared ids: both are not told apart", call("siteShared", 0) && call("siteShared", 1));
    expect("shared ids: another site is offered", !call("siteUnavailable", 2));
    const int offered = sites.size() - 2;
    expect_int("shared ids: the twins are not counted", screen->property("eligibleSites").toInt(), offered);
    QMetaObject::invokeMethod(screen.get(), "toggleSite", Q_ARG(QVariant, 1));
    expect("shared ids: a twin takes no tap", screen->property("selectedSites").toList().isEmpty());
    QMetaObject::invokeMethod(screen.get(), "selectShown");
    const QVariantList picked = screen->property("selectedSites").toList();
    expect_int("shared ids: Select all leaves the twins out", picked.size(), offered);
    expect("shared ids: neither twin is picked", !picked.contains(0) && !picked.contains(1));
    QVariant text;
    QMetaObject::invokeMethod(screen.get(), "selectionText", Q_RETURN_ARG(QVariant, text));
    expect("shared ids: the count line counts the offered sites",
           text.toString().startsWith(QStringLiteral("%1 new sites selected.").arg(offered)));

    // Every other site on the card: nothing is offered, and the line does not claim every site is saved.
    QVariantList others;
    for (int i = 2; i < sites.size(); i++) {
        others.append(sites.value(i).toMap().value("siteId"));
    }
    screen->setProperty("selectedSites", QVariantList());
    screen->setProperty("addTarget", target(others));
    QMetaObject::invokeMethod(screen.get(), "refreshPlan");
    expect_int("shared ids: nothing left to offer", screen->property("eligibleSites").toInt(), 0);
    QMetaObject::invokeMethod(screen.get(), "selectionText", Q_RETURN_ARG(QVariant, text));
    expect_str("shared ids: the line says none can be added", text.toString(),
               QStringLiteral("No other site RadioReference lists for this system can be added."));
    const auto plan = screen->property("plan").toMap();
    expect("shared ids: and asks for no selection",
           plan.value("blockedReason").toString().isEmpty() && !plan.value("ok").toBool());
}

void
test_site_import_without_coverage() {
    for (const auto& replacement : {QByteArray(), QByteArray("<range xsi:nil=\"true\"/>")}) {
        Harness h;
        h.fake.replaceFrom = "<range xsi:type=\"xsd:decimal\">20</range>";
        h.fake.replaceTo = replacement;
        h.model.loadSystem(6673);
        pump(h.model);
        const auto plan = h.model.buildImportPlan({0}, {});
        const auto imported = h.model.performImport(plan, "Site without coverage", -1);
        expect("missing coverage still imports", imported.value("ok").toBool());
        expect("missing coverage preserves position", imported.value("hasSitePos").toBool());
        expect("missing coverage preserves exact coordinates",
               qAbs(imported.value("siteLat").toDouble() - 41.65503) < 1e-8
                   && qAbs(imported.value("siteLon").toDouble() + 91.60244) < 1e-8);
    }
}

void
test_mixed_simulcast_qml_plan() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const auto sites = h.model.sites();
    int ordinary = -1, simulcast = -1;
    for (int i = 0; i < sites.size(); ++i) {
        if (sites[i].toMap().value("simulcast").toBool()) {
            simulcast = i;
        } else {
            ordinary = i;
        }
    }
    expect("fixture has ordinary and simulcast sites", ordinary >= 0 && simulcast >= 0);
    // The app's own registration (qt_ui.cpp): the screen's controls import DsdNeo for it.
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    QQmlEngine engine;
    engine.rootContext()->setContextProperty("radioReference", &h.model);
    dsd_qt::RrSavedPassword savedPassword(&h.host, &h.model, &h.prefs); /* a host that keeps none */
    engine.rootContext()->setContextProperty("rrSavedPassword", &savedPassword);
    engine.rootContext()->setContextProperty("prefs", &h.prefs);
    engine.rootContext()->setContextProperty("decoderHost", &h.host);
    QQmlComponent component(&engine, QUrl::fromLocalFile(QStringLiteral(DSD_QML_UI_DIR "/RadioReferenceScreen.qml")));
    std::unique_ptr<QObject> screen(component.create());
    expect("production RadioReference screen loads", screen != nullptr);
    if (!screen) {
        return;
    }
    for (const QVariantList& selection : {QVariantList{ordinary, simulcast}, QVariantList{simulcast, ordinary}}) {
        screen->setProperty("selectedSites", selection);
        QMetaObject::invokeMethod(screen.get(), "refreshPlan");
        const auto plan = screen->property("plan").toMap();
        const auto plans = plan.value("sites").toList();
        expect("mixed per-site QML plan valid", plan.value("ok").toBool() && plans.size() == 2);
        for (int i = 0; i < plans.size(); ++i) {
            const auto flag = plans[i].toMap().value("decodeFlag").toString();
            const bool expected = sites[selection[i].toInt()].toMap().value("simulcast").toBool();
            expect("QML batch preserves each site's recorded modulation",
                   flag.contains("-mq") == expected && flag.contains("-ft") != expected);
        }
    }
}

/* #962 (D1, D10): the production screen over the live model. Select all picks every site, the batch preview counts
 * its files and the simulcast sites, and the simulcast choice forces every site or follows each record again. */
void
test_batch_screen_with_live_model() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    QQmlEngine engine;
    engine.rootContext()->setContextProperty("radioReference", &h.model);
    dsd_qt::RrSavedPassword savedPassword(&h.host, &h.model, &h.prefs); /* a host that keeps none */
    engine.rootContext()->setContextProperty("rrSavedPassword", &savedPassword);
    engine.rootContext()->setContextProperty("prefs", &h.prefs);
    engine.rootContext()->setContextProperty("decoderHost", &h.host);
    dsd_qt::TextOrder textOrder;
    engine.rootContext()->setContextProperty("textOrder", &textOrder);
    QQmlComponent component(&engine, QUrl::fromLocalFile(QStringLiteral(DSD_QML_UI_DIR "/RadioReferenceScreen.qml")));
    std::unique_ptr<QObject> screen(component.create());
    expect("batch: production screen loads", screen != nullptr);
    if (!screen) {
        return;
    }
    const int sites = h.model.sites().size();
    QMetaObject::invokeMethod(screen.get(), "selectShown");
    auto plan = screen->property("plan").toMap();
    expect("batch: Select all picks every site", screen->property("selectedSites").toList().size() == sites);
    expect("batch: one system per site", screen->property("eachSite").toBool() && plan.value("batch").toBool());
    expect_int("batch: every site in the preview", plan.value("siteCount").toInt(), sites);
    QObject* choice = screen->findChild<QObject*>(QStringLiteral("radioReferenceSimulcastChoice"));
    QObject* toggle = screen->findChild<QObject*>(QStringLiteral("radioReferenceSimulcastRow"));
    expect("batch: the simulcast choice replaces the toggle", choice != nullptr && toggle != nullptr
                                                                  && choice->property("visible").toBool()
                                                                  && !toggle->property("visible").toBool());
    if (choice != nullptr) {
        expect_str("batch: follows each record", choice->property("title").toString(),
                   QStringLiteral("Follow each site's record"));
        expect("batch: the simulcast sites are counted",
               choice->property("subtitle")
                   .toString()
                   .startsWith(QString::number(plan.value("simulcastCount").toInt()) + QStringLiteral(" of ")));
    }
    auto flagsWith = [&](const char* flag) {
        int count = 0;
        for (const auto& site : screen->property("plan").toMap().value("sites").toList()) {
            count += site.toMap().value("decodeFlag").toString().contains(QLatin1String(flag)) ? 1 : 0;
        }
        return count;
    };
    const int recordSimulcast = plan.value("simulcastCount").toInt();
    expect("batch: the fixture mixes simulcast and standard sites", recordSimulcast > 0 && recordSimulcast < sites);
    expect_int("batch: each site follows its record", flagsWith("-mq"), recordSimulcast);
    screen->setProperty("simulcastOverride", 1);
    expect_int("batch: simulcast at every site", flagsWith("-mq"), sites);
    screen->setProperty("simulcastOverride", 0);
    expect_int("batch: standard P25 at every site", flagsWith("-mq"), 0);
    screen->setProperty("simulcastOverride", -1);
    expect_int("batch: back to each record", flagsWith("-mq"), recordSimulcast);
    QVariant files;
    QMetaObject::invokeMethod(screen.get(), "batchFilesText", Q_RETURN_ARG(QVariant, files), Q_ARG(QVariant, false));
    expect_str("batch: the files are counted", files.toString(),
               QStringLiteral("Generates: %1 channel maps · 1 talkgroup list for every site").arg(sites));
    QVariant review;
    QMetaObject::invokeMethod(screen.get(), "reviewText", Q_RETURN_ARG(QVariant, review));
    expect("batch: the review says what is saved",
           review.toString().endsWith(QStringLiteral("Saves %1 systems on one card.").arg(sites)));
    QMetaObject::invokeMethod(screen.get(), "clearSelection");
    expect("batch: Clear empties the selection", screen->property("selectedSites").toList().isEmpty());

    // Add sites with every site already on the card: nothing to select and no prompt to select one.
    QVariantList allIds;
    for (const auto& site : h.model.sites()) {
        allIds.append(site.toMap().value("siteId"));
    }
    screen->setProperty("addTarget", QVariantMap{{"leadUid", "lead"},
                                                 {"rrSid", 6673},
                                                 {"groupKey", "6673"},
                                                 {"title", "Test System"},
                                                 {"savedSiteIds", allIds},
                                                 {"reuseGroupPath", ""},
                                                 {"reuseName", ""}});
    QMetaObject::invokeMethod(screen.get(), "refreshPlan");
    const auto allSaved = screen->property("plan").toMap();
    expect("batch: every site saved asks for no selection",
           allSaved.value("blockedReason").toString().isEmpty() && !allSaved.value("ok").toBool());
}

/* #962 Add sites on a system with one site not yet on the card: the screen ticks it as the system loads and the preview
 * of that site is ready to review at once. */
void
test_add_sites_lone_site_preview() {
    Harness h;
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    QQmlEngine engine;
    engine.rootContext()->setContextProperty("radioReference", &h.model);
    dsd_qt::RrSavedPassword savedPassword(&h.host, &h.model, &h.prefs); /* a host that keeps none */
    engine.rootContext()->setContextProperty("rrSavedPassword", &savedPassword);
    engine.rootContext()->setContextProperty("prefs", &h.prefs);
    engine.rootContext()->setContextProperty("decoderHost", &h.host);
    dsd_qt::TextOrder textOrder;
    engine.rootContext()->setContextProperty("textOrder", &textOrder);
    QQmlComponent component(&engine, QUrl::fromLocalFile(QStringLiteral(DSD_QML_UI_DIR "/RadioReferenceScreen.qml")));
    std::unique_ptr<QObject> screen(component.create());
    expect("lone: production screen loads", screen != nullptr);
    if (!screen) {
        return;
    }
    screen->setProperty("addTarget", QVariantMap{{"leadUid", "lead"},
                                                 {"rrSid", 12574},
                                                 {"groupKey", "12574"},
                                                 {"title", "Cap+"},
                                                 {"savedSiteIds", QVariantList{999999}},
                                                 {"reuseGroupPath", ""},
                                                 {"reuseName", ""}});
    h.model.loadSystem(12574);
    pump(h.model);
    expect_int("lone: the one site is ticked", screen->property("selectedSites").toList().size(), 1);
    const auto plan = screen->property("plan").toMap();
    expect("lone: its preview is ready", plan.value("ok").toBool() && plan.value("batch").toBool());
}

/** @brief The ids of a place list (`states` by stid, `counties` by ctid), in order. */
QList<int>
place_ids(const QVariantMap& place, const char* list, const char* id) {
    QList<int> out;
    for (const QVariant& entry : place.value(QLatin1String(list)).toList()) {
        out.append(entry.toMap().value(QLatin1String(id)).toInt());
    }
    return out;
}

QList<int>
place_candidates(const QVariantMap& place) {
    QList<int> out;
    for (const QVariant& stid : place.value(QStringLiteral("candidateStates")).toList()) {
        out.append(stid.toInt());
    }
    return out;
}

/* A per-site import keeps the place RadioReference already sent: the site's county (TrsSite.siteCtid) and the
 * system's states (Trs.sState) as candidates only. SARA spans three states, so the Johnson County site has no state
 * until a name lookup links its county; nothing is named yet. */
void
test_per_site_import_carries_its_place() {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan({0, 1}, {{"eachSite", true}});
    expect_int("place: two sites in the batch", plan.value("sites").toList().size(), 2);
    const QVariantMap johnson = h.model.buildImportPlan({0}, {}).value("place").toMap();
    expect("place: Johnson county only", place_ids(johnson, "counties", "ctid") == QList<int>{836});
    expect("place: SARA's three states are candidates", place_candidates(johnson) == (QList<int>{19, 17, 46}));
    expect("place: no state before the county is linked", place_ids(johnson, "states", "stid").isEmpty());
    expect("place: no county name yet",
           !johnson.value("counties").toList().value(0).toMap().contains(QStringLiteral("name")));
    expect("place: the Linn site has its own county",
           place_ids(h.model.buildImportPlan({1}, {}).value("place").toMap(), "counties", "ctid") == QList<int>{841});

    const QVariantMap result =
        h.model.performImport(h.model.buildImportPlan({0, 1}, {{"eachSite", true}}), "Test System", -1);
    const QVariantList rows = result.value("rows").toList();
    expect_int("place: batch rows", rows.size(), 2);
    if (rows.size() == 2) {
        expect("place: the batch row carries its place", rows[0].toMap().value("place").toMap() == johnson);
        expect("place: each batch row its own county",
               place_ids(rows[1].toMap().value("place").toMap(), "counties", "ctid") == QList<int>{841});
    }

    const QVariantMap single = h.model.buildImportPlan({0}, {});
    const QVariantMap imported = h.model.performImport(single, "SARA Johnson", -1);
    expect("place: a single import's result carries the place", imported.value("place").toMap() == johnson);
}

/* A system in one state is placed in that state at once; there is nothing to choose between. */
void
test_single_state_import_has_its_state() {
    Harness h;
    h.model.loadSystem(12574);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan({0}, {});
    const QVariantMap place = plan.value("place").toMap();
    expect("single state: the state at once", place_ids(place, "states", "stid") == QList<int>{19});
    expect("single state: the candidate", place_candidates(place) == QList<int>{19});
    expect("single state: the site's county", place_ids(place, "counties", "ctid") == QList<int>{841});
    expect("single state: carried through the import",
           h.model.performImport(plan, "Cap+", -1).value("place").toMap() == place);
}

/* A conventional scan list keeps the counties of the repeaters chosen, not every county the system lists. With no
 * file to write (the plan's texts removed, as QML may hand back) the place still arrives. */
void
test_conventional_import_counties_of_the_chosen_repeaters() {
    Harness h;
    h.model.loadSystem(9340);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan({0, 1}, {});
    const QVariantMap place = plan.value("place").toMap();
    expect("conventional: the two repeaters' counties", place_ids(place, "counties", "ctid") == (QList<int>{809, 795}));
    expect("conventional: the one state", place_ids(place, "states", "stid") == QList<int>{19});
    expect("conventional: no RadioReference site id", !plan.contains("rrSiteId"));

    QVariantMap noFiles = plan;
    noFiles.insert("groupCsvText", QString());
    noFiles.insert("chanCsvText", QString());
    const QVariantMap result = h.model.performImport(noFiles, "Repeaters", -1);
    expect("conventional: an import with no files succeeds", result.value("ok").toBool());
    expect("conventional: no file was written", !result.contains("chanCsvPath") && !result.contains("groupCsvPath"));
    expect("conventional: the place arrives without files", result.value("place").toMap() == place);
}

/* A site RadioReference sends no county or state for still answers where it is: nowhere. Its plan and its import
 * result carry an empty place, so a re-import onto a saved row of another site, at the same frequency and decode and
 * with no file, clears that site's place instead of keeping it under the new site. */
void
test_import_without_place_ids_carries_an_empty_place() {
    Harness h;
    h.fake.replacements = {
        {"<siteCtid xsi:type=\"xsd:int\">841</siteCtid>", "<siteCtid xsi:type=\"xsd:int\">0</siteCtid>"},
        {"tns:stid[1]\"><item xsi:type=\"tns:stid\"><stid xsi:type=\"xsd:int\">19</stid></item>", "tns:stid[0]\">"},
    };
    h.model.loadSystem(12574);
    pump(h.model);
    QVariantMap plan = h.model.buildImportPlan({0}, {});
    expect("no place ids: the plan is ok", plan.value("ok").toBool());
    expect("no place ids: the plan says so", plan.contains("place")
                                                 && plan.value("place").typeId() == QMetaType::QVariantMap
                                                 && plan.value("place").toMap().isEmpty());
    plan.insert("groupCsvText", QString());
    plan.insert("chanCsvText", QString());
    const QVariantMap result = h.model.performImport(plan, "Cap+", -1);
    expect("no place ids: a file-free import succeeds", result.value("ok").toBool());
    expect("no place ids: with its own site", result.value("rrSiteId").toInt() > 0);
    expect("no place ids: the result carries the empty place",
           result.contains("place") && result.value("place").typeId() == QMetaType::QVariantMap
               && result.value("place").toMap().isEmpty());
}

/* The system's states are announced once its load completes, on a signal of their own: systemChanged() keeps
 * meaning the loaded system changed. */
void
test_system_place_ids_are_announced() {
    Harness h;
    QList<QVariantList> announced;
    int systemChanges = 0;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::systemPlaceIdsReady,
                     [&announced](const QVariantList& stids) { announced.append(stids); });
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::systemChanged, [&systemChanges]() { systemChanges++; });
    h.model.loadSystem(6673);
    pump(h.model);
    expect_int("place ids: announced once", announced.size(), 1);
    if (!announced.isEmpty()) {
        expect("place ids: SARA's states in order", announced[0] == (QVariantList{19, 17, 46}));
    }
    expect_int("place ids: the load's own systemChanged pair", systemChanges, 2);
}

void
test_import_lands_in_the_library(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);

    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("plan built", plan.value(QStringLiteral("ok")).toBool());

    const QVariantMap result = h.model.performImport(plan, QStringLiteral("SARA Network"), -1);
    expect("import ok", result.value(QStringLiteral("ok")).toBool());
    expect_int("single import site identity", result.value("rrSiteId").toInt(), 16863);
    expect("import returns a channel map path", !result.value(QStringLiteral("chanCsvPath")).toString().isEmpty());
    expect("import returns a talkgroup path", !result.value(QStringLiteral("groupCsvPath")).toString().isEmpty());
    expect_str("import carries the decode flag", result.value(QStringLiteral("decodeFlag")).toString(),
               QStringLiteral("-mq -^"));
    expect_str("import carries the start frequency", result.value(QStringLiteral("freqMhz")).toString(),
               QStringLiteral("851.05"));
    expect("import carries the trunking flag", result.value(QStringLiteral("trunking")).toBool());

    expect_int("two library rows", h.library.rowCount(), 2);
    bool sawChan = false;
    bool sawGroup = false;
    for (int row = 0; row < h.library.rowCount(); row++) {
        const QVariantMap entry = h.library.get(row);
        expect_str("provenance origin", entry.value(QStringLiteral("origin")).toString(),
                   QStringLiteral("radioreference"));
        expect_int("provenance sid", entry.value(QStringLiteral("rrSid")).toInt(), 6673);
        expect_str("provenance site ids", entry.value(QStringLiteral("rrSiteIds")).toString(), QStringLiteral("16863"));
        expect("every imported row loaded rows", entry.value(QStringLiteral("accepted")).toInt() > 0);
        expect_str("provenance kind matches the type", entry.value(QStringLiteral("rrKind")).toString(),
                   entry.value(QStringLiteral("type")).toString());
        sawChan = sawChan || entry.value(QStringLiteral("type")).toString() == QLatin1String("chan");
        sawGroup = sawGroup || entry.value(QStringLiteral("type")).toString() == QLatin1String("group");
    }
    expect("a channel map was imported", sawChan);
    expect("a talkgroup list was imported", sawGroup);

    /* Nothing may be left in staging: on Android that root is persistent
     * storage, not cache. */
    const QDir staging(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                       + QStringLiteral("/rr_staging"));
    expect("staging is empty after an import",
           !staging.exists() || staging.entryList(QDir::Files | QDir::NoDotAndDotDot).isEmpty());

    /* A blocked plan must not write anything. */
    QVariantMap blocked;
    blocked.insert(QStringLiteral("ok"), false);
    expect("a blocked plan imports nothing",
           !h.model.performImport(blocked, QStringLiteral("Nope"), -1).value(QStringLiteral("ok")).toBool());
    expect_int("a blocked plan adds no row", h.library.rowCount(), 2);
}

void
test_refresh_replaces_a_row_in_place(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;

    /* Two repeaters, because a conventional selection is exactly what a
     * single-site provenance key could not carry: a refresh driven by one would
     * shrink the scan list to one row. */
    h.model.loadSystem(12244);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0, 1}, QVariantMap());
    expect("a two-repeater plan built", plan.value(QStringLiteral("ok")).toBool());
    expect_str("the plan records the whole selection", plan.value(QStringLiteral("siteIds")).toString(),
               QStringLiteral("42099,42100"));

    expect("import ok",
           h.model.performImport(plan, QStringLiteral("Test System"), -1).value(QStringLiteral("ok")).toBool());

    const int chanRow = row_of_type(h.library, QStringLiteral("chan"));
    expect("a channel map row exists", chanRow >= 0);
    if (chanRow < 0) {
        return;
    }
    const QVariantMap before = h.library.get(chanRow);
    const QString path = before.value(QStringLiteral("path")).toString();
    /* siteId, not siteNumber: the numbers are what a user recognises but they
     * repeat within a system, so only these identify a site — and the whole
     * selection is recorded, not just the first. */
    expect_str("provenance records the site ids", before.value(QStringLiteral("rrSiteIds")).toString(),
               QStringLiteral("42099,42100"));
    const QByteArray original = read_stored(path);
    expect("the stored map carries the second repeater", original.contains("464525000"));

    int finishedRow = -2;
    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finishedRow, &finished](int row, const QVariantMap& result) {
                         finishedRow = row;
                         finished = result;
                     });

    /* RadioReference moved one of the repeaters. */
    h.fake.replaceFrom = QByteArrayLiteral("464.525");
    h.fake.replaceTo = QByteArrayLiteral("464.550");
    expect("the refresh starts", h.model.refreshRow(chanRow));
    pump(h.model);

    expect_int("the refresh reported the row it was given", finishedRow, chanRow);
    expect("the refresh succeeded", finished.value(QStringLiteral("ok")).toBool());
    /* The path is the row's identity: every saved system referencing it would
     * break if a refresh moved the file. */
    expect_str("the stored path is unchanged", h.library.get(chanRow).value(QStringLiteral("path")).toString(), path);

    const QByteArray refreshed = read_stored(path);
    expect("the refreshed map follows the database", refreshed.contains("464550000"));
    expect("the moved repeater is gone from the file", !refreshed.contains("464525000"));
    /* Both repeaters survive: matching by site id is what reproduces the
     * original selection, and a lost one would silently shorten the scan list. */
    expect("the refreshed map still carries the first repeater", refreshed.contains("451275000"));
    expect_int("the refreshed map has the same row count", row_count(QString::fromUtf8(refreshed)),
               row_count(QString::fromUtf8(original)));

    /* The destructive-refresh guard: a fetch that fails must leave the stored
     * copy byte-identical, or a fault page would destroy working local data. */
    h.fake.replaceFrom.clear();
    h.fake.serveFault = true;
    finishedRow = -2;
    finished.clear();
    expect("a refresh against a failing server still starts", h.model.refreshRow(chanRow));
    pump(h.model);
    expect_int("the failed refresh reported the row", finishedRow, chanRow);
    expect("the failed refresh reports failure", !finished.value(QStringLiteral("ok")).toBool());
    expect("a failed refresh leaves the stored file byte-identical", read_stored(path) == refreshed);
    expect_int("a failed refresh adds no row", h.library.rowCount(), 2);
    h.fake.serveFault = false;

    /* A picked file has no provenance, so there is nothing to re-fetch. */
    const int groupRow = row_of_type(h.library, QStringLiteral("group"));
    expect("a talkgroup row exists", groupRow >= 0);
    expect("a row outside the library cannot be refreshed", !h.model.refreshRow(99));
}

/**
 * @brief The library row is identified by its path, not by the index it sat at.
 *
 * A refresh waits on four network calls and the imports library stays
 * interactive throughout. Removing any earlier row shifts every later index
 * down, so completing on the index the tap recorded would rewrite a different
 * row's stored file in place - and refreshGeneratedFile() preserves the path, so
 * every saved system pointing at it would silently load the wrong system.
 */
void
test_refresh_survives_a_row_removed_mid_flight(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(12244);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0, 1}, QVariantMap());
    expect("a plan built", plan.value(QStringLiteral("ok")).toBool());
    expect("import ok",
           h.model.performImport(plan, QStringLiteral("Test System"), -1).value(QStringLiteral("ok")).toBool());

    const int chanRow = row_of_type(h.library, QStringLiteral("chan"));
    const int groupRow = row_of_type(h.library, QStringLiteral("group"));
    expect("both rows exist", chanRow >= 0 && groupRow >= 0 && chanRow != groupRow);
    if (chanRow < 0 || groupRow < 0) {
        return;
    }
    const QString chanPath = h.library.get(chanRow).value(QStringLiteral("path")).toString();

    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });

    h.fake.replaceFrom = QByteArrayLiteral("464.525");
    h.fake.replaceTo = QByteArrayLiteral("464.550");
    expect("the refresh starts", h.model.refreshRow(chanRow));
    /* The user deletes another row while the fetch is still on the wire. */
    h.library.remove(groupRow);
    pump(h.model);

    expect("the refresh still succeeded", finished.value(QStringLiteral("ok")).toBool());
    const int movedRow = row_of_type(h.library, QStringLiteral("chan"));
    expect("the channel map is still in the library", movedRow >= 0);
    if (movedRow < 0) {
        return;
    }
    expect_str("the channel map kept its path", h.library.get(movedRow).value(QStringLiteral("path")).toString(),
               chanPath);
    expect("the refreshed content landed in the right file", read_stored(chanPath).contains("464550000"));

    /* Removing the row being refreshed leaves nothing to write to, and that has
     * to be reported rather than written over whatever now sits at that index. */
    finished.clear();
    h.fake.replaceFrom.clear();
    expect("a second refresh starts", h.model.refreshRow(movedRow));
    h.library.remove(movedRow);
    pump(h.model);
    expect("a refresh of a removed row reports failure", !finished.value(QStringLiteral("ok")).toBool());
    expect_int("nothing was written back", h.library.rowCount(), 0);
}

bool
write_bytes(const QString& path, const QByteArray& bytes) {
    FILE* file = dsd_fopen_private(path.toUtf8().constData(), "wb");
    if (file == nullptr) {
        return false;
    }
    const bool written =
        fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), file) == static_cast<size_t>(bytes.size());
    return (fclose(file) == 0) && written;
}

/* Update library row @p path from the picked file @p source (Update from file), and wait for its answer. */
QVariantMap
update_from_file(dsd_qt::ImportedFilesModel& library, const QString& path, const QString& source) {
    QVariantMap answer;
    int want = -1;
    bool answered = false;
    const QMetaObject::Connection connection = QObject::connect(&library, &dsd_qt::ImportedFilesModel::importFinished,
                                                                &library, [&](int id, const QVariantMap& result) {
                                                                    if (id == want) {
                                                                        answer = result;
                                                                        answered = true;
                                                                    }
                                                                });
    const QString type = library.get(library.rowForPath(path)).value(QStringLiteral("type")).toString();
    want = library.beginImport(QUrl::fromLocalFile(source).toString(), QFileInfo(source).fileName(), type,
                               QVariantMap(), path);
    QElapsedTimer timer;
    timer.start();
    while (!answered && timer.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    QObject::disconnect(connection);
    expect("the update from a file answered", answered);
    return answer;
}

/* A file that cannot be read has no identity to hold a refresh to, so it is refused before any request with a
 * reason the user can act on, never "The file changed while it was refreshing" after four requests. Both kinds. */
void
test_refresh_of_an_unreadable_file_is_refused_at_once(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    Harness h;
    h.model.loadSystem(12244);
    pump(h.model);
    expect("unreadable: import ok", h.model
                                        .performImport(h.model.buildImportPlan(QVariantList{0, 1}, QVariantMap()),
                                                       QStringLiteral("Test System"), -1)
                                        .value(QStringLiteral("ok"))
                                        .toBool());
    for (const QString& type : {QStringLiteral("chan"), QStringLiteral("group")}) {
        const int row = row_of_type(h.library, type);
        expect("unreadable: the row exists", row >= 0);
        if (row < 0) {
            continue;
        }
        const QString path = h.library.get(row).value(QStringLiteral("path")).toString();
        expect("unreadable: the file is removed behind the library", QFile::remove(path));
        const int calls = h.fake.calls;
        expect("unreadable: the refresh is refused", !h.model.refreshRow(row));
        expect_str("unreadable: and says why", h.model.errorText(),
                   QStringLiteral("This file could not be read, so it was not refreshed. Check that it is still there "
                                  "and try again."));
        expect_int("unreadable: no request went out", h.fake.calls, calls);
        expect("unreadable: nothing is pending", !h.model.busy());
    }
}

/**
 * @brief A refresh installs nothing over a file that changed while it fetched.
 *
 * The library stays usable for the whole fetch: the row can be updated from a file, removed and its name taken by
 * another import, or its file rewritten by a running session's talkgroup edit. Each is the newer file, so the refresh
 * reports that it left the file alone and changes nothing (the screen then sends no reload).
 */
void
test_refresh_leaves_a_changed_file_alone(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(12244);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0, 1}, QVariantMap());
    QTemporaryDir fixtures;
    const QString pickedGroup = fixtures.filePath(QStringLiteral("picked-group.csv"));
    const QString pickedChan = fixtures.filePath(QStringLiteral("picked-chan.csv"));
    const QByteArray groupBytes("DEC,Mode,Name\n7001,A,Picked\n");
    const QByteArray chanBytes("channel,frequency\n1,851012500\n");
    expect("changed: fixtures", write_bytes(pickedGroup, groupBytes) && write_bytes(pickedChan, chanBytes));

    QVariantMap finished;
    int finishes = 0;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&](int, const QVariantMap& result) {
                         finished = result;
                         finishes++;
                     });
    /* A fresh import's stored path of @p type, refreshed with @p meanwhile run between the request and its reply. */
    const auto refreshAround = [&](const QString& type, const std::function<void(const QString&)>& meanwhile,
                                   bool untold = false) {
        expect("changed: import ok",
               h.model.performImport(plan, QStringLiteral("Test System"), -1).value(QStringLiteral("ok")).toBool());
        QString path;
        for (int row = h.library.rowCount() - 1; row >= 0 && path.isEmpty(); row--) {
            if (h.library.get(row).value(QStringLiteral("type")).toString() == type) {
                path = h.library.get(row).value(QStringLiteral("path")).toString();
            }
        }
        finishes = 0;
        HeldTransfers held(h.fake);
        expect("changed: the refresh starts", h.model.refreshRow(h.library.rowForPath(path)));
        meanwhile(path);
        held.release();
        pump(h.model);
        expect_int("changed: one answer", finishes, 1);
        expect("changed: reported as not refreshed",
               !finished.value(QStringLiteral("ok")).toBool()
                   && finished.value(QStringLiteral("error")) == (untold ? "untold" : "changed"));
        expect_str("changed: the reason", h.model.errorText(),
                   untold ? QFileInfo(path).fileName()
                                + QStringLiteral(" may or may not have been replaced: look at it before you use it.")
                          : QStringLiteral("The file changed while it was refreshing, so it was left as it is."));
        return path;
    };

    // Update from file while the refresh fetched: the user's bytes stay, and the file stays theirs.
    const QString updated = refreshAround(QStringLiteral("group"), [&](const QString& path) {
        expect("changed: the update lands", update_from_file(h.library, path, pickedGroup).value("ok").toBool());
    });
    expect("changed: the update's bytes stay", read_stored(updated) == groupBytes);
    expect_str("changed: the update stays the user's",
               h.library.get(h.library.rowForPath(updated)).value(QStringLiteral("origin")).toString(), QString());

    // Removed, and another file imported under its name.
    const QString reused = refreshAround(QStringLiteral("chan"), [&](const QString& path) {
        expect("changed: removed", h.library.remove(h.library.rowForPath(path)));
        const QVariantMap again = h.library.importGeneratedFile(pickedChan, QFileInfo(path).fileName(),
                                                                QStringLiteral("chan"), QVariantMap());
        expect("changed: the name is taken again", again.value(QStringLiteral("path")).toString() == path);
    });
    expect("changed: the new file's bytes stay", read_stored(reused) == chanBytes);
    expect_str("changed: the new file is the user's",
               h.library.get(h.library.rowForPath(reused)).value(QStringLiteral("origin")).toString(), QString());

    // The new file went in, that was reported as failed, and it is another one by now: nothing is said to have been kept.
    h.library.setReplaceFile([&](const QString& staged, const QString& stored) {
        expect("untold: moved",
               dsd_replace_file_with_temp(staged.toUtf8().constData(), stored.toUtf8().constData()) == 0
                   && write_bytes(stored, groupBytes));
        errno = EIO;
        return -1;
    });
    const QString uncertain = refreshAround(QStringLiteral("group"), [](const QString&) {}, true);
    expect("untold: the file stays", read_stored(uncertain) == groupBytes);
    h.library.setReplaceFile([](const QString& staged, const QString& stored) {
        return dsd_replace_file_with_temp(staged.toUtf8().constData(), stored.toUtf8().constData());
    });

    // The running session wrote a talkgroup edit into the list.
    const QByteArray edited("DEC,Mode,Name\n101,B,Edited by the session\n");
    const QString written = refreshAround(QStringLiteral("group"), [&](const QString& path) {
        expect("changed: the session writes its list", write_bytes(path, edited));
    });
    expect("changed: the session's edit stays", read_stored(written) == edited);
    expect_str("changed: the list is still from RadioReference",
               h.library.get(h.library.rowForPath(written)).value(QStringLiteral("origin")).toString(),
               QStringLiteral("radioreference"));

    // An edit that keeps the size and lands within the filesystem's timestamp resolution: one mode changed in place.
    const QString kept = refreshAround(QStringLiteral("group"), [&](const QString& path) {
        QByteArray bytes = read_stored(path);
        const qsizetype mode = bytes.indexOf(",A,");
        expect("changed: the list has a mode to change", mode >= 0);
        // The timestamp at the filesystem's own precision, put back exactly.
        const std::filesystem::path file = QFileInfo(path).filesystemFilePath();
        std::error_code error;
        const auto stamp = std::filesystem::last_write_time(file, error);
        expect("changed: the timestamp is read", !error);
        bytes[mode + 1] = 'B';
        expect("changed: rewritten in place", write_bytes(path, bytes));
        std::filesystem::last_write_time(file, stamp, error);
        expect("changed: the old timestamp is put back", !error);
    });
    expect("changed: the same-size edit stays", read_stored(kept).contains(",B,"));
}

/**
 * @brief siteNumber is not unique within a system, so a refresh cannot use it.
 *
 * The captured SARA network numbers its 35 sites 1, 1, 10, 10, 10, 10, 10, 20,
 * ... - picking "the site numbered 1" would be a coin flip between two towers on
 * different frequencies. This is what the live emulator pass surfaced.
 */
void
test_site_numbers_are_ambiguous(void) {
    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);

    const QVariantList sites = h.model.sites();
    expect("the P25 capture has many sites", sites.size() > 2);

    QSet<int> numbers;
    int duplicate_numbers = 0;
    for (const QVariant& row : sites) {
        const int number = row.toMap().value(QStringLiteral("siteNumber")).toInt();
        if (numbers.contains(number)) {
            duplicate_numbers++;
        }
        numbers.insert(number);
    }
    expect("site numbers repeat within this system", duplicate_numbers > 0);

    /* Two sites that share a number must still be told apart by what the
     * provenance records, or a refresh regenerates from the wrong tower. The
     * number itself survives only as a display field on sites(); the plan
     * deliberately no longer carries it. */
    expect("the first two sites share a number",
           sites.at(0).toMap().value(QStringLiteral("siteNumber")).toInt()
               == sites.at(1).toMap().value(QStringLiteral("siteNumber")).toInt());
    const QVariantMap first = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    const QVariantMap second = h.model.buildImportPlan(QVariantList{1}, QVariantMap());
    expect("but their recorded ids differ",
           first.value(QStringLiteral("siteIds")).toString() != second.value(QStringLiteral("siteIds")).toString());
    expect("and so do the channel maps they generate", first.value(QStringLiteral("chanCsvText")).toString()
                                                           != second.value(QStringLiteral("chanCsvText")).toString());
}

/**
 * @brief A refresh regenerates from the tower the import used, not the first one
 *        sharing its RF site number.
 *
 * Sites 0 and 1 of the captured SARA network are both numbered 1 but are
 * different towers on different frequencies. Importing site 1 and refreshing it
 * against an unchanged database must reproduce the file byte for byte; matching
 * on the number would find site 0 first and silently rewrite it with that
 * tower's map.
 */
void
test_refresh_uses_the_recorded_tower(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);

    const QVariantList sites = h.model.sites();
    expect("the capture has two sites sharing a number",
           sites.size() > 1
               && sites.at(0).toMap().value(QStringLiteral("siteNumber")).toInt()
                      == sites.at(1).toMap().value(QStringLiteral("siteNumber")).toInt());

    const QVariantMap plan = h.model.buildImportPlan(QVariantList{1}, QVariantMap());
    expect("a plan for the second tower built", plan.value(QStringLiteral("ok")).toBool());
    expect("import ok",
           h.model.performImport(plan, QStringLiteral("SARA Network"), -1).value(QStringLiteral("ok")).toBool());

    const int chanRow = row_of_type(h.library, QStringLiteral("chan"));
    expect("a channel map row exists", chanRow >= 0);
    if (chanRow < 0) {
        return;
    }
    const QString path = h.library.get(chanRow).value(QStringLiteral("path")).toString();
    const QByteArray before = read_stored(path);

    /* The two towers must actually differ, or the assertion below proves nothing. */
    expect(
        "the other tower's map is different",
        plan.value(QStringLiteral("chanCsvText")).toString()
            != h.model.buildImportPlan(QVariantList{0}, QVariantMap()).value(QStringLiteral("chanCsvText")).toString());

    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });
    expect("the refresh starts", h.model.refreshRow(chanRow));
    pump(h.model);

    expect("the refresh succeeded", finished.value(QStringLiteral("ok")).toBool());
    /* Unchanged database, unchanged tower: byte-identical. */
    expect("the refresh regenerated from the same tower", read_stored(path) == before);
}

/**
 * @brief Regression: a refresh whose talkgroups all lack a usable ID keeps the file.
 *
 * Every tgDec is pushed past UINT32_MAX. The old parser wrapped each one into a
 * different 32-bit ID and the refresh replaced the stored list with them; now
 * the writer skips them all, and the refresh keeps the stored copy and says why.
 */
void
test_refresh_keeps_a_group_list_when_no_id_is_usable(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("no-id: a plan built", plan.value(QStringLiteral("ok")).toBool());
    expect("no-id: import ok",
           h.model.performImport(plan, QStringLiteral("SARA Network"), -1).value(QStringLiteral("ok")).toBool());
    const int groupRow = row_of_type(h.library, QStringLiteral("group"));
    expect("no-id: a talkgroup row exists", groupRow >= 0);
    if (groupRow < 0) {
        return;
    }
    const QString path = h.library.get(groupRow).value(QStringLiteral("path")).toString();
    const QByteArray before = read_stored(path);

    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });
    h.fake.replaceFrom = QByteArrayLiteral("<tgDec xsi:type=\"xsd:int\">");
    h.fake.replaceTo = QByteArrayLiteral("<tgDec xsi:type=\"xsd:int\">99999999999");
    expect("no-id: the refresh starts", h.model.refreshRow(groupRow));
    pump(h.model);

    expect("no-id: the refresh reports failure", !finished.value(QStringLiteral("ok")).toBool());
    expect_str("no-id: the reason is given", h.model.errorText(),
               QStringLiteral("None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored "
                              "copy was kept."));
    expect("no-id: the stored list is byte-identical", read_stored(path) == before);
}

/**
 * @brief A talkgroup list refreshes from the system and its listening policy alone.
 *
 * Talkgroups belong to the system, so a list keeps its refresh when every site it was imported with is retired (a
 * site added later may still use it), and a list that recorded no site refreshes too. A channel map still needs its
 * own sites. Each list keeps the policy its import was given: the explicit one, or for an older row the partial-
 * encryption answer it recorded.
 */
void
test_group_refresh_follows_the_system(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(6673);
    pump(h.model);
    QMap<int, QString> expected;
    for (const int policy : {1, 2, 3}) {
        expected.insert(policy, h.model.buildImportPlan(QVariantList{0}, QVariantMap{{"encryptionPolicy", policy}})
                                    .value(QStringLiteral("groupCsvText"))
                                    .toString());
    }
    expect("system: the policies write different lists", !expected.value(1).isEmpty()
                                                             && expected.value(1) != expected.value(2)
                                                             && expected.value(2) != expected.value(3));

    QTemporaryDir fixtures;
    const QString stale = fixtures.filePath(QStringLiteral("stale-group.csv"));
    const QString staleMap = fixtures.filePath(QStringLiteral("stale-chan.csv"));
    const QByteArray mapBytes("channel,frequency\n1,851012500\n");
    expect("system: fixtures", write_bytes(stale, "DEC,Mode,Name\n1,A,Old\n") && write_bytes(staleMap, mapBytes));
    /* A row of @p kind from system 6673 that recorded the sites @p siteIds (none listed any more) and @p policy. */
    const auto adopt = [&](const QString& kind, const QString& siteIds, const QVariantMap& policy) {
        QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 6673}, {"rrKind", kind}, {"rrSiteIds", siteIds}};
        origin.insert(policy);
        const QVariantMap adopted = h.library.importGeneratedFile(
            kind == QLatin1String("chan") ? staleMap : stale, QStringLiteral("Retired %1.csv").arg(kind), kind, origin);
        expect("system: adopted", adopted.value(QStringLiteral("ok")).toBool());
        return adopted.value(QStringLiteral("path")).toString();
    };
    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });
    const auto refresh = [&](const QString& path) {
        finished.clear();
        expect("system: the refresh starts", h.model.refreshRow(h.library.rowForPath(path)));
        pump(h.model);
        return finished.value(QStringLiteral("ok")).toBool();
    };

    const struct {
        const char* what;
        QString siteIds;
        QVariantMap policy;
        int expect;
    } lists[] = {
        {"system: retired sites, policy kept enabled", QStringLiteral("900001,900002"), {{"rrEncryptionPolicy", 1}}, 1},
        {"system: retired sites, partial encryption excluded",
         QStringLiteral("900001"),
         {{"rrEncryptionPolicy", 3}},
         3},
        {"system: an older row that kept partly encrypted talkgroups",
         QStringLiteral("900001"),
         {{"rrPartialEnc", false}},
         2},
        {"system: an older row that blocked them", QStringLiteral("900001"), {{"rrPartialEnc", true}}, 3},
        {"system: no site recorded", QString(), {{"rrEncryptionPolicy", 2}}, 2},
    };

    for (const auto& list : lists) {
        const QString path = adopt(QStringLiteral("group"), list.siteIds, list.policy);
        expect(list.what, refresh(path) && read_stored(path) == expected.value(list.expect).toUtf8());
    }

    // A channel map whose sites are all retired keeps its bytes and says why.
    const QString map = adopt(QStringLiteral("chan"), QStringLiteral("900001"), {{"rrEncryptionPolicy", 3}});
    expect("system: a retired channel map is not refreshed", !refresh(map) && read_stored(map) == mapBytes);
    expect_str("system: and says why", h.model.errorText(),
               QStringLiteral("RadioReference no longer lists the site this file was built from."));

    // No talkgroup with a usable ID: the stored list is kept.
    const QString kept = adopt(QStringLiteral("group"), QStringLiteral("900001"), {{"rrEncryptionPolicy", 3}});
    const QByteArray before = read_stored(kept);
    h.fake.replaceFrom = QByteArrayLiteral("<tgDec xsi:type=\"xsd:int\">");
    h.fake.replaceTo = QByteArrayLiteral("<tgDec xsi:type=\"xsd:int\">99999999999");
    expect("system: nothing writable is not refreshed", !refresh(kept) && read_stored(kept) == before);
    expect_str("system: and keeps the list", h.model.errorText(),
               QStringLiteral("None of the talkgroups RadioReference lists has an ID dsd-neo can use, so the stored "
                              "copy was kept."));

    // A row that does not say which kind of file it is, or says another kind than it is, is not refreshed: the kind
    // picks which file's text replaces it.
    for (const QVariantMap& origin :
         {QVariantMap{{"origin", "radioreference"}, {"rrSid", 6673}},
          QVariantMap{{"origin", "radioreference"}, {"rrSid", 6673}, {"rrKind", "chan"}, {"rrSiteIds", "900001"}}}) {
        const QVariantMap unknown =
            h.library.importGeneratedFile(stale, QStringLiteral("Unknown kind.csv"), QStringLiteral("group"), origin);
        expect("system: a row of unknown kind is adopted", unknown.value("ok").toBool());
        const int unknownRow = h.library.rowForPath(unknown.value("path").toString());
        expect("system: a row of unknown kind is not refreshed", !h.model.refreshRow(unknownRow));
    }

    // A system whose type no longer resolves has no ID limit to write the list to: the stored list is kept.
    const QString unresolved = adopt(QStringLiteral("group"), QStringLiteral("900001"), {{"rrEncryptionPolicy", 1}});
    const QByteArray stored = read_stored(unresolved);
    // The system's type number, from its name to its type in the details record (read from the fixture), made one
    // RadioReference has no type for.
    const QByteArray details = read_fixture(QStringLiteral("trs_details_p25.xml"));
    const qsizetype nameAt = details.indexOf("<sName");
    const qsizetype typeEnd = details.indexOf("</sType>", nameAt);
    expect("system: the details record", nameAt >= 0 && typeEnd > nameAt);
    h.fake.replaceFrom = details.mid(nameAt, typeEnd - nameAt);
    h.fake.replaceTo = h.fake.replaceFrom.left(h.fake.replaceFrom.lastIndexOf('>') + 1) + "999";
    expect("system: an unresolved type is not refreshed", !refresh(unresolved) && read_stored(unresolved) == stored);
    expect_str("system: and says why", h.model.errorText(),
               QStringLiteral("RadioReference did not say what kind of system this is now, so the stored copy was "
                              "kept."));
    h.fake.replaceFrom.clear();
}

/**
 * @brief A TETRA system's group-only refresh succeeds (new feature).
 *
 * TETRA has no channel map, so its only file is the talkgroup list, and the
 * refresh regenerates it through the TETRA-aware writer.
 */
void
test_refresh_of_a_tetra_group_list(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    Harness h;
    h.model.loadSystem(10880);
    pump(h.model);
    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("tetra: a plan built", plan.value(QStringLiteral("ok")).toBool());
    expect("tetra: no channel map", plan.value(QStringLiteral("chanCsvText")).toString().isEmpty());
    expect("tetra: a group list",
           plan.value(QStringLiteral("groupCsvText")).toString().contains(QStringLiteral("\n1017000,A,Tow 1017000")));
    expect("tetra: import ok",
           h.model.performImport(plan, QStringLiteral("Kordia KorKor"), -1).value(QStringLiteral("ok")).toBool());
    expect_int("tetra: one row, the group list", h.library.rowCount(), 1);
    const int groupRow = row_of_type(h.library, QStringLiteral("group"));
    expect("tetra: the row is a talkgroup list", groupRow >= 0);
    if (groupRow < 0) {
        return;
    }
    const QString path = h.library.get(groupRow).value(QStringLiteral("path")).toString();

    QVariantMap finished;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::refreshFinished, &h.model,
                     [&finished](int, const QVariantMap& result) { finished = result; });
    h.fake.replaceFrom = QByteArrayLiteral("Tow 1017000");
    h.fake.replaceTo = QByteArrayLiteral("Tow Renamed");
    expect("tetra: the refresh starts", h.model.refreshRow(groupRow));
    pump(h.model);

    expect("tetra: the refresh succeeded", finished.value(QStringLiteral("ok")).toBool());
    const QByteArray refreshed = read_stored(path);
    expect("tetra: the refreshed list follows the database", refreshed.contains("\n1017000,A,Tow Renamed"));
    expect("tetra: the old name is gone", !refreshed.contains("Tow 1017000"));
}

/** @brief The talkgroup sample row whose ID is @p dec, or an empty map. */
QVariantMap
sample_row(const QVariantMap& summary, qulonglong dec) {
    for (const QVariant& value : summary.value(QStringLiteral("sample")).toList()) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("dec")).toULongLong() == dec) {
            return row;
        }
    }
    return QVariantMap();
}

/** @brief Whether the talkgroup sample shows a row named @p name. */
bool
sample_names(const QVariantMap& summary, const QString& name) {
    const QVariantList sample = summary.value(QStringLiteral("sample")).toList();
    return std::any_of(sample.cbegin(), sample.cend(), [&name](const QVariant& value) {
        return value.toMap().value(QStringLiteral("name")).toString() == name;
    });
}

/**
 * @brief A TETRA system names itself to QML by its protocol token (new feature).
 */
void
test_tetra_system_token(void) {
    Harness h;
    h.model.loadSystem(10880);
    pump(h.model);
    expect("tetra token: loaded", h.model.errorKind() == dsd_qt::RadioReferenceModel::NoError);
    expect_str("tetra token: the protocol token names TETRA",
               h.model.systemDetails().value(QStringLiteral("protocolToken")).toString(), QStringLiteral("tetra"));
}

/**
 * @brief The talkgroup preview counts and shows only the talkgroups the group file holds.
 *
 * Regression: the preview's count, sample and encryption counts read every row
 * RadioReference lists, while the writer skips a row with no usable ID and, for
 * TETRA, an ID above the 24-bit ceiling (0xFFFFFF). Such rows showed in the
 * preview but never reached the file, and so did a repeated ID, which the
 * writer drops after its first row. Four TETRA rows are rewritten: one to
 * 0x1000000 and fully encrypted (skipped), one to 0xFFFFFF and partially
 * encrypted (kept: the ceiling is inclusive), one past any 32-bit ID and fully
 * encrypted (no usable ID, skipped), and a later one to 0xFFFFFF again, fully
 * encrypted (a duplicate, dropped).
 */
void
test_talkgroup_preview_matches_the_file(void) {
    Harness h;
    const QByteArray encTail =
        QByteArrayLiteral("</tgAlpha><tgMode xsi:type=\"xsd:string\">T</tgMode><enc xsi:type=\"xsd:int\">");
    h.fake.replacements = {
        {QByteArrayLiteral(">1017000</tgDec>"), QByteArrayLiteral(">16777216</tgDec>")},
        {"Tow 1017000" + encTail + '0', "Tow 1017000" + encTail + '2'},
        {QByteArrayLiteral(">1025000</tgDec>"), QByteArrayLiteral(">16777215</tgDec>")},
        {"Bin 1025000" + encTail + '0', "Bin 1025000" + encTail + '1'},
        {QByteArrayLiteral(">1025001</tgDec>"), QByteArrayLiteral(">99999999999</tgDec>")},
        {"Trucking 1025001" + encTail + '0', "Trucking 1025001" + encTail + '2'},
        {QByteArrayLiteral(">1033000</tgDec>"), QByteArrayLiteral(">16777215</tgDec>")},
        {"Mobility Taxi" + encTail + '0', "Mobility Taxi" + encTail + '2'},
    };
    h.model.loadSystem(10880);
    pump(h.model);

    const QVariantMap summary = h.model.talkgroupSummary();
    expect_int("preview: the two skipped rows and the duplicate are not counted",
               summary.value(QStringLiteral("count")).toInt(), 13);
    expect_int("preview: no skipped or duplicate encrypted row is counted",
               summary.value(QStringLiteral("encCount")).toInt(), 0);
    expect_int("preview: the kept partially encrypted row is counted",
               summary.value(QStringLiteral("partialEncCount")).toInt(), 1);
    expect("preview: an ID above 0xFFFFFF is not shown",
           sample_row(summary, 16777216ULL).isEmpty() && !sample_names(summary, QStringLiteral("Tow 1017000")));
    expect("preview: 0xFFFFFF is shown",
           sample_row(summary, 16777215ULL).value(QStringLiteral("name")).toString() == QStringLiteral("Bin 1025000"));
    expect("preview: a row with no usable ID is not shown", !sample_names(summary, QStringLiteral("Trucking 1025001")));
    expect("preview: a repeated ID is not shown again", !sample_names(summary, QStringLiteral("Mobility Taxi")));

    /* The file agrees with the preview. */
    const QString groupCsv =
        h.model.buildImportPlan(QVariantList{0}, QVariantMap()).value(QStringLiteral("groupCsvText")).toString();
    expect("preview: the file holds 0xFFFFFF", groupCsv.contains(QStringLiteral("\n16777215,")));
    expect("preview: the file skips the same rows", !groupCsv.contains(QStringLiteral("16777216"))
                                                        && !groupCsv.contains(QStringLiteral("Trucking 1025001"))
                                                        && !groupCsv.contains(QStringLiteral("Mobility Taxi")));
    /* One header line, then one line per talkgroup the preview counts. */
    expect_int("preview: the file holds as many rows as the preview counts", row_count(groupCsv),
               summary.value(QStringLiteral("count")).toInt() + 1);
}

/**
 * @brief A trunked site with no marked control channel is still importable.
 *
 * Capacity Plus has no fixed control channel and RadioReference leaves `use` nil
 * on every one of its frequencies, so the control-channel lookup returns 0.
 * Blocking on that made the import dead for the whole Capacity Plus family,
 * which the live emulator pass caught.
 */
void
test_site_without_a_marked_control_channel(void) {
    Harness h;
    h.model.loadSystem(12574);
    pump(h.model);

    const QVariantList sites = h.model.sites();
    expect("the Capacity Plus capture has a site", !sites.isEmpty());
    expect_str("the site marks no control channel",
               sites.first().toMap().value(QStringLiteral("controlFreqMhz")).toString(), QString());

    const QVariantMap plan = h.model.buildImportPlan(QVariantList{0}, QVariantMap());
    expect("the plan is importable anyway", plan.value(QStringLiteral("ok")).toBool());
    expect("it starts on the site's first frequency", !plan.value(QStringLiteral("freqMhz")).toString().isEmpty());
    expect("and says the frequency is a fallback", warned(plan, QStringLiteral("no control channel")));
    /* Capacity Plus expands each RadioReference LCN into the LSN pair 2n-1, 2n. */
    expect_int("four frequencies become eight LSN rows",
               row_count(plan.value(QStringLiteral("chanCsvText")).toString()), 9 /* header + 8 */);
}

/**
 * @brief A system load that could not submit all four of its requests loads nothing.
 *
 * The client refuses a request when its queue is full. Without one of the four a load would still finish on the
 * replies that were accepted and show a system with no sites or no talkgroups; the whole load is retired instead,
 * its late replies are dropped, and a retry loads the system.
 */
void
test_partly_submitted_load_is_retired(void) {
    Harness h;
    ReplyCounter counter(&h.model);
    int submitted = 0;
    {
        HeldTransfers held(h.fake);
        // The worker holds the first request; the queue behind it takes 128 (the client's RR_QUEUE_MAX).
        h.model.loadCountySystems(1);
        submitted++;
        expect("partial: the worker holds a request", held.waitForTransfer());
        for (int queued = 0; queued < 126; queued++) {
            h.model.loadCountySystems(1);
            submitted++;
        }
        // Room for the details and the sites; the talkgroups are refused.
        h.model.loadSystem(6673);
        submitted += 2;
        expect("partial: retired at once", !h.model.busy());
        expect_str("partial: says why", h.model.errorText(),
                   QStringLiteral("The RadioReference request could not be started."));
    }
    await_replies(counter, submitted);
    expect("partial: no system was loaded", h.model.sites().isEmpty() && h.model.systemDetails().isEmpty());
    expect("partial: still idle", !h.model.busy());
    expect_str("partial: the error stays", h.model.errorText(),
               QStringLiteral("The RadioReference request could not be started."));

    h.model.loadSystem(6673);
    pump(h.model);
    expect("partial: a retry loads the system", !h.model.sites().isEmpty() && !h.model.systemDetails().isEmpty());
    expect_str("partial: and clears the error", h.model.errorText(), QString());
}

void
test_error_and_cancel(void) {
    Harness h;
    h.fake.serveFault = true;

    h.model.checkAccount();
    pump(h.model);
    /* The fault arrives as HTTP 500; the classification is the faultcode's. */
    expect_int("an auth fault maps to the auth kind", h.model.errorKind(), dsd_qt::RadioReferenceModel::AuthError);
    expect("errorIsAuth is set", h.model.errorIsAuth());
    expect("errorIsSubscription is not", !h.model.errorIsSubscription());
    expect("the server's text is shown", !h.model.errorText().isEmpty());
    expect("the error text carries no password", !h.model.errorText().contains(kPassword));
    expect("the error text carries no app key", !h.model.errorText().contains(kAppKey));
    expect("the status text carries no password", !h.model.statusText().contains(kPassword));

    /* A later success must clear the error rather than leave a stale banner. */
    h.fake.serveFault = false;
    h.model.loadCountries();
    pump(h.model);
    expect_int("a success clears the error", h.model.errorKind(), dsd_qt::RadioReferenceModel::NoError);

    /* Cancel drops the batch and goes idle; a reply that lands afterwards is
     * retired by the generation and must not overwrite fresh state. */
    const int countriesBefore = h.model.countries().size();
    h.model.loadSystem(6673);
    h.model.cancel();
    expect("cancel goes idle at once", !h.model.busy());
    pump(h.model);
    expect_int("a cancelled load leaves the lists alone", h.model.countries().size(), countriesBefore);
    expect("a cancelled load leaves no sites", h.model.sites().isEmpty());
}

void
test_results_and_loaded_system_stay_exclusive(void) {
    Harness h;

    /* buildHasAppKey reports the baked key and only the baked key: the harness
     * stores a prefs override, which must not count. */
    const char* builtin = dsd_rr_builtin_app_key();
    const bool baked = builtin != nullptr && builtin[0] != '\0';
    expect("buildHasAppKey answers for the baked key alone", h.model.buildHasAppKey() == baked);

    /* Which key a request carries. Asserted through chooseAppKey() rather than
     * only through the model, because the baked value is a compile-time
     * constant: a test that could reach this only via hasAppKey()/fillAuth()
     * would exercise whichever single branch this build was configured for, and
     * the branch that matters most - a shipped key refusing to be displaced by
     * a stale override - is the one a keyless developer build can never take. */
    const QByteArray bakedKey("BAKED_KEY_9f4");
    const QString stored = QStringLiteral("OVERRIDE_KEY_1a2");
    expect("a baked key is authoritative",
           dsd_qt::RadioReferenceModel::chooseAppKey(bakedKey.constData(), stored) == bakedKey);
    expect("a baked key stands alone when nothing is stored",
           dsd_qt::RadioReferenceModel::chooseAppKey(bakedKey.constData(), QString()) == bakedKey);
    expect("without a baked key the stored key is the key",
           dsd_qt::RadioReferenceModel::chooseAppKey("", stored) == stored.toUtf8());
    expect("a NULL builtin counts as no baked key",
           dsd_qt::RadioReferenceModel::chooseAppKey(nullptr, stored) == stored.toUtf8());
    expect("neither candidate leaves no key to send",
           dsd_qt::RadioReferenceModel::chooseAppKey("", QString()).isEmpty());

    /* And that the model asks the same question the same way. */
    h.prefs.setRrAppKey(QString());
    expect("a keyed build needs no stored key; a keyless one has none yet", h.model.hasAppKey() == baked);
    h.prefs.setRrAppKey(stored);
    expect("a stored key completes a keyless build", h.model.hasAppKey());

    h.model.loadSystem(6673);
    pump(h.model);
    expect("a system is loaded", !h.model.systemDetails().isEmpty());

    /* The choice is not merely reported but sent. This assertion is meaningful
     * in both configurations, which is what makes the CI step that reconfigures
     * this build with a baked key worth its seconds: there it flips to proving
     * the shipped key goes on the wire and the stale override does not. */
    expect("the envelope carries the chosen application key",
           h.fake.lastRequest.contains(dsd_qt::RadioReferenceModel::chooseAppKey(builtin, stored)));
    if (baked) {
        expect("the envelope does not carry the ignored override", !h.fake.lastRequest.contains(stored.toUtf8()));
    }

    /* A fresh search must land on a visible results stage: the screen shows the
     * list only while no system is loaded, so the reply retires the system. */
    h.model.loadCountySystems(841);
    pump(h.model);
    expect_int("the county's systems arrived", h.model.systems().size(), 24);
    expect("the results retired the loaded system", h.model.systemDetails().isEmpty());
    expect("the results retired the site list", h.model.sites().isEmpty());

    /* closeSystem() is the screen's back affordance: the system goes, the
     * results stay, and a stale error goes with the system it described. */
    h.model.loadSystem(6673);
    pump(h.model);
    int systemChanges = 0;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::systemChanged, &h.model,
                     [&systemChanges]() { systemChanges++; });
    h.model.closeSystem();
    expect("closing the system clears its details", h.model.systemDetails().isEmpty());
    expect("closing the system clears its sites", h.model.sites().isEmpty());
    expect("closing the system clears its talkgroups", h.model.talkgroupSummary().isEmpty());
    expect("closing the system keeps the results list", h.model.systems().size() == 24);
    expect("closing the system announced itself", systemChanges > 0);

    /* And with an error up: back means the failure is acknowledged. */
    h.fake.serveFault = true;
    h.model.loadSystem(6673);
    pump(h.model);
    expect("the fault landed as an error", h.model.errorKind() != dsd_qt::RadioReferenceModel::NoError);
    h.fake.serveFault = false;
    h.model.closeSystem();
    expect_int("closing the system retires the error", h.model.errorKind(), dsd_qt::RadioReferenceModel::NoError);
    expect("closing the system clears the error text", h.model.errorText().isEmpty());

    /* And mid-load, which is what reset() does when the screen is reopened over
     * a fetch that is still running. The replies carry the live generation, so
     * without retiring the batch they land afterwards and finishSystemLoad()
     * rebuilds the system around the sid clearSystem() just zeroed - details and
     * sites fully populated with sid 0, which the screen's stage predicate
     * (sid > 0) can never show. */
    h.model.closeSystem();
    h.model.loadSystem(6673);
    h.model.closeSystem();
    pump(h.model);
    expect("a system closed mid-load stays closed", h.model.systemDetails().isEmpty());
    expect("a system closed mid-load leaves no sites", h.model.sites().isEmpty());
    expect("a system closed mid-load leaves no talkgroups", h.model.talkgroupSummary().isEmpty());
    expect("a system closed mid-load leaves the model idle", !h.model.busy());
    /* And the screen can still open it again afterwards. */
    h.model.loadSystem(6673);
    pump(h.model);
    expect_int("reopening after a mid-load close works", h.model.systemDetails().value(QStringLiteral("sid")).toInt(),
               6673);
}

void
test_nearby() {
    const struct {
        const char* postal;
        const char* country;
        const char* zip;
    } cases[] = {{"52401", "US", "52401"}, {"00501", "US", "00501"}, {"52401-1234", "US", ""}, {"1234", "US", ""},
                 {"123456", "US", ""},     {"ABCDE", "US", ""},      {"12345", "CA", ""},      {"", "US", ""}};

    for (const auto& c : cases) {
        expect("postal accepts only US five digits", dsd_qt::rr_zip_from_postal(c.postal, c.country) == c.zip);
    }
    Harness h;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    h.model.lookupNearby();
    expect("location is busy", h.model.busy());
    Q_EMIT h.host.locationResult(h.host.requested, true, 41, -91, 150, now, true, "52401", "US", "");
    pump(h.model);
    expect("nearby resolves county systems", h.model.systems().size() == 24);
    expect("fix persisted with accuracy", h.prefs.lastFixAt() == now && h.prefs.lastAccuracyM() == 150);
    h.model.lookupNearby();
    Q_EMIT h.host.locationResult(h.host.requested, true, 42, -92, 200, now, false, "", "", "Geocoding unavailable");
    expect("geocode failure retains fix", h.prefs.lastLat() == 42 && !h.model.busy());
    expect("geocode error visible", !h.model.errorText().isEmpty());
    h.model.lookupNearby();
    Q_EMIT h.host.locationResult(h.host.requested, false, 0, 0, 0, 0, false, "", "", "Location permission denied");
    expect("denial settles without replacing fix", !h.model.busy() && h.prefs.lastLat() == 42);
    // #782: a permission prompt Android closed unanswered is a cancel, not a failure: it settles with nothing shown.
    h.model.lookupNearby();
    const qint64 interrupted = h.host.requested;
    Q_EMIT h.host.locationCancelled(interrupted + 1);
    expect("another request's cancel is ignored", h.model.busy());
    Q_EMIT h.host.locationCancelled(interrupted);
    expect("platform cancel settles quietly", !h.model.busy() && h.model.errorText().isEmpty()
                                                  && h.model.statusText().isEmpty() && h.prefs.lastLat() == 42);
    Q_EMIT h.host.locationResult(interrupted, true, 46, -96, 100, now, true, "52401", "US", "");
    expect("a result after the cancel is ignored", h.prefs.lastLat() == 42 && !h.model.busy());
    h.model.lookupNearby();
    const qint64 old = h.host.requested;
    h.model.loadCountries();
    pump(h.model);
    const int calls = h.fake.calls;
    Q_EMIT h.host.locationResult(old, true, 43, -93, 100, now, true, "52401", "US", "");
    pump(h.model);
    expect("new browse cancels location", h.host.cancelled == old);
    expect("late fix cannot replace browse or prefs", h.fake.calls == calls && h.prefs.lastLat() == 42);
    h.model.lookupNearby();
    const qint64 beforeSearch = h.host.requested;
    h.model.lookupZip("00501");
    pump(h.model);
    const int afterSearch = h.fake.calls;
    Q_EMIT h.host.locationResult(beforeSearch, true, 43, -93, 100, now, true, "52401", "US", "");
    pump(h.model);
    expect("late location cannot replace newer ZIP search", h.fake.calls == afterSearch && h.prefs.lastLat() == 42);
    h.model.lookupNearby();
    Q_EMIT h.host.locationResult(h.host.requested, true, 44, -94, 100, now, true, "K1A0B1", "CA", "");
    expect("non-US result retains fix and directs Browse",
           h.prefs.lastLat() == 44
               && h.model.errorText() == "RadioReference looks up US ZIP codes only; use Browse for CA.");
    h.model.lookupNearby();
    const qint64 first = h.host.requested;
    h.model.lookupNearby();
    expect("replacement has distinct id and cancels old", first != h.host.requested && h.host.cancelled == first);
    h.model.cancel();
    expect("explicit cancel settles", !h.model.busy() && h.host.cancelled == h.host.requested);
    h.model.lookupNearby();
    const qint64 dismissed = h.host.requested;
    const qint64 chooser = h.requests.requestSite(QStringLiteral("siteChooser"));
    expect("chooser ownership retires nearby caller", !h.model.busy() && h.host.cancelled == dismissed);
    expect("shared allocator advances for chooser", chooser > dismissed);
    expect("the chooser's request is the pending one", h.requests.pendingFor(QStringLiteral("siteChooser")));
    Q_EMIT h.host.locationResult(dismissed, true, 45, -95, 100, now, true, "52401", "US", "");
    expect("retired nearby result ignored", h.prefs.lastLat() == 44 && !h.model.busy());
    h.model.lookupNearby();
    expect("reopened nearby obtains a newer id", h.host.requested > chooser && h.model.busy());
    h.model.cancel();
    Harness recreated;
    recreated.model.lookupNearby();
    expect("requester recreation preserves allocation", recreated.host.requested > h.host.requested);
}

/* ------------------------------------------------------------------------- */
/* Account check                                                              */
/* ------------------------------------------------------------------------- */

/** @brief What a verified sink saw. */
struct SinkLog {
    int calls = 0;
    int stateAtCall = -1;
    QString username;
    QString password;
};

void
install_sink(Harness& h, SinkLog* log) {
    dsd_qt::RadioReferenceModel* model = &h.model;
    h.model.addVerifiedSink(model, [log, model](const QString& username, const QString& password, bool restored) {
        (void)restored;
        log->calls++;
        log->stateAtCall = model->accountState();
        /* Deep copies: the model scrubs its own once this returns. */
        log->username = QString(username.constData(), username.size());
        log->password = QString(password.constData(), password.size());
    });
}

/** @brief One way to change a credential while a check is in flight. */
struct CredentialEdit {
    const char* name;
    void (*apply)(Harness& h);
};

/** @brief "<edit>: <what>", for an assertion repeated once per edit. */
QByteArray
edit_label(const CredentialEdit& edit, const char* what) {
    return QByteArray(edit.name) + ": " + what;
}

/** @brief Every kind of credential edit, built per call: no static initializer that could throw. */
QList<CredentialEdit>
credential_edits() {
    return {
        {"username", [](Harness& h) { h.prefs.setRrUsername(QStringLiteral("someone_else")); }},
        {"password", [](Harness& h) { h.model.setPassword(QStringLiteral("another_password")); }},
        {"password cleared", [](Harness& h) { h.model.clearPassword(); }},
        {"application key", [](Harness& h) { h.prefs.setRrAppKey(QStringLiteral("another_key")); }},
    };
}

/* B6: a check answers for the credentials it was sent with. Once they change, its
 * verdict describes nothing on screen, and "Account verified." over credentials
 * nobody checked is exactly what a password manager would then offer to save. */
void
test_edit_retires_the_check_in_flight(void) {
    for (const CredentialEdit& edit : credential_edits()) {
        Harness h;
        const ReplyCounter counter(&h.model);
        int credentialSignals = 0;
        QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::credentialsChanged, &h.model,
                         [&credentialSignals]() { credentialSignals++; });

        h.model.checkAccount();
        edit.apply(h);
        expect(edit_label(edit, "the edit retires the check at once").constData(), !h.model.busy());
        expect_int(edit_label(edit, "credentialsChanged fires once").constData(), credentialSignals, 1);
        await_replies(counter, 1);
        expect_str(edit_label(edit, "the late success is not shown").constData(), h.model.statusText(), QString());
        expect_int(edit_label(edit, "and leaves no error").constData(), h.model.errorKind(),
                   dsd_qt::RadioReferenceModel::NoError);
        expect_int(edit_label(edit, "or any verdict").constData(), h.model.accountState(),
                   dsd_qt::RadioReferenceModel::AccountNone);
    }
}

/* B6: a refusal of the old credentials must not mark the new ones as refused -
 * errorIsAuth is what reopens the sign-in card. */
void
test_edit_drops_a_late_auth_failure(void) {
    for (const CredentialEdit& edit : credential_edits()) {
        Harness h;
        const ReplyCounter counter(&h.model);
        h.fake.serveFault = true;

        h.model.checkAccount();
        edit.apply(h);
        await_replies(counter, 1);
        expect(edit_label(edit, "a late refusal never sets errorIsAuth").constData(), !h.model.errorIsAuth());
        expect_int(edit_label(edit, "or any error").constData(), h.model.errorKind(),
                   dsd_qt::RadioReferenceModel::NoError);
    }
}

/* Plan 2.1: the same for any other fetch. An edit leaves a list fetch running, and
 * one that leaves the credentials incomplete starts no check to retire it, so its
 * refusal of the old credentials still lands - and must not blame the new ones. */
void
test_edit_drops_a_late_auth_failure_of_any_fetch(void) {
    for (const CredentialEdit& edit : credential_edits()) {
        Harness h;
        const ReplyCounter counter(&h.model);
        h.fake.serveFault = true;

        h.model.loadStateSystems(20);
        edit.apply(h);
        await_replies(counter, 1);
        expect(edit_label(edit, "a late list refusal never sets errorIsAuth").constData(), !h.model.errorIsAuth());
        expect_int(edit_label(edit, "or any error").constData(), h.model.errorKind(),
                   dsd_qt::RadioReferenceModel::NoError);
        expect(edit_label(edit, "and the batch settles").constData(), !h.model.busy());
        expect_int(edit_label(edit, "or gives a verdict").constData(), h.model.accountState(),
                   dsd_qt::RadioReferenceModel::AccountNone);
    }
}

/* A refusal by any fetch is a verdict on the current credentials: after "Account
 * verified.", a search RadioReference refuses (the password changed on the
 * website) must not leave the form saying verified next to a notice saying the
 * password was not accepted. Other failures say nothing about the account. */
void
test_any_refusal_updates_the_verdict(void) {
    using M = dsd_qt::RadioReferenceModel;
    {
        Harness h;
        SinkLog log;
        install_sink(h, &log);
        h.model.checkAccount();
        pump(h.model);
        expect_int("the check verifies", h.model.accountState(), M::AccountVerified);
        h.fake.serveFault = true;
        h.model.loadStateSystems(20);
        pump(h.model);
        expect_int("a refused browse makes it Rejected", h.model.accountState(), M::AccountRejected);
        expect("with errorIsAuth as before", h.model.errorIsAuth());
        expect_int("and calls no sink", log.calls, 1);
    }
    {
        Harness h;
        h.model.checkAccount();
        pump(h.model);
        h.fake.failWith = DSD_RR_ERR_NETWORK;
        h.model.loadStateSystems(20);
        pump(h.model);
        expect_int("a network failure keeps Verified", h.model.accountState(), M::AccountVerified);
        h.fake.failWith = DSD_RR_ERR_HTTP;
        h.model.loadStateSystems(20);
        pump(h.model);
        expect_int("and so does a server failure", h.model.accountState(), M::AccountVerified);
    }
    {
        Harness h;
        h.fake.serveFault = true;
        h.model.loadStateSystems(20);
        pump(h.model);
        expect_int("a refused browse with no check yet is Rejected too", h.model.accountState(), M::AccountRejected);
        h.fake.serveFault = false;
        h.model.checkAccount();
        pump(h.model);
        expect_int("and a check then verifies", h.model.accountState(), M::AccountVerified);
    }
}

/* B7: every field's editingFinished and the Check button all ask, so the same
 * check is requested several times in a row. The second must not cancel the
 * first and start the wait over. */
void
test_check_is_deduplicated_while_in_flight(void) {
    Harness h;
    const ReplyCounter counter(&h.model);

    h.model.checkAccount();
    h.model.checkAccount();
    pump(h.model);
    expect_int("a repeated check sends one request", h.fake.calls, 1);
    expect_int("a repeated check gets one reply", counter.replies, 1);
    expect_str("the one check verifies", h.model.statusText(), QStringLiteral("Account verified."));

    /* Finished, so asking again is a real second check. */
    h.model.checkAccount();
    pump(h.model);
    expect_int("a check after a finished one is sent", h.fake.calls, 2);
    expect_str("and verifies again", h.model.statusText(), QStringLiteral("Account verified."));
}

void
test_account_state_follows_the_check(void) {
    using M = dsd_qt::RadioReferenceModel;
    Harness h;
    int stateSignals = 0;
    QObject::connect(&h.model, &M::accountStateChanged, &h.model, [&stateSignals]() { stateSignals++; });

    expect_int("no verdict before a check", h.model.accountState(), M::AccountNone);
    expect("not checking before a check", !h.model.checkingAccount());

    h.model.checkAccount();
    expect_int("a started check is Checking", h.model.accountState(), M::AccountChecking);
    expect("checkingAccount follows", h.model.checkingAccount());
    pump(h.model);
    expect_int("a success is Verified", h.model.accountState(), M::AccountVerified);
    expect("checkingAccount clears", !h.model.checkingAccount());
    expect_str("Verified carries no message", h.model.accountMessage(), QString());
    expect_int("one signal per transition", stateSignals, 2);

    /* A verdict is about the credentials it checked; other actions keep it. */
    h.model.loadCountries();
    pump(h.model);
    expect_int("a browse keeps the verdict", h.model.accountState(), M::AccountVerified);

    h.prefs.setRrUsername(QStringLiteral("someone_else"));
    expect_int("an edit retires the verdict", h.model.accountState(), M::AccountNone);
}

void
test_account_state_for_each_failure(void) {
    using M = dsd_qt::RadioReferenceModel;
    {
        Harness h;
        h.fake.serveFault = true;
        h.model.checkAccount();
        pump(h.model);
        expect_int("an auth fault is Rejected", h.model.accountState(), M::AccountRejected);
        expect_str("Rejected carries no message", h.model.accountMessage(), QString());
        expect("errorIsAuth as before", h.model.errorIsAuth());
    }
    {
        Harness h;
        /* RadioReference answers a lapsed subscription with a past date, not a fault. */
        h.fake.replaceFrom = QByteArrayLiteral("11-24-2999");
        h.fake.replaceTo = QByteArrayLiteral("01-01-2000");
        SinkLog log;
        install_sink(h, &log);
        h.model.checkAccount();
        pump(h.model);
        expect_int("a lapsed subscription is Expired", h.model.accountState(), M::AccountExpired);
        expect_str("Expired carries no message", h.model.accountMessage(), QString());
        expect("errorIsSubscription as before", h.model.errorIsSubscription());
        expect_int("an Expired check reaches no sink", log.calls, 0);
    }
    {
        Harness h;
        h.fake.failWith = DSD_RR_ERR_NETWORK;
        SinkLog log;
        install_sink(h, &log);
        h.model.checkAccount();
        pump(h.model);
        expect_int("a network failure is Failed", h.model.accountState(), M::AccountFailed);
        expect_int("a failed check reaches no sink", log.calls, 0);
        expect_int("errorKind as before", h.model.errorKind(), M::NetworkError);
        expect("Failed says why", !h.model.accountMessage().isEmpty());
        expect_str("in the error's own words", h.model.accountMessage(), h.model.errorText());
    }
    {
        Harness h;
        h.model.clearPassword();
        h.model.checkAccount();
        expect_int("a check that cannot start is Failed", h.model.accountState(), M::AccountFailed);
        expect_str("with the reason", h.model.accountMessage(), h.model.errorText());
        expect("and nothing in flight", !h.model.busy());
    }
}

void
test_account_state_when_the_check_is_retired(void) {
    using M = dsd_qt::RadioReferenceModel;
    {
        Harness h;
        const ReplyCounter counter(&h.model);
        h.model.checkAccount();
        h.model.cancel();
        expect_int("a cancelled check has no verdict", h.model.accountState(), M::AccountNone);
        expect_str("cancel still says so", h.model.statusText(), QStringLiteral("Cancelled."));
        await_replies(counter, 1);
        expect_int("and its late reply gives none", h.model.accountState(), M::AccountNone);
    }
    {
        Harness h;
        h.model.checkAccount();
        h.model.loadCountries();
        expect_int("another action retires the check", h.model.accountState(), M::AccountNone);
        pump(h.model);
        expect_int("its reply gives no verdict", h.model.accountState(), M::AccountNone);
        expect_int("the other action completes", h.model.countries().size(), 236);
    }
    {
        Harness h;
        const ReplyCounter counter(&h.model);
        h.model.checkAccount();
        h.model.setPassword(QStringLiteral("another_password"));
        expect_int("an edit retires the check", h.model.accountState(), M::AccountNone);
        await_replies(counter, 1);
        expect_int("its late reply gives no verdict", h.model.accountState(), M::AccountNone);
    }
}

/* A finished verdict is about the credentials, and only an edit changes them:
 * cancelling some other work, or leaving a system mid-load, must not blank the
 * account line Settings shows. */
void
test_finished_verdict_survives_other_work(void) {
    using M = dsd_qt::RadioReferenceModel;
    {
        Harness h;
        h.model.checkAccount();
        pump(h.model);
        h.model.loadCountries();
        h.model.cancel();
        expect_int("Verified survives cancel()", h.model.accountState(), M::AccountVerified);
        h.model.loadSystem(6673);
        h.model.closeSystem();
        expect_int("Verified survives closeSystem() mid-load", h.model.accountState(), M::AccountVerified);
        h.model.cancel();
        expect_int("and a cancel with nothing in flight", h.model.accountState(), M::AccountVerified);
    }
    {
        Harness h;
        h.fake.serveFault = true;
        h.model.checkAccount();
        pump(h.model);
        h.fake.serveFault = false;
        h.model.loadCountries();
        pump(h.model);
        expect_int("Rejected survives a later browse", h.model.accountState(), M::AccountRejected);
        h.model.loadCountries();
        h.model.cancel();
        expect_int("and a cancel", h.model.accountState(), M::AccountRejected);
    }
    {
        Harness h;
        h.fake.failWith = DSD_RR_ERR_HTTP;
        h.model.checkAccount();
        pump(h.model);
        const QString message = h.model.accountMessage();
        h.fake.failWith = DSD_RR_OK;
        h.model.loadSystem(6673);
        h.model.closeSystem();
        expect_int("Failed survives closeSystem() mid-load", h.model.accountState(), M::AccountFailed);
        expect_str("with its message", h.model.accountMessage(), message);
    }
}

/* The verdict lands before busy settles, so a handler reacting to busy going
 * false never finds the check still Checking. */
void
test_verdict_is_set_before_busy_settles(void) {
    using M = dsd_qt::RadioReferenceModel;
    for (const bool fault : {false, true}) {
        Harness h;
        h.fake.serveFault = fault;
        QList<int> statesAtIdle;
        QObject::connect(&h.model, &M::busyChanged, &h.model, [&h, &statesAtIdle]() {
            if (!h.model.busy()) {
                statesAtIdle.append(h.model.accountState());
            }
        });
        h.model.checkAccount();
        pump(h.model);
        expect_int(fault ? "a refusal settles busy once" : "a success settles busy once", statesAtIdle.size(), 1);
        expect_int(fault ? "Rejected already when busy goes false" : "Verified already when busy goes false",
                   statesAtIdle.value(0, -1), fault ? M::AccountRejected : M::AccountVerified);
    }
}

/* A credential edit retires only the account check: a list fetch says nothing
 * about the account and must still land. */
void
test_edit_leaves_other_fetches_alone(void) {
    for (const CredentialEdit& edit : credential_edits()) {
        Harness h;
        h.model.loadCountries();
        edit.apply(h);
        expect(edit_label(edit, "a list fetch survives the edit").constData(), h.model.busy());
        pump(h.model);
        expect_int(edit_label(edit, "and lands").constData(), h.model.countries().size(), 236);
        expect(edit_label(edit, "uncancelled").constData(), h.model.statusText() != QStringLiteral("Cancelled."));
    }
}

/* A password goes out with the username it was entered beside and no other, whatever RadioReference said of it. */
void
test_a_password_stays_with_its_username(void) {
    Harness typed;
    typed.prefs.setRrUsername(QStringLiteral("someone_else"));
    expect("changing the name drops one never sent", !typed.model.hasPassword());

    Harness cleared;
    cleared.prefs.setRrUsername(QString());
    expect("and so does clearing it", !cleared.model.hasPassword());
    cleared.model.setPassword(kPassword);
    cleared.prefs.setRrUsername(kUsername);
    expect("one entered before there was a name is that name's", cleared.model.credentialsReady());
    cleared.prefs.setRrUsername(QStringLiteral("someone_else"));
    expect("and no other's", !cleared.model.hasPassword());

    /* The answer that accepts it is still on its way: nothing waits for it. */
    Harness pending;
    pending.model.loadStateSystems(20);
    pending.prefs.setRrUsername(QStringLiteral("someone_else"));
    dsd_rr_auth auth;
    expect("nothing can go out for the new name", !pending.model.fillAuth(&auth) && !pending.model.hasPassword());
    pump(pending.model);
}

/** @brief Cancels the model's batch as the first reply reaches it, before the model sees that reply. */
class CancelAtDelivery : public QObject {
  public:
    explicit CancelAtDelivery(dsd_qt::RadioReferenceModel* model) : m_model(model) {
        m_model->installEventFilter(this);
    }

    ~CancelAtDelivery() override { m_model->removeEventFilter(this); }

    CancelAtDelivery(const CancelAtDelivery&) = delete;
    CancelAtDelivery& operator=(const CancelAtDelivery&) = delete;

    bool cancelled = false;

    bool
    eventFilter(QObject* watched, QEvent* event) override {
        if (watched == m_model && event->type() == QEvent::MetaCall && !cancelled) {
            cancelled = true;
            m_model->cancel();
        }
        return false;
    }

  private:
    dsd_qt::RadioReferenceModel* m_model;
};

/* A place lookup refuses the saved password while a system loads: the requests still queued carry it too. */
void
test_a_refused_saved_password_stops_the_load(void) {
    Harness h;
    h.model.clearPassword();
    expect("restored", h.model.restorePassword(kUsername, kPassword));
    const ReplyCounter counter(&h.model);
    HeldTransfers held(h.fake);
    h.model.loadSystem(6673);
    expect("the first request is out", held.waitForTransfer());
    h.model.noteRefusal(h.model.credentialRevision(), QStringLiteral("refused"));
    expect("the load is over", !h.model.busy());
    expect("with the reason kept", h.model.errorIsAuth());
    held.release();
    await_replies(counter, 4);
    expect_int("the three queued behind it were never sent", h.fake.calls, 1);
}

/* A library refresh the refusal ends reads the reason in its own handler, as ImportsScreen does. */
void
test_a_refusal_is_said_before_a_refresh_ends(void) {
    Harness h;
    h.model.checkAccount();
    QString said;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::busyChanged, &h.model, [&h, &said] {
        if (!h.model.busy()) {
            said = h.model.errorText();
        }
    });
    h.model.noteRefusal(h.model.credentialRevision(), QStringLiteral("refused"));
    expect_str("the error is there as the batch ends", said, QStringLiteral("refused"));
    pump(h.model);
}

/* The details answered and the support tables refused, all with one sign-in: refused, not an unsupported system. */
void
test_a_refused_support_table_is_a_refusal(void) {
    Harness h;
    h.model.clearPassword();
    expect("restored", h.model.restorePassword(kUsername, kPassword));
    h.fake.faultMethod = QStringLiteral("getTrsType");
    h.model.loadSystem(6673);
    pump(h.model);
    expect("said as one", h.model.errorIsAuth());
    expect("and the saved password is asked for again", !h.model.hasPassword());
}

/* The restored password typed in again is the person's: refused, it stays for another try as any typed one does. */
void
test_a_retyped_password_is_no_longer_restored(void) {
    Harness h;
    h.model.clearPassword();
    expect("restored", h.model.restorePassword(kUsername, kPassword));
    h.model.setPassword(kPassword);
    h.fake.serveFault = true;
    h.model.checkAccount();
    pump(h.model);
    expect_int("refused", h.model.accountState(), dsd_qt::RadioReferenceModel::AccountRejected);
    expect("and still held", h.model.hasPassword());
}

/* Cancelled between the refusal and its delivery: the saved password it refuses still must not go out again. */
void
test_a_cancelled_refusal_still_counts(void) {
    Harness h;
    h.model.clearPassword();
    expect("restored", h.model.restorePassword(kUsername, kPassword));
    h.fake.serveFault = true;
    const ReplyCounter counter(&h.model);
    const CancelAtDelivery cancel(&h.model);
    h.model.loadStateSystems(20);
    await_replies(counter, 1);
    expect("cancelled first", cancel.cancelled);
    expect("the saved password is dropped", !h.model.hasPassword());
    expect_int("and the form asks", h.model.accountState(), dsd_qt::RadioReferenceModel::AccountRejected);
}

/* A refusal, then the same sign-in answered: the refusal no longer stands in the way of the place lookups. */
void
test_an_answer_ends_an_older_refusal(void) {
    Harness h;
    h.model.loadStateSystems(20);
    h.model.noteRefusal(h.model.credentialRevision(), QStringLiteral("refused"));
    expect("a typed password leaves the search to go on", h.model.busy() && h.model.errorIsAuth());
    pump(h.model);
    expect_int("no longer rejected", h.model.accountState(), dsd_qt::RadioReferenceModel::AccountNone);
    expect("nor said to be", !h.model.errorIsAuth());
}

/* The country list carries no sign-in, so a fault that calls itself AUTH there refuses none. */
void
test_a_fault_without_a_sign_in_refuses_none(void) {
    Harness h;
    h.model.clearPassword();
    expect("restored", h.model.restorePassword(kUsername, kPassword));
    h.fake.serveFault = true;
    h.model.loadCountries();
    pump(h.model);
    expect_int("a server error", h.model.errorKind(), dsd_qt::RadioReferenceModel::ServerError);
    expect("the saved password stays", h.model.hasPassword() && h.model.credentialsReady());
}

/* A refusal from the place lookups lands while a check of the same sign-in is out: one answer, not both. */
void
test_a_refusal_elsewhere_retires_the_check(void) {
    Harness h;
    SinkLog log;
    install_sink(h, &log);
    h.model.checkAccount();
    h.model.noteRefusal(h.model.credentialRevision() - 1, QStringLiteral("older"));
    expect("a refusal of older credentials says nothing", h.model.checkingAccount());
    bool unchecked = false;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::accountStateChanged, &h.model, [&h, &unchecked] {
        unchecked = unchecked || h.model.accountState() == dsd_qt::RadioReferenceModel::AccountNone;
    });
    h.model.noteRefusal(h.model.credentialRevision(), QStringLiteral("refused"));
    pump(h.model);
    expect("never shown as not checked in between", !unchecked);
    expect_int("rejected", h.model.accountState(), dsd_qt::RadioReferenceModel::AccountRejected);
    expect("with the error beside it", h.model.errorIsAuth());
    expect_int("the check's own answer is dropped", log.calls, 0);
    expect("a typed password stays for another try", h.model.hasPassword());
}

void
test_has_password(void) {
    Harness h;
    int credentialSignals = 0;
    QObject::connect(&h.model, &dsd_qt::RadioReferenceModel::credentialsChanged, &h.model,
                     [&credentialSignals]() { credentialSignals++; });

    expect("a held password is reported", h.model.hasPassword());
    h.model.setPassword(kPassword);
    expect_int("setting the same password is no change", credentialSignals, 0);
    h.model.clearPassword();
    expect("a cleared one is not", !h.model.hasPassword());
    expect_int("clearing signals once", credentialSignals, 1);
    h.model.clearPassword();
    expect_int("clearing nothing is no change", credentialSignals, 1);
    h.model.setPassword(QStringLiteral("another_password"));
    expect("a new one is", h.model.hasPassword());
    expect_int("setting signals once", credentialSignals, 2);
}

void
test_verified_sink_gets_the_checked_credentials(void) {
    Harness h;
    SinkLog log;
    install_sink(h, &log);

    h.model.checkAccount();
    pump(h.model);
    expect_int("the sink is called once", log.calls, 1);
    expect_int("after the state is Verified", log.stateAtCall, dsd_qt::RadioReferenceModel::AccountVerified);
    expect_str("with the username that was checked", log.username, kUsername);
    expect_str("and the password that was checked", log.password, kPassword);

    /* Behind AppPrefs' back, so nothing retires the check: the sink must still
     * report what was sent, not what the settings hold when the reply lands. */
    h.model.checkAccount();
    QSettings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("dsd-neo"), QStringLiteral("dsd-neo-app"))
        .setValue(QStringLiteral("rr/username"), QStringLiteral("changed_behind_the_check"));
    expect_str("the settings really changed", h.prefs.rrUsername(), QStringLiteral("changed_behind_the_check"));
    dsd_rr_auth auth;
    expect("a password is not sent with a name it was not entered for", !h.model.fillAuth(&auth));
    expect("and the form asks for one", !h.model.credentialsReady());
    pump(h.model);
    expect_int("the sink is called again", log.calls, 2);
    expect_str("with the username that was sent", log.username, kUsername);
    h.prefs.setRrUsername(kUsername);
    h.model.setPassword(kPassword);

    h.model.removeVerifiedSink(&h.model);
    h.model.checkAccount();
    pump(h.model);
    expect_int("a removed sink is not called", log.calls, 2);
    expect_str("and a check still verifies without one", h.model.statusText(), QStringLiteral("Account verified."));
}

void
test_verified_sink_skips_failures_and_stale_checks(void) {
    {
        Harness h;
        SinkLog log;
        install_sink(h, &log);
        h.fake.serveFault = true;
        h.model.checkAccount();
        pump(h.model);
        expect_int("a refused check reaches no sink", log.calls, 0);
    }
    for (const CredentialEdit& edit : credential_edits()) {
        Harness h;
        SinkLog log;
        install_sink(h, &log);
        const ReplyCounter counter(&h.model);
        h.model.checkAccount();
        edit.apply(h);
        await_replies(counter, 1);
        expect_int(edit_label(edit, "a retired check reaches no sink").constData(), log.calls, 0);
    }
}

void
test_destroy_with_requests_in_flight(void) {
    /* The client is destroyed first in ~RadioReferenceModel, which joins the
     * worker before any member it might read goes away. Under ASan this case is
     * what catches a use-after-free or a leaked result. */
    auto* h = new Harness;
    h->model.loadSystem(6673);
    delete h;
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    expect("destroying mid-flight is survivable", true);
}

/* #782: the Android app's teardown times this destructor, which joins the client's worker. */
void
test_destructor_marks_its_teardown_stage(void) {
    TeardownCapture::lines().clear();
    delete new Harness;
    expect("no teardown marker while markers are off", TeardownCapture::lines().isEmpty());
    {
        const TeardownCapture capture;
        auto* h = new Harness;
        h->model.loadSystem(6673);
        delete h;
        // The harness's library brings its own import worker (#832), which marks its own teardown stage too.
        expect("~RadioReferenceModel marks its teardown stage",
               TeardownCapture::lines().filter(QStringLiteral("~RadioReferenceModel"))
                   == QStringList({QStringLiteral("teardown: ~RadioReferenceModel started"),
                                   QStringLiteral("teardown: ~RadioReferenceModel took 7 ms")}));
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
}

} // namespace

namespace {

/* A folder that is shared. Windows removes no file that is open: the slot goes first, as when a session ends while the
 * lock is busy. */
struct SharedConfig {
    QTemporaryDir folder;

    SharedConfig() = default;

    ~SharedConfig() {
#ifdef Q_OS_WIN
        dsd_file_lock* lock = nullptr;
        (void)dsd_file_lock_take(folder.filePath("library.lock").toUtf8().constData(), 0, 0U, &lock);
        dsd_managed_session_begin();
        dsd_managed_session_end();
        dsd_file_lock_release(lock);
#endif
    }

    SharedConfig(const SharedConfig&) = delete;
    SharedConfig& operator=(const SharedConfig&) = delete;
};

} // namespace

/* Files that the terminal program has too: an import and a refresh are refused with a sentence of their own, the
 * refresh before anything is asked of RadioReference, and nothing is written. In a run of its own, since that lasts. */
static void
test_shared_files_take_nothing_from_radioreference() {
    const SharedConfig shared;
    const QTemporaryDir& config = shared.folder;
    expect("a shared folder", config.isValid() && QDir(config.path()).mkpath("imports"));
    expect("the files are shared",
           dsd_managed_share(config.path().toUtf8().constData(), "desktop window") == DSD_MANAGED_SHARED);
    const QString list = config.filePath("imports/site.csv");
    const auto write = [](const QString& path, const QByteArray& bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    expect("a file from RadioReference", write(list, "id,mode,name\n1,A,One\n")
                                             && write(list + ".rr", "kind = group\nsid = 12244\nsite_ids = 42099\n"));
    Harness h;
    QEventLoop loop;
    QObject::connect(&h.library, &dsd_qt::ImportedFilesModel::readStateChanged, &loop, &QEventLoop::quit);
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    const int row = h.library.rowForPath(QDir(config.path()).canonicalPath() + "/imports/site.csv");
    expect("it is listed", row >= 0 && h.library.fromRadioReference(row));
    expect("a refresh is refused", !h.model.refreshRow(row));
    expect_str("and says why", h.model.errorText(),
               QStringLiteral("Refreshing from RadioReference does not work with shared files yet."));
    expect("nothing was asked for it", h.fake.calls == 0 && !h.model.busy());

    h.model.loadSystem(12244);
    pump(h.model);
    // One that has no file to bring, which would go on to a saved system.
    expect("an import without files is refused too",
           h.model.performImport({{QStringLiteral("ok"), true}}, QStringLiteral("Test System"), -1)
                   .value(QStringLiteral("error"))
               == "shared");
    for (const bool eachSite : {false, true}) {
        const QVariantMap plan = h.model.buildImportPlan(QVariantList{0, 1}, {{QStringLiteral("eachSite"), eachSite}});
        const QVariantMap result = h.model.performImport(plan, QStringLiteral("Test System"), -1);
        expect("an import is refused",
               !result.value(QStringLiteral("ok")).toBool() && result.value(QStringLiteral("error")) == "shared");
        expect_str("and says why", result.value(QStringLiteral("detail")).toString(),
                   QStringLiteral("Importing from RadioReference does not work with shared files yet."));
    }
    expect("nothing was written",
           QDir(config.filePath("imports")).entryList(QDir::Files) == QStringList({"site.csv", "site.csv.rr"})
               && !QFile::exists(dsd_qt::json_store_path("imported_files.json")));
}

int
main(int argc, char** argv) {
    dsd_qt::applyQmlGcPolicy();
    QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-radio-reference-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();

    /* AppPrefs hardcodes its own QSettings scope, so redirecting the standard
     * paths alone would still write a real profile. */
    QTemporaryDir settingsDir;
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());

    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dataDir).removeRecursively();

    if (argc == 2 && qstrcmp(argv[1], "--shared") == 0) {
        test_shared_files_take_nothing_from_radioreference();
        QDir(dataDir).removeRecursively();
        return g_failures == 0 ? 0 : 1;
    }

    test_nearby();
    test_credentials_gate();
    test_credentials_that_cannot_be_sent();
    test_a_password_stays_with_its_username();
    test_a_refused_saved_password_stops_the_load();
    test_a_refusal_is_said_before_a_refresh_ends();
    test_a_refused_support_table_is_a_refusal();
    test_a_retyped_password_is_no_longer_restored();
    test_a_cancelled_refusal_still_counts();
    test_an_answer_ends_an_older_refusal();
    test_a_fault_without_a_sign_in_refuses_none();
    test_a_refusal_elsewhere_retires_the_check();
    test_browse_pipeline();
    test_trunked_system();
    test_conventional_system();
    test_import_lands_in_the_library();
    test_per_site_import();
    test_an_import_that_cannot_be_told();
    test_site_freqs_from_record();
    test_import_carries_site_freqs();
    test_batch_preview_is_compact();
    test_batch_stale_token_refused();
    test_batch_reuses_a_saved_list();
    test_batch_names_the_blocking_site();
    test_shared_site_id_is_refused();
    test_site_id_zero_is_never_looked_up();
    test_single_import_skips_an_invalid_leading_index();
    test_refresh_refused_when_its_id_turned_shared();
    test_add_sites_shows_shared_ids_apart();
    test_batch_screen_with_live_model();
    test_add_sites_lone_site_preview();
    test_per_site_import_carries_its_place();
    test_single_state_import_has_its_state();
    test_conventional_import_counties_of_the_chosen_repeaters();
    test_import_without_place_ids_carries_an_empty_place();
    test_system_place_ids_are_announced();
    test_site_import_without_coverage();
    test_mixed_simulcast_qml_plan();
    test_refresh_replaces_a_row_in_place();
    test_refresh_survives_a_row_removed_mid_flight();
    test_refresh_leaves_a_changed_file_alone();
    test_refresh_of_an_unreadable_file_is_refused_at_once();
    test_site_numbers_are_ambiguous();
    test_refresh_uses_the_recorded_tower();
    test_refresh_keeps_a_group_list_when_no_id_is_usable();
    test_refresh_of_a_tetra_group_list();
    test_group_refresh_follows_the_system();
    test_tetra_system_token();
    test_talkgroup_preview_matches_the_file();
    test_site_without_a_marked_control_channel();
    test_error_and_cancel();
    test_partly_submitted_load_is_retired();
    test_results_and_loaded_system_stay_exclusive();
    test_edit_retires_the_check_in_flight();
    test_edit_drops_a_late_auth_failure();
    test_edit_drops_a_late_auth_failure_of_any_fetch();
    test_any_refusal_updates_the_verdict();
    test_check_is_deduplicated_while_in_flight();
    test_account_state_follows_the_check();
    test_account_state_for_each_failure();
    test_account_state_when_the_check_is_retired();
    test_finished_verdict_survives_other_work();
    test_verdict_is_set_before_busy_settles();
    test_edit_leaves_other_fetches_alone();
    test_has_password();
    test_verified_sink_gets_the_checked_credentials();
    test_verified_sink_skips_failures_and_stale_checks();
    test_destroy_with_requests_in_flight();
    test_destructor_marks_its_teardown_stage();

    QDir(dataDir).removeRecursively();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
