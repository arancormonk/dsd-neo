// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: RrSavedPassword, "Remember password" for the RadioReference
 * sign-in (#1160). A fake host keeps the record as Android's does: bound to a
 * username, answered later through the event loop, and dropped at once by a
 * forget. The account checks run through the real RadioReferenceModel over the
 * captured getUserData replies, beside the real password-manager relay; the
 * last case puts the real sign-in form on top of them. */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMetaType>
#include <QObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <Qt>
#include <QtGlobal>
#include <atomic>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <functional>
#include <memory>
#include <qqml.h>
#include <stdio.h>
#include <stdlib.h>
#include "../test_support/qt_test_paths.h"

#include "app_prefs.h"
#include "decoder_host.h"
#include "imported_files_model.h"
#include "input_commit.h"
#include "key_gate.h"
#include "qml_gc_policy.h"
#include "radio_reference_model.h"
#include "rr_saved_password.h"
#include "settings_recovery.h"
#include "sign_in_autofill.h"

#ifndef DSD_NEO_TEST_RR_FIXTURE_DIR
#error "DSD_NEO_TEST_RR_FIXTURE_DIR must be defined by the build"
#endif

namespace {

using dsd_qt::DecoderHost;
using dsd_qt::RadioReferenceModel;
using dsd_qt::RrSavedPassword;

int g_failures = 0;

constexpr QLatin1String kAlice("SENTINEL_alice");
constexpr QLatin1String kBob("SENTINEL_bob");
constexpr QLatin1String kPassword("SENTINEL_PW_c41");
constexpr QLatin1String kNewer("SENTINEL_PW_9d2");
constexpr QLatin1String kAppKey("SENTINEL_KEY_5a7");

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/** What stays on the device when the app goes. */
struct Device {
    QString username;
    QString password;
    bool unavailable = false;
    bool undeletable = false;
    bool unsavable = false;
};

class VaultHost : public DecoderHost {
  public:
    explicit VaultHost(Device* device) : m_device(device) {}

    bool keeps = true;
    int saves = 0;
    int forgets = 0;
    int commits = 0;
    QStringList submitted; /* every password asked to be saved */
    /* Keeps the next save's answer until release(): it was on its way before anything that happens meanwhile. */
    bool holdAnswer = false;

    void
    release() {
        QString none;
        deliverSavedPassword(m_heldRequest, SavedPasswordSaved, none);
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

    bool
    savedPasswordSupported() const override {
        return keeps;
    }

    bool
    savedPasswordExists() const override {
        return !m_device->password.isEmpty();
    }

    void
    loadSavedPassword(int request, const QString& username) override {
        later([this, request, username] {
            QString password;
            int outcome = SavedPasswordNone;
            if (m_device->unavailable) {
                outcome = SavedPasswordUnavailable;
            } else if (!m_device->password.isEmpty() && m_device->username != username) {
                m_device->password.clear();
                outcome = SavedPasswordUnreadable;
            } else if (!m_device->password.isEmpty()) {
                password = copied(m_device->password);
                outcome = SavedPasswordLoaded;
            }
            deliverSavedPassword(request, outcome, password);
        });
    }

    void
    savePassword(int request, const QString& username, const QString& password) override {
        saves++;
        const QString user = copied(username);
        const QString kept = copied(password);
        submitted.append(kept);
        if (holdAnswer) {
            m_heldRequest = request;
            return;
        }
        later([this, request, user, kept] {
            QString none;
            if (!m_device->unsavable) {
                m_device->username = user;
                m_device->password = kept;
            }
            deliverSavedPassword(request, m_device->unsavable ? SavedPasswordNotSaved : SavedPasswordSaved, none);
        });
    }

    bool
    forgetSavedPassword() override {
        forgets++;
        m_epoch++;
        if (m_device->undeletable) {
            return false;
        }
        m_device->password.clear();
        return true;
    }

    bool
    signInAutofillSupported() const override {
        return true;
    }

    void
    signInAutofillCommit(int token, const QString& username, const QString& password) override {
        (void)token;
        (void)username;
        (void)password;
        commits++;
    }

    void
    fill(int token, const QString& username, const QString& password) {
        QString user = username;
        QString pass = password;
        deliverSignInFill(token, !user.isEmpty(), user, !pass.isEmpty(), pass);
    }

    static QString
    copied(const QString& text) {
        return QString(text.constData(), text.size());
    }

  private:
    template <typename Work>
    void
    later(const Work& work) {
        const int submitted = m_epoch;
        QMetaObject::invokeMethod(
            this,
            [this, submitted, work] {
                if (submitted == m_epoch) {
                    work();
                }
            },
            Qt::QueuedConnection);
    }

    Device* m_device;
    int m_heldRequest = 0;
    int m_epoch = 0;
};

struct Fake {
    QByteArray payload;
    long status = 200;
    std::atomic<int> requests{0};
    QByteArray last;
};

int
fake_perform(void* ctx, const dsd_rr_request* req, dsd_rr_response* resp) {
    auto* fake = static_cast<Fake*>(ctx);
    DSD_MEMSET(resp, 0, sizeof(*resp));
    fake->last = QByteArray(req->body, static_cast<qsizetype>(req->body_len));
    fake->requests++;
    resp->body = static_cast<char*>(malloc(static_cast<size_t>(fake->payload.size()) + 1U));
    if (resp->body == nullptr) {
        resp->status = DSD_RR_ERR_NOMEM;
        return -1;
    }
    DSD_MEMCPY(resp->body, fake->payload.constData(), static_cast<size_t>(fake->payload.size()));
    resp->body[fake->payload.size()] = '\0';
    resp->body_len = static_cast<size_t>(fake->payload.size());
    resp->http_status = fake->status;
    resp->status = DSD_RR_OK;
    return 0;
}

QByteArray
fixture(const char* name) {
    QFile file(QString::fromUtf8(DSD_NEO_TEST_RR_FIXTURE_DIR) + QLatin1Char('/') + QLatin1String(name));
    if (!file.open(QIODevice::ReadOnly)) {
        expect("the fixture opens", false);
        return QByteArray();
    }
    return file.readAll();
}

template <typename Pred>
bool
wait_until(Pred done, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return done();
}

void
settle(const RadioReferenceModel& model) {
    expect("the check settles", wait_until([&model] { return !model.busy(); }));
    for (int i = 0; i < 5; i++) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

void
clear_settings() {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("dsd-neo"),
                       QStringLiteral("dsd-neo-app"));
    settings.clear();
    settings.sync();
}

/** One run of the app over @p device. Members go in reverse: the savers first, the host last. */
struct Run {
    Device* device;
    VaultHost host;
    dsd_qt::AppPrefs prefs;
    dsd_qt::ImportedFilesModel library{&host};
    Fake fake;
    dsd_rr_transport transport{&fake_perform, &fake};
    RadioReferenceModel model{&prefs, &library, &host};
    dsd_qt::SignInAutofill relay{&host, &model, &prefs};
    std::unique_ptr<RrSavedPassword> saved;

    explicit Run(Device* kept, const QString& username = kAlice, bool keeps = true) : device(kept), host(kept) {
        host.keeps = keeps;
        prefs.setRrUsername(username);
        prefs.setRrAppKey(kAppKey);
        accepts();
        model.setTransportForTests(&transport);
        saved = std::make_unique<RrSavedPassword>(&host, &model, &prefs);
    }

    void
    accepts() {
        fake.payload = fixture("user_data.xml");
        fake.status = 200;
    }

    void
    refuses() {
        fake.payload = fixture("fault_auth.xml");
        fake.status = 500;
    }

    void
    pump() {
        settle(model);
    }

    void
    check() {
        model.checkAccount();
        pump();
    }

    /** Typed, remembered, accepted. */
    void
    signIn(const QString& password = kPassword) {
        model.setPassword(password);
        saved->setRemember(true);
        check();
    }
};

void
start_over(Device* device) {
    *device = Device();
    clear_settings();
}

void
test_off_by_default_and_saves_only_an_accepted_sign_in() {
    Device device;
    start_over(&device);
    Run run(&device);
    expect("offered", run.saved->supported());
    expect("and off", !run.saved->remember() && !run.saved->recordExists());
    run.model.setPassword(kPassword);
    run.check();
    expect("nothing is saved while off", run.host.saves == 0);

    run.saved->setRemember(true);
    run.pump();
    expect("turning it on saves the pair just accepted", device.password == kPassword && device.username == kAlice
                                                             && run.saved->recordExists() && run.saved->inUse());
    run.check();
    expect("and a later check does not save it again", run.host.saves == 1);

    run.refuses();
    run.model.setPassword(kNewer);
    expect("a new password is not the saved one", !run.saved->inUse());
    run.check();
    expect("a refused one is not saved", run.host.saves == 1 && device.password == kPassword);
    expect("and a typed one stays held, as before", run.model.hasPassword());

    /* Well-formed, but it names no account. */
    run.fake.status = 200;
    run.fake.payload = fixture("user_data.xml");
    const qsizetype from = run.fake.payload.indexOf("<return");
    const qsizetype to = run.fake.payload.indexOf("</return>");
    run.fake.payload.replace(from, to - from, "<return>");
    run.check();
    expect("an empty answer accepts nothing",
           run.host.saves == 1 && run.model.accountState() == RadioReferenceModel::AccountFailed);

    run.accepts();
    run.model.setPassword(QStringLiteral("SENTINEL_retired"));
    run.model.checkAccount();
    run.model.setPassword(kNewer);
    run.pump();
    expect("a check retired by an edit saves nothing", run.host.saves == 1);
    run.check();
    expect("the next accepted one replaces the record", run.host.saves == 2 && device.password == kNewer);
}

void
test_a_restart_restores_it_without_a_request() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    Run run(&device);
    expect("not before the record has opened", !run.saved->remember() && !run.model.hasPassword());
    run.pump();
    expect("remembered", run.saved->remember() && run.saved->inUse() && run.model.credentialsReady());
    expect("with no request sent",
           run.fake.requests == 0 && run.model.accountState() == RadioReferenceModel::AccountNone);
    QQuickItem input;
    run.relay.track(run.relay.begin(), 2, &input, true);
    run.check();
    expect("the saved password goes out", run.fake.last.contains(kPassword.latin1()));
    expect("and is not saved again", run.host.saves == 0);
    expect("nor offered to the password manager", run.host.commits == 0);
}

void
test_a_typed_password_is_still_offered_to_the_password_manager() {
    Device device;
    start_over(&device);
    Run run(&device);
    QQuickItem input;
    run.relay.track(run.relay.begin(), 2, &input, true);
    run.signIn();
    expect("both sinks hear of it", run.host.commits == 1 && run.host.saves == 1);
}

void
test_forget_and_off() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
        run.saved->setRemember(false);
        expect("off removes the record at once", device.password.isEmpty() && !run.saved->recordExists());
        expect("and keeps the password for this run", run.model.hasPassword() && !run.saved->inUse());
        run.saved->setRemember(true);
        run.pump();
        expect("on again saves it again", device.password == kPassword);

        run.saved->forget();
        expect("forget removes the record", device.password.isEmpty() && !run.saved->remember());
        expect("and drops the password and its verdict",
               !run.model.hasPassword() && run.model.accountState() == RadioReferenceModel::AccountNone);
        const int requests = run.fake.requests;
        run.check();
        run.saved->setRemember(true);
        run.pump();
        expect("nothing is left to send or save", run.fake.requests == requests && device.password.isEmpty());

        /* A save whose "saved" was already on its way. */
        run.host.holdAnswer = true;
        run.signIn();
        expect("a save is out", run.host.submitted.last() == kPassword && !run.saved->recordExists());
        run.saved->forget();
        run.host.release();
        expect("its answer changes nothing after a forget",
               !run.saved->recordExists() && !run.saved->inUse() && !run.saved->remember());
        run.host.holdAnswer = false;

        /* A check on its way. */
        run.saved->setRemember(true);
        run.model.setPassword(kPassword);
        run.model.checkAccount();
        run.saved->forget();
        run.saved->setRemember(true);
        run.pump();
        expect("a check of a forgotten password saves nothing", device.password.isEmpty());

        run.signIn();
        device.undeletable = true;
        run.saved->forget();
        expect("a record that would not go is said to be there",
               run.saved->notDeleted() && run.saved->recordExists() && !run.saved->problemText().isEmpty());
        expect("with the rest forgotten", !run.saved->remember() && !run.model.hasPassword());
        device.undeletable = false;
        run.saved->forget();
        expect("and a retry clears that",
               !run.saved->notDeleted() && run.saved->problemText().isEmpty() && !run.saved->recordExists());
    }
    Run run(&device);
    run.pump();
    expect("nothing comes back", !run.saved->remember() && !run.model.hasPassword());
}

void
test_a_password_stays_with_its_username() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
        run.prefs.setRrUsername(kBob);
        expect("another username removes the record", device.password.isEmpty());
        expect("and the password, before anything can send it",
               !run.model.hasPassword() && !run.model.credentialsReady());

        run.model.setPassword(kNewer);
        run.prefs.setRrUsername(kAlice);
        expect("one not accepted yet goes as well", !run.model.hasPassword());
        run.model.setPassword(kNewer);
        run.check();
        expect("and is saved for the name it was accepted with",
               device.username == kAlice && device.password == kNewer);

        /* Behind the signal's back. */
        QSettings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("dsd-neo"), QStringLiteral("dsd-neo-app"))
            .setValue(QStringLiteral("rr/username"), QString(kBob));
        dsd_rr_auth auth;
        expect("a request never pairs it with another name", !run.model.fillAuth(&auth) && auth.password[0] == '\0');
    }
    {
        /* A restored backup named Bob before the app looked. */
        Run run(&device, kBob);
        run.pump();
        expect("another account's record turns nothing on", !run.saved->remember() && !run.model.hasPassword());
        expect("and is gone", !run.saved->recordExists() && device.password.isEmpty());
        run.model.setPassword(kNewer);
        run.check();
        expect("so Bob's sign-in is not saved unasked", run.host.saves == 0);
    }
    device.username = kAlice;
    device.password = kPassword;
    device.unavailable = true;
    Run run(&device, QString());
    expect("settings with no account leave no record, even one that cannot be opened", device.password.isEmpty());
    run.pump();
    expect("and nothing to forget", !run.saved->recordExists());
}

void
test_a_late_load_stays_out_of_a_form_in_use() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    {
        Run run(&device);
        run.saved->fieldTouched();
        run.pump();
        expect("after a field took the focus", !run.model.hasPassword() && !run.saved->remember());
        expect("the record is still there to forget", run.saved->recordExists());
    }
    {
        Run run(&device);
        run.model.setPassword(kNewer);
        run.pump();
        run.check();
        expect("after a password was entered", run.fake.last.contains(kNewer.latin1()) && !run.saved->remember());
    }
    {
        Run run(&device);
        run.saved->forget();
        run.pump();
        expect("after a forget", !run.model.hasPassword() && device.password.isEmpty());
    }
}

void
test_a_refused_saved_password_is_asked_for_again() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    Run run(&device);
    run.pump();
    run.refuses();
    run.check();
    expect("the verdict stands", run.model.accountState() == RadioReferenceModel::AccountRejected);
    expect("and the error", run.model.errorIsAuth());
    expect("the password is not kept for another try", !run.model.hasPassword() && !run.saved->inUse());
    expect("the record is, until a sign-in replaces it", device.password == kPassword && run.saved->recordExists());
    run.accepts();
    run.model.setPassword(kNewer);
    run.check();
    expect("which an accepted one does", device.password == kNewer && run.saved->inUse());
}

/* What the model's signals set off comes back in while it is still telling: the outcome must be the later wish. */
void
test_reentrant_handlers() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    {
        /* Forgotten the moment it appears. */
        Run run(&device);
        const auto once = QObject::connect(&run.model, &RadioReferenceModel::credentialsChanged, [&run] {
            if (run.model.hasPassword()) {
                run.saved->forget();
            }
        });
        run.pump();
        QObject::disconnect(once);
        expect("a forget during the restore stands",
               !run.saved->remember() && !run.saved->inUse() && !run.model.hasPassword() && device.password.isEmpty());
        run.model.setPassword(kNewer);
        run.check();
        expect("and nothing is saved after it", run.host.saves == 0);
        run.signIn(kPassword);
    }
    {
        /* Asked again the moment it is refused. */
        Run run(&device);
        run.pump();
        run.refuses();
        QObject::connect(&run.model, &RadioReferenceModel::accountStateChanged, &run.model, [&run] {
            if (run.model.accountState() == RadioReferenceModel::AccountRejected) {
                run.model.checkAccount();
            }
        });
        run.check();
        expect("a refused saved password is not sent twice", run.fake.requests == 1);
        expect("and no check is left hanging", !run.model.checkingAccount() && !run.model.busy());
    }
    {
        /* Renamed the moment it is accepted. */
        Run run(&device, kAlice, false);
        run.model.setPassword(kPassword);
        QObject::connect(&run.model, &RadioReferenceModel::accountStateChanged, &run.model, [&run] {
            if (run.model.accountState() == RadioReferenceModel::AccountVerified) {
                run.prefs.setRrUsername(kBob);
            }
        });
        run.check();
        dsd_rr_auth auth;
        expect("an accepted password does not follow a new name", !run.model.fillAuth(&auth));
    }
}

/* Settings on a scratch copy (#828) start empty: typing the account in again is no change of it. */
void
test_scratch_settings_keep_the_record() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    const QString root = QFileInfo(QFileInfo(QSettings(QSettings::IniFormat, QSettings::UserScope,
                                                       QStringLiteral("dsd-neo"), QStringLiteral("dsd-neo-app"))
                                                 .fileName())
                                       .path())
                             .path();
    dsd_qt::SettingsRecoveryEnv unreadable;
    unreadable.readFailsAfter = [](const QString&) { return 3; };
    unreadable.writeFails = [](const char*, const QString&) { return true; };
    dsd_qt::recover_settings_files(unreadable);
    expect("the settings are on a scratch copy", dsd_qt::settings_recovery_scratch());
    Run run(&device);
    run.pump();
    expect("nothing is loaded or offered", !run.saved->supported() && !run.model.hasPassword());
    run.prefs.setRrUsername(kBob);
    run.prefs.setRrUsername(kAlice);
    expect("typing a name there removes nothing", device.password == kPassword && run.saved->recordExists());
    run.saved->forget();
    expect("Forget still does", device.password.isEmpty() && !run.saved->recordExists());
    /* As the next start finds them. */
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, root);
    dsd_qt::recover_settings_files();
}

/* An expired subscription is a sign-in accepted, but not one to keep. */
void
test_an_expired_account_is_not_saved() {
    Device device;
    start_over(&device);
    Run run(&device);
    run.fake.payload.replace("11-24-2999", "11-24-2001");
    run.model.setPassword(kPassword);
    run.saved->setRemember(true);
    run.check();
    expect("expired, and not saved",
           run.model.accountState() == RadioReferenceModel::AccountExpired && run.host.saves == 0);
}

void
test_problems_are_said_and_nothing_is_lost() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        device.unsavable = true;
        run.signIn();
        expect("a save that failed says so", !run.saved->problemText().isEmpty() && !run.saved->recordExists());
        expect("the sign-in still works", run.model.accountState() == RadioReferenceModel::AccountVerified);
        device.unsavable = false;
        run.check();
        expect("the next check saves", device.password == kPassword && run.saved->problemText().isEmpty());
    }
    device.unavailable = true;
    {
        Run run(&device);
        run.pump();
        expect("a record that cannot be opened now stays",
               run.saved->recordExists() && !run.saved->remember() && !run.saved->problemText().isEmpty());
    }
    device.unavailable = false;
    Run run(&device);
    run.pump();
    expect("and serves the next start", run.saved->inUse());
}

void
test_a_host_that_keeps_none() {
    Device device;
    start_over(&device);
    Run run(&device, kAlice, false);
    run.saved->setRemember(true);
    run.model.setPassword(kPassword);
    run.check();
    run.saved->forget();
    run.prefs.setRrUsername(kBob);
    expect("offers nothing and is asked nothing",
           !run.saved->supported() && !run.saved->remember() && run.host.saves == 0 && run.host.forgets == 0);
}

void
test_an_answer_outlives_no_one() {
    Device device;
    start_over(&device);
    Run run(&device);
    run.signIn();
    run.model.clearPassword();
    run.saved = std::make_unique<RrSavedPassword>(&run.host, &run.model, &run.prefs);
    run.saved.reset(); /* its load is still queued */
    run.pump();
    expect("an answer with nobody to take it is dropped", !run.model.hasPassword());
}

/** The real sign-in form over the real model, relay and saver. */
void
test_the_form() {
    Device device;
    start_over(&device);
    {
        Run run(&device);
        run.signIn();
    }
    Run run(&device);
    qmlRegisterSingletonInstance("DsdNeo", 1, 0, "PressGate", dsd_qt::PressGate::instance());
    QQmlEngine engine;
    QQmlContext* context = engine.rootContext();
    context->setContextProperty(QStringLiteral("prefs"), &run.prefs);
    context->setContextProperty(QStringLiteral("radioReference"), &run.model);
    context->setContextProperty(QStringLiteral("signInAutofill"), &run.relay);
    context->setContextProperty(QStringLiteral("rrSavedPassword"), run.saved.get());
    context->setContextProperty(QStringLiteral("inputCommit"), new dsd_qt::InputCommit(&engine));
    context->setContextProperty(QStringLiteral("decoderHost"), &run.host);
    QQmlComponent component(&engine);
    component.setData("import QtQuick\nimport QtQuick.Window\nimport \"qrc:/dsdneo/qml\"\n"
                      "Window { width: 360; height: 800; visible: true\n"
                      "  RadioReferenceAccountEditor { objectName: \"form\"; width: 320; active: true } }\n",
                      QUrl(QStringLiteral("qrc:/dsdneo/qml/form_test.qml")));
    std::unique_ptr<QObject> root(component.create());
    auto* window = qobject_cast<QQuickWindow*>(root.get());
    if (window == nullptr) {
        DSD_FPRINTF(stderr, "%s\n", component.errorString().toUtf8().constData());
        expect("the form loads", false);
        return;
    }
    window->requestActivate();
    (void)wait_until([window] { return window->isActive(); });
    auto* form = root->findChild<QObject*>(QStringLiteral("form"));
    auto* password = root->findChild<QObject*>(QStringLiteral("radioReferencePasswordField"));
    auto* username = root->findChild<QObject*>(QStringLiteral("radioReferenceUsernameField"));
    auto* forget = root->findChild<QObject*>(QStringLiteral("radioReferenceForgetPasswordButton"));
    if (form == nullptr || password == nullptr || username == nullptr || forget == nullptr) {
        expect("the form has its parts", false);
        return;
    }
    run.pump();
    expect("a restored password is named as saved",
           password->property("placeholderText").toString() == QStringLiteral("Saved on this device"));
    expect("and never shown", password->property("text").toString().isEmpty());
    expect("Forget is on offer", forget->property("visible").toBool());

    /* Passing through the fields of a sign-in that is already complete asks nothing. */
    auto* nameInput = qvariant_cast<QQuickItem*>(username->property("input"));
    auto* passInput = qvariant_cast<QQuickItem*>(password->property("input"));
    nameInput->forceActiveFocus();
    passInput->forceActiveFocus();
    nameInput->forceActiveFocus();
    run.pump();
    expect("a field only visited checks nothing", run.fake.requests == 0);

    /* A manager's fill of the username alone: the saved password does not follow it. */
    const int requests = run.fake.requests;
    run.host.fill(form->property("autofillToken").toInt(), kBob, QString());
    run.pump();
    expect("a username-only fill sends nobody's password", run.fake.requests == requests && !run.model.hasPassword());

    /* Settings keeps its draft after the check; a username edit must not commit it again. */
    password->setProperty("text", QString(kPassword));
    expect("the draft is committed", QMetaObject::invokeMethod(form, "commitPassword"));
    run.check();
    expect("accepted for Bob", run.model.accountState() == RadioReferenceModel::AccountVerified);
    expect("its draft is not kept in the field", password->property("text").toString().isEmpty());
    expect("which names what is held",
           password->property("placeholderText").toString() == QStringLiteral("Saved on this device"));
    username->setProperty("text", QString(kAlice));
    QMetaObject::invokeMethod(form, "commitUsername");
    expect("held no more", !run.model.hasPassword());

    /* Remember turned on over an older accepted password, with a new one still in the field: only that one is saved. */
    auto* input = qvariant_cast<QQuickItem*>(password->property("input"));
    run.saved->setRemember(false);
    run.model.setPassword(kPassword);
    run.check();
    run.host.submitted.clear();
    run.refuses();
    input->forceActiveFocus();
    password->setProperty("text", QString(kNewer));
    QMetaObject::invokeMethod(form, "rememberToggled", Q_ARG(QVariant, true));
    run.pump();
    expect("a refused new password saves nothing, the older one included", run.host.submitted.isEmpty());
    run.accepts();
    run.check();
    expect("what was typed is what is saved", device.password == kNewer && device.username == kAlice);
    expect("and nothing else was", run.host.submitted == QStringList{QString(kNewer)});

    /* The held password, already accepted, typed once more and shown: it is not left standing in the field. */
    input->forceActiveFocus();
    password->setProperty("text", QString(kNewer));
    form->setProperty("revealed", true);
    nameInput->forceActiveFocus();
    expect("a password retyped goes from the field too",
           password->property("text").toString().isEmpty() && !form->property("revealed").toBool());

    /* A check that did not get through leaves the draft; passing over it asks nothing more. */
    run.fake.payload = QByteArray();
    input->forceActiveFocus();
    password->setProperty("text", QString(kPassword));
    nameInput->forceActiveFocus();
    run.pump();
    expect("not accepted, so it stays", password->property("text").toString() == QString(kPassword));
    const int failed = run.fake.requests;
    input->forceActiveFocus();
    nameInput->forceActiveFocus();
    run.pump();
    expect("and is not checked again by being passed over", run.fake.requests == failed);
    run.accepts();
    run.check();

    /* A manager's fill of the password alone, with a new username typed and not left yet: held for the new one. */
    nameInput->forceActiveFocus();
    username->setProperty("text", QString(kBob));
    run.host.fill(form->property("autofillToken").toInt(), QString(), kNewer);
    run.pump();
    expect("the pair on screen is what was checked", run.prefs.rrUsername() == kBob
                                                         && run.fake.last.contains(kBob.latin1())
                                                         && run.fake.last.contains(kNewer.latin1()));
    expect("and accepted", run.model.accountState() == RadioReferenceModel::AccountVerified);

    /* And of the username alone, over a password typed for Bob and not left yet. */
    run.host.submitted.clear();
    input->forceActiveFocus();
    password->setProperty("text", QStringLiteral("SENTINEL_for_bob"));
    const int beforeRename = run.fake.requests;
    run.host.fill(form->property("autofillToken").toInt(), kAlice, QString());
    run.pump();
    expect("Bob's draft is not sent or saved for Alice", run.fake.requests == beforeRename
                                                             && run.host.submitted.isEmpty()
                                                             && password->property("text").toString().isEmpty());

    /* Forget with a draft in the field. */
    input->forceActiveFocus();
    password->setProperty("text", QStringLiteral("SENTINEL_draft"));
    const int before = run.fake.requests;
    const int token = form->property("autofillToken").toInt();
    QMetaObject::invokeMethod(form, "forgetTapped");
    run.pump();
    expect("forget sends and saves nothing", run.fake.requests == before && device.password.isEmpty());
    expect("and clears the draft", password->property("text").toString().isEmpty() && !run.model.hasPassword());
    run.host.fill(token, QString(), kPassword);
    run.pump();
    expect("a fill made for the form before it is not applied", !run.model.hasPassword());
}

} // namespace

int
main(int argc, char** argv) {
    dsd_qt::applyQmlGcPolicy();
    QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));
    QCoreApplication::setApplicationName(QStringLiteral("rr-saved-password-test"));
    dsd_test_qt_isolate_paths();

    test_off_by_default_and_saves_only_an_accepted_sign_in();
    test_a_restart_restores_it_without_a_request();
    test_a_typed_password_is_still_offered_to_the_password_manager();
    test_forget_and_off();
    test_a_password_stays_with_its_username();
    test_a_late_load_stays_out_of_a_form_in_use();
    test_a_refused_saved_password_is_asked_for_again();
    test_reentrant_handlers();
    test_scratch_settings_keep_the_record();
    test_an_expired_account_is_not_saved();
    test_problems_are_said_and_nothing_is_lost();
    test_a_host_that_keeps_none();
    test_an_answer_outlives_no_one();
    test_the_form();

    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "UI_QT_RR_SAVED_PASSWORD: OK\n");
    return 0;
}
