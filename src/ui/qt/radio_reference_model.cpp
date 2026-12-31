// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QHash>
#include <QSet>
#include <QTemporaryDir>
#include <algorithm>
#include <utility>
#include "radio_reference_model.h"
#include "site_groups.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QLatin1Char>
#include <QLatin1String>
#include <QPointer>
#include <QSaveFile>
#include <QStringList>
#include <QVariant>
#include <Qt>

#include <memory>
#include <stdint.h>
#include <stdlib.h>
#include <type_traits>
#include <vector>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>

#include "app_prefs.h"
#include "decoder_host.h"
#include "freq_mhz.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "location_requests.h"
#include "qstring_scrub.h"
#include "teardown_trace.h"

namespace dsd_qt {

namespace {

/* Literal names only: json_store_path() does not sanitize, so a system name or a
 * talkgroup label must never be interpolated into a staging path. */
constexpr const char kStagingDir[] = "rr_staging";
constexpr const char kStagingGroup[] = "group.csv";
constexpr const char kStagingChan[] = "chan.csv";

/** @brief How many talkgroups the preview shows. */
constexpr int kTalkgroupSampleMax = 8;

QString
staging_dir_path() {
    return json_store_path(QLatin1String(kStagingDir));
}

/**
 * @brief Overwrite a byte buffer this scope owns outright, then drop it.
 *
 * Unlike scrub_qstring(), this is not best effort: data() detaches if it has
 * to, and the write then lands in the buffer that is about to be freed.
 */
void
scrub_bytes(QByteArray& bytes) {
    volatile char* p = bytes.data();
    for (qsizetype i = 0; i < bytes.size(); i++) {
        p[i] = '\0';
    }
    bytes.clear();
}

/**
 * @brief Overwrite a credential buffer the optimizer cannot elide.
 *
 * DSD_MEMSET is __builtin_memset and may be dropped as a dead store on a buffer
 * that is never read again, which is exactly this case.
 */
void
scrub_auth(dsd_rr_auth* auth) {
    volatile unsigned char* p = reinterpret_cast<volatile unsigned char*>(auth);
    for (size_t i = 0; i < sizeof(*auth); i++) {
        p[i] = 0U;
    }
}

/**
 * @brief Format integer Hz as MHz text, exactly and without floating point.
 *
 * @param hz Frequency in Hz.
 * @return e.g. "851.0125", or empty when there is no frequency.
 */
QString
hz_to_mhz_text(long long hz) {
    char buf[32];
    if (dsd_rr_hz_to_mhz_text(hz, buf, sizeof buf) != 0) {
        return QString();
    }
    return QString::fromUtf8(buf);
}

/** @brief Copy a fixed-size C field into a QString. */
QString
field(const char* text) {
    return QString::fromUtf8(text);
}

/** @brief Copy a fixed-size C field into a QString, never reading past @p capacity. */
QString
bounded_field(const char* text, size_t capacity) {
    const char* end = std::find(text, text + capacity, '\0');
    return QString::fromUtf8(text, static_cast<qsizetype>(end - text));
}

/** @brief Free a completion result with the free function its shape needs. */
void
free_country_list(dsd_rr_country_list* p) {
    dsd_rr_country_list_free(p);
    free(p);
}

QVariantList
to_warning_list(const dsd_rr_warning_list& warnings) {
    QVariantList out;
    for (size_t i = 0; i < warnings.count; i++) {
        out.append(field(warnings.items[i].text));
    }
    return out;
}

/**
 * @brief Whether @p utf8 stands for @p text exactly, as a C string and read back.
 *
 * A NUL would end it early, and half a surrogate pair or a leading byte-order mark (a paste from a file) does not
 * survive the conversion: something other than what was entered would be sent, compared or kept.
 */
bool
sendable(const QString& text, const QByteArray& utf8) {
    QString back = QString::fromUtf8(utf8);
    const bool same = !utf8.contains('\0') && back == text;
    scrub_qstring(back);
    return same;
}

/** @brief Map a runtime status onto the UI's error kinds. */
int
error_kind_for(dsd_rr_status status) {
    switch (status) {
        case DSD_RR_OK: return RadioReferenceModel::NoError;
        case DSD_RR_ERR_AUTH: return RadioReferenceModel::AuthError;
        case DSD_RR_ERR_SUBSCRIPTION: return RadioReferenceModel::SubscriptionError;
        case DSD_RR_ERR_NETWORK: return RadioReferenceModel::NetworkError;
        case DSD_RR_ERR_HTTP:
        case DSD_RR_ERR_SOAP_FAULT: return RadioReferenceModel::ServerError;
        case DSD_RR_ERR_PARSE: return RadioReferenceModel::ParseError;
        case DSD_RR_ERR_CANCELLED: return RadioReferenceModel::CancelledError;
        case DSD_RR_ERR_UNSUPPORTED: return RadioReferenceModel::UnsupportedError;
        default: return RadioReferenceModel::ConfigError;
    }
}

/** @brief Whether @p errorKind is RadioReference refusing the credentials a request was sent with. */
bool
is_refusal(int errorKind) {
    return errorKind == RadioReferenceModel::AuthError || errorKind == RadioReferenceModel::SubscriptionError;
}

} // namespace

/* ------------------------------------------------------------------------- */
/* Request and reply plumbing                                                 */
/* ------------------------------------------------------------------------- */

/**
 * A verified account check's own credentials, for the verified sink.
 *
 * Both strings are built from the request's C buffers and never shared with
 * anything outside this struct, so scrub_qstring() reaches their real storage - unless
 * a sink copied one, which is then the sink's to scrub.
 */
struct RadioReferenceModel::VerifiedCredentials {
    QString username;
    QString password;

    VerifiedCredentials() = default;
    VerifiedCredentials(const VerifiedCredentials&) = delete;
    VerifiedCredentials& operator=(const VerifiedCredentials&) = delete;

    void
    wipe() {
        scrub_qstring(username);
        scrub_qstring(password);
    }

    ~VerifiedCredentials() { wipe(); }
};

/**
 * One completion, already converted off the worker thread.
 *
 * Site, talkgroup and category payloads keep their C form because the generators
 * read the structs rather than the QVariant views. They travel as shared_ptr so the data
 * is released even when the queued call is dropped - which happens when the
 * model is destroyed between the callback and the event loop.
 */
struct RadioReferenceModel::Reply {
    Fetch kind = FetchUserData;
    quint64 generation = 0;
    quint64 credRevision = 0;
    int errorKind = NoError;
    QString errorText;
    QVariantList list;
    QVariantMap map;
    std::shared_ptr<dsd_rr_site_list> sites;
    std::shared_ptr<dsd_rr_talkgroup_list> talkgroups;
    std::shared_ptr<dsd_rr_talkgroup_cat_list> categories;
    /* A successful account check only. Shared, so every copy of the reply the
     * queued call makes holds the one instance, scrubbed when the last goes -
     * delivered or dropped. */
    std::shared_ptr<VerifiedCredentials> credentials;
};

/** Per-request context handed to the C callback as its user pointer. */
struct RadioReferenceModel::Request {
    QPointer<RadioReferenceModel> model;
    dsd_rr_client* client = nullptr;
    Fetch kind = FetchUserData;
    quint64 generation = 0;
    quint64 credRevision = 0;
    dsd_rr_auth auth{};

    ~Request() { scrub_auth(&auth); }
};

namespace {

/** @brief Convert a country list, then release it. */
QVariantList
take_countries(void* result) {
    QVariantList out;
    auto* list = static_cast<dsd_rr_country_list*>(result);
    for (size_t i = 0; i < list->count; i++) {
        QVariantMap row;
        row.insert(QStringLiteral("coid"), list->items[i].coid);
        row.insert(QStringLiteral("name"), field(list->items[i].name));
        row.insert(QStringLiteral("code"), field(list->items[i].code));
        out.append(row);
    }
    free_country_list(list);
    return out;
}

QVariantList
take_states(void* result) {
    QVariantList out;
    auto* list = static_cast<dsd_rr_state_list*>(result);
    for (size_t i = 0; i < list->count; i++) {
        QVariantMap row;
        row.insert(QStringLiteral("stid"), list->items[i].stid);
        row.insert(QStringLiteral("name"), field(list->items[i].name));
        row.insert(QStringLiteral("code"), field(list->items[i].code));
        out.append(row);
    }
    dsd_rr_state_list_free(list);
    free(list);
    return out;
}

QVariantList
take_counties(void* result) {
    QVariantList out;
    auto* list = static_cast<dsd_rr_county_list*>(result);
    for (size_t i = 0; i < list->count; i++) {
        QVariantMap row;
        row.insert(QStringLiteral("ctid"), list->items[i].ctid);
        row.insert(QStringLiteral("name"), field(list->items[i].county_name));
        row.insert(QStringLiteral("stateName"), field(list->items[i].state_name));
        out.append(row);
    }
    dsd_rr_county_list_free(list);
    free(list);
    return out;
}

QVariantList
take_systems(void* result) {
    QVariantList out;
    auto* list = static_cast<dsd_rr_trs_list*>(result);
    for (size_t i = 0; i < list->count; i++) {
        QVariantMap row;
        row.insert(QStringLiteral("sid"), list->items[i].sid);
        row.insert(QStringLiteral("name"), field(list->items[i].name));
        row.insert(QStringLiteral("city"), field(list->items[i].city));
        /* Numeric IDs on the wire; the descriptions are resolved once a system
         * is opened, because that is the only place they are needed. */
        row.insert(QStringLiteral("typeId"), list->items[i].type_id);
        row.insert(QStringLiteral("flavorId"), list->items[i].flavor_id);
        out.append(row);
    }
    dsd_rr_trs_list_free(list);
    free(list);
    return out;
}

QVariantList
take_categories(void* result) {
    QVariantList out;
    auto* list = static_cast<dsd_rr_talkgroup_cat_list*>(result);
    for (size_t i = 0; i < list->count; i++) {
        QVariantMap row;
        row.insert(QStringLiteral("tgCid"), list->items[i].tg_cid);
        row.insert(QStringLiteral("name"), field(list->items[i].name));
        out.append(row);
    }
    return out;
}

QVariantMap
take_zip(void* result) {
    auto* info = static_cast<dsd_rr_zip_info*>(result);
    QVariantMap map;
    map.insert(QStringLiteral("zipCode"), info->zip_code);
    map.insert(QStringLiteral("stid"), info->stid);
    map.insert(QStringLiteral("ctid"), info->ctid);
    map.insert(QStringLiteral("city"), field(info->city));
    free(info);
    return map;
}

QVariantMap
take_user_info(void* result) {
    auto* info = static_cast<dsd_rr_user_info*>(result);
    QVariantMap map;
    /* subExpireDate only. The username is never echoed back: it is a credential,
     * and the UI already holds the copy the user typed. */
    map.insert(QStringLiteral("subExpire"), field(info->sub_expire));
    free(info);
    return map;
}

/**
 * @brief Resolve a system's numeric IDs and classify it. WORKER THREAD ONLY.
 *
 * dsd_rr_get_support_maps() blocks for up to three round trips and mutates the
 * client's unsynchronized cache, so it belongs on the worker thread and nowhere
 * else. Calling it from the GUI thread would both stall the UI and race the
 * cache against the very worker that fills it.
 */
QVariantMap
take_details(void* result, dsd_rr_client* client, const dsd_rr_auth* auth, dsd_rr_error* err) {
    auto* details = static_cast<dsd_rr_trs_details*>(result);
    QVariantMap map;
    /* Straight field copies, read from the record rather than from the resolved
     * struct: they carry no policy, and this keeps them right whatever the
     * resolver leaves behind when the support-map fetch fails. */
    map.insert(QStringLiteral("name"), field(details->name));
    map.insert(QStringLiteral("city"), field(details->city));
    map.insert(QStringLiteral("hasCustomBandplan"), details->bandplan_count > 0);

    if (details->sysid_count > 0) {
        map.insert(QStringLiteral("sysid"), field(details->sysids[0].sysid));
        map.insert(QStringLiteral("wacn"), field(details->sysids[0].wacn));
    }
    /* The system's geography (Trs.sState, Trs.sCounty), kept for the saved systems' places. */
    QVariantList stateIds;
    for (size_t i = 0; i < details->state_count; i++) {
        stateIds.append(details->state_ids[i]);
    }
    QVariantList countyIds;
    for (size_t i = 0; i < details->county_count; i++) {
        countyIds.append(details->county_ids[i]);
    }
    map.insert(QStringLiteral("stateIds"), stateIds);
    map.insert(QStringLiteral("countyIds"), countyIds);

    dsd_rr_system_info info;
    DSD_MEMSET(&info, 0, sizeof(info));
    /* DSD_MEMSET leaves DSD_RR_PROTO_P25 here: UNSUPPORTED is the LAST
     * enumerator of dsd_rr_protocol, not the first. */
    info.protocol = DSD_RR_PROTO_UNSUPPORTED;
    if (dsd_rr_system_info_resolve(client, auth, details, &info, err) == 0) {
        map.insert(QStringLiteral("typeDescr"), field(info.type_descr));
        map.insert(QStringLiteral("flavorDescr"), field(info.flavor_descr));
        map.insert(QStringLiteral("voiceDescr"), field(info.voice_descr));
        map.insert(QStringLiteral("esk"), info.record_says_esk != 0);
    }
    map.insert(QStringLiteral("protocol"), static_cast<int>(info.protocol));
    /* QML tells a protocol by its stable provenance token ("tetra"), never by the enum's number or the type text;
       empty for an unsupported system. */
    const char* token = dsd_rr_protocol_token(info.protocol);
    map.insert(QStringLiteral("protocolToken"), token != nullptr ? QString::fromLatin1(token) : QString());
    map.insert(QStringLiteral("supported"), info.protocol != DSD_RR_PROTO_UNSUPPORTED);

    dsd_rr_trs_details_free(details);
    free(details);
    return map;
}

/**
 * @brief Fill @p summary's count, encryption counts and sample from the talkgroups the group file would hold.
 *
 * As the writer does: a row it skips (dsd_rr_talkgroup_writable(): no usable ID, or one the protocol cannot carry)
 * and a repeated ID after its first row never reach the file, so the preview neither counts nor shows them.
 */
void
summarize_talkgroups(const dsd_rr_talkgroup_list& talkgroups, dsd_rr_protocol protocol, QVariantMap* summary) {
    QSet<uint32_t> seen;
    int count = 0;
    int encCount = 0;
    int partialCount = 0;
    QVariantList sample;
    for (size_t i = 0; i < talkgroups.count; i++) {
        const dsd_rr_talkgroup& tg = talkgroups.items[i];
        if (dsd_rr_talkgroup_writable(&tg, protocol) == 0 || seen.contains(tg.tg_dec)) {
            continue;
        }
        seen.insert(tg.tg_dec);
        count++;
        if (tg.enc >= 2) {
            encCount++;
        } else if (tg.enc == 1) {
            partialCount++;
        }
        if (sample.size() < kTalkgroupSampleMax) {
            QVariantMap row;
            row.insert(QStringLiteral("dec"), static_cast<qulonglong>(tg.tg_dec));
            row.insert(QStringLiteral("name"), tg.alpha_tag[0] != '\0' ? field(tg.alpha_tag) : field(tg.description));
            row.insert(QStringLiteral("enc"), tg.enc);
            sample.append(row);
        }
    }
    summary->insert(QStringLiteral("count"), count);
    summary->insert(QStringLiteral("encCount"), encCount);
    summary->insert(QStringLiteral("partialEncCount"), partialCount);
    summary->insert(QStringLiteral("sample"), sample);
}

} // namespace

void
RadioReferenceModel::convertResult(const Request& request, void* result, Reply* reply) {
    /* WORKER THREAD. The C result becomes the reply's, one way or another: the
     * small shapes are converted and released here, while sites, talkgroups and
     * categories keep their C form under a shared_ptr whose deleter runs even if the queued
     * call is never delivered. */
    switch (request.kind) {
        case FetchUserData: reply->map = take_user_info(result); break;
        case FetchZip: reply->map = take_zip(result); break;
        case FetchCountries: reply->list = take_countries(result); break;
        case FetchStates: reply->list = take_states(result); break;
        case FetchCounties: reply->list = take_counties(result); break;
        case FetchSystems: reply->list = take_systems(result); break;
        case FetchDetails: {
            dsd_rr_error support;
            DSD_MEMSET(&support, 0, sizeof(support));
            reply->map = take_details(result, request.client, &request.auth, &support);
            if (support.status == DSD_RR_ERR_AUTH) {
                /* The support tables are asked for with the same sign-in, and their refusal is one. */
                reply->errorKind = AuthError;
                reply->errorText = field(support.detail);
            }
            break;
        }
        case FetchTalkgroupCats:
            reply->categories = std::shared_ptr<dsd_rr_talkgroup_cat_list>(
                static_cast<dsd_rr_talkgroup_cat_list*>(result), [](dsd_rr_talkgroup_cat_list* p) {
                    dsd_rr_talkgroup_cat_list_free(p);
                    free(p);
                });
            reply->list = take_categories(result);
            break;
        case FetchSites:
            reply->sites =
                std::shared_ptr<dsd_rr_site_list>(static_cast<dsd_rr_site_list*>(result), [](dsd_rr_site_list* p) {
                    dsd_rr_site_list_free(p);
                    free(p);
                });
            break;
        case FetchTalkgroups:
            reply->talkgroups = std::shared_ptr<dsd_rr_talkgroup_list>(static_cast<dsd_rr_talkgroup_list*>(result),
                                                                       [](dsd_rr_talkgroup_list* p) {
                                                                           dsd_rr_talkgroup_list_free(p);
                                                                           free(p);
                                                                       });
            break;
        default: break;
    }
}

void
RadioReferenceModel::onFetchDone(void* user, dsd_rr_status status, const dsd_rr_error* err, void* result) {
    /* WORKER THREAD. Nothing here may touch a member: the conversion is pure,
     * and everything else is marshalled to the GUI thread. */
    std::unique_ptr<Request> request(static_cast<Request*>(user));
    if (!request) {
        return;
    }

    Reply reply;
    reply.kind = request->kind;
    reply.generation = request->generation;
    reply.credRevision = request->credRevision;
    reply.errorKind = error_kind_for(status);
    if (status != DSD_RR_OK) {
        /* Server text only. dsd_rr_error::detail is sanitized by the client and
         * never echoes the request body, which carries the password. */
        reply.errorText = (err != nullptr) ? field(err->detail) : QString();
    } else if (result != nullptr) {
        convertResult(*request, result, &reply);
    }
    if (request->kind == FetchCountries && reply.errorKind == AuthError) {
        /* The one request that carries no sign-in: whatever this is, it is no refusal of one. */
        reply.errorKind = ServerError;
        reply.errorText = tr("RadioReference reported an error");
    }
    if (status == DSD_RR_OK && request->kind == FetchUserData) {
        /* The credentials RadioReference just accepted, copied out before the
         * request - and its auth - is scrubbed and freed below. Whatever the
         * fields hold by the time this lands may already be different. */
        const dsd_rr_auth& auth = request->auth;
        reply.credentials = std::make_shared<VerifiedCredentials>();
        reply.credentials->username = bounded_field(auth.username, sizeof(auth.username));
        reply.credentials->password = bounded_field(auth.password, sizeof(auth.password));
    }

    QPointer<RadioReferenceModel> model = request->model;
    QMetaObject::invokeMethod(
        model,
        [model, reply]() {
            if (model.isNull()) {
                return;
            }
            model->applyReply(reply);
        },
        Qt::QueuedConnection);
}

/* ------------------------------------------------------------------------- */
/* Construction                                                               */
/* ------------------------------------------------------------------------- */

RadioReferenceModel::RadioReferenceModel(AppPrefs* prefs, ImportedFilesModel* importedFiles, DecoderHost* host,
                                         QObject* parent)
    : QObject(parent), m_prefs(prefs), m_importedFiles(importedFiles), m_host(host) {
    DSD_MEMSET(&m_siteData, 0, sizeof(m_siteData));
    DSD_MEMSET(&m_talkgroupData, 0, sizeof(m_talkgroupData));
    m_client = dsd_rr_client_create(nullptr);

    /* AppDataLocation is persistent storage on Android, not cache, so a process
     * kill between the library commit and the staging remove leaves a file
     * behind. Sweep it here rather than trusting a queued cleanup: this model
     * installs no aboutToQuit handler, and Android tears the engine down with a
     * queued exit that drops pending invocations. */
    (void)json_store_remove_tree(staging_dir_path());

    if (m_importedFiles != nullptr && m_importedFiles->shared()) {
        connect(m_importedFiles, &ImportedFilesModel::importFinished, this, &RadioReferenceModel::onSharedFinished);
    }
    if (m_prefs != nullptr) {
        connect(m_prefs, &AppPrefs::rrUsernameChanged, this, &RadioReferenceModel::onUsernameChanged);
        connect(m_prefs, &AppPrefs::rrAppKeyChanged, this, &RadioReferenceModel::onCredentialEdited);
    }
}

RadioReferenceModel::~RadioReferenceModel() {
    const TeardownStage stage("~RadioReferenceModel");
    /* FIRST statement after the stage marker, which only times this body: this
     * cancels everything in flight and joins the worker, so no callback can still
     * be running when the members below are destroyed. The same rule
     * ~CallHistoryModel() follows for its save pool. */
    dsd_rr_client_destroy(m_client);
    m_client = nullptr;
    cancelLocation();

    dsd_rr_site_list_free(&m_siteData);
    dsd_rr_talkgroup_list_free(&m_talkgroupData);
    dsd_rr_talkgroup_cat_list_free(&m_talkgroupCatData);
    scrub_qstring(m_password);
}

/* ------------------------------------------------------------------------- */
/* Credentials                                                                */
/* ------------------------------------------------------------------------- */

bool
// cppcheck-suppress functionStatic -- a Q_PROPERTY READ accessor cannot be static
RadioReferenceModel::available() const {
    return dsd_rr_available() != 0;
}

bool
// cppcheck-suppress functionStatic -- a Q_PROPERTY READ accessor cannot be static
RadioReferenceModel::buildHasAppKey() const {
    const char* builtin = dsd_rr_builtin_app_key();
    return builtin != nullptr && builtin[0] != '\0';
}

QByteArray
RadioReferenceModel::chooseAppKey(const char* builtin, const QString& override) {
    /* Named local, not a temporary: dsd_rr_choose_app_key() returns one of its
     * two arguments, so the chosen key can point into `stored`. */
    const QByteArray stored = override.toUtf8();
    const char* chosen = dsd_rr_choose_app_key(builtin, stored.constData());
    /* The stored one whole, a NUL in it included, so fillAuth() can refuse what a C string would cut short. */
    return chosen == stored.constData() ? stored : QByteArray(chosen);
}

bool
RadioReferenceModel::hasAppKey() const {
    /* Asked through the same choice fillAuth() sends, so "is there a key" and
     * "which key" can never answer from different rules. */
    const QString override = (m_prefs != nullptr) ? m_prefs->rrAppKey() : QString();
    return !chooseAppKey(dsd_rr_builtin_app_key(), override).isEmpty();
}

bool
RadioReferenceModel::credentialsReady() const {
    const bool haveUser = (m_prefs != nullptr) && !m_prefs->rrUsername().isEmpty();
    return haveUser && !m_password.isEmpty() && passwordFitsUsername() && hasAppKey();
}

bool
RadioReferenceModel::passwordFitsUsername() const {
    return m_passwordOwner.isEmpty() || (m_prefs != nullptr && m_prefs->rrUsername() == m_passwordOwner);
}

bool
RadioReferenceModel::wipePassword() {
    const bool held = !m_password.isEmpty();
    scrub_qstring(m_password);
    m_passwordRestored = false;
    m_passwordOwner.clear();
    return held;
}

void
RadioReferenceModel::setPassword(const QString& password) {
    if (m_password == password) {
        /* Typed or filled, even if it is the restored one again: from now on it is the person's, kept as theirs is. */
        m_passwordRestored = false;
        return;
    }
    (void)wipePassword();
    m_password = password;
    m_passwordOwner = m_prefs != nullptr ? m_prefs->rrUsername() : QString();
    onCredentialEdited();
    Q_EMIT passwordChanged();
}

bool
RadioReferenceModel::restorePassword(const QString& username, const QString& password) {
    if (password.isEmpty() || !m_password.isEmpty() || m_prefs == nullptr || username.isEmpty()
        || m_prefs->rrUsername() != username) {
        return false;
    }
    /* A deep copy: the caller scrubs its own, and a shared buffer would detach instead. */
    m_password = QString(password.constData(), password.size());
    m_passwordRestored = true;
    m_passwordOwner = username;
    onCredentialEdited();
    Q_EMIT passwordChanged();
    return true;
}

void
RadioReferenceModel::clearPassword() {
    if (!wipePassword()) {
        return;
    }
    onCredentialEdited();
    Q_EMIT passwordChanged();
}

bool
RadioReferenceModel::dropRefusedPassword() {
    if (!m_passwordRestored) {
        return false;
    }
    (void)wipePassword();
    m_credRevision++;
    return true;
}

void
RadioReferenceModel::onUsernameChanged() {
    if (m_passwordOwner.isEmpty() && !m_password.isEmpty()) {
        m_passwordOwner = m_prefs->rrUsername();
    }
    const bool dropped = !passwordFitsUsername() && wipePassword();
    onCredentialEdited();
    if (dropped) {
        Q_EMIT passwordChanged();
    }
}

void
RadioReferenceModel::noteRefusal(quint64 revision, const QString& detail) {
    if (revision != m_credRevision) {
        return;
    }
    const bool dropped = dropRefusedPassword();
    const quint64 after = m_credRevision;
    const bool checking = m_accountState == AccountChecking;
    /* Before the check is retired, which then leaves the verdict alone: nothing in between says "not checked". */
    setAccountState(AccountRejected);
    /* Before the batch goes too: a library refresh it ends reads why from the error. */
    if (after == m_credRevision) {
        setError(AuthError, detail);
    }
    if ((checking || (dropped && m_outstanding > 0)) && after == m_credRevision) {
        /* Requests already queued carry the refused password, which the model itself no longer holds. */
        retireBatch(QString());
    }
    if (dropped) {
        Q_EMIT credentialsChanged();
        Q_EMIT passwordChanged();
    }
}

void
RadioReferenceModel::onCredentialEdited() {
    m_credRevision++;
    /* The check in flight is asking about credentials that are gone, so its
     * verdict - "Account verified." above all - must never land. Retired
     * quietly: nobody pressed cancel, so "Cancelled." would be a lie. Any other
     * fetch says nothing about the account and is left to finish. */
    if (m_accountState == AccountChecking) {
        retireBatch(QString());
    }
    setAccountState(AccountNone);
    Q_EMIT credentialsChanged();
}

void
RadioReferenceModel::addVerifiedSink(const QObject* owner, VerifiedSink sink) {
    removeVerifiedSink(owner);
    m_verifiedSinks.push_back(OwnedSink{owner, std::move(sink)});
}

void
RadioReferenceModel::removeVerifiedSink(const QObject* owner) {
    m_verifiedSinks.erase(std::remove_if(m_verifiedSinks.begin(), m_verifiedSinks.end(),
                                         [owner](const OwnedSink& entry) { return entry.owner == owner; }),
                          m_verifiedSinks.end());
}

void
RadioReferenceModel::passVerifiedCredentials(const VerifiedSink& sink) const {
    if (m_accountState != AccountVerified || m_password.isEmpty() || m_passwordOwner.isEmpty()
        || !passwordFitsUsername()) {
        return;
    }
    VerifiedCredentials held;
    held.username = QString(m_passwordOwner.constData(), m_passwordOwner.size());
    held.password = QString(m_password.constData(), m_password.size());
    sink(held.username, held.password, m_passwordRestored);
}

bool
RadioReferenceModel::appKeySendable() const {
    /* A built-in key is checked when the build is configured, and the stored one is not sent then. */
    return buildHasAppKey() || sendable(m_prefs->rrAppKey(), m_prefs->rrAppKey().toUtf8());
}

QString
RadioReferenceModel::credentialProblem() const {
    if (m_prefs == nullptr || !credentialsReady()) {
        /* Names only what can actually be missing. A key in force - baked in
         * or stored as an override - is never the gap, and a keyed build
         * offers no field to supply one, so naming it sends the user hunting
         * for something they cannot enter. */
        return hasAppKey() ? tr("Enter your RadioReference username and password first.")
                           : tr("Enter your RadioReference username, password and application key first.");
    }
    dsd_rr_auth auth;
    if (fillAuth(&auth)) {
        scrub_auth(&auth);
        return {};
    }
    const QString username = m_prefs->rrUsername();
    QByteArray password = m_password.toUtf8();
    const bool passwordSendable = sendable(m_password, password);
    const bool passwordFits = static_cast<size_t>(password.size()) < sizeof(auth.password);
    scrub_bytes(password);
    if (!sendable(username, username.toUtf8()) || !passwordSendable) {
        return tr("That RadioReference username or password holds a character that cannot be sent.");
    }
    if (!appKeySendable()) {
        return tr("That RadioReference application key holds a character that cannot be sent.");
    }
    if (static_cast<size_t>(username.toUtf8().size()) >= sizeof(auth.username)) {
        return tr("That RadioReference username is too long.");
    }
    return passwordFits ? tr("That RadioReference application key is too long.")
                        : tr("That RadioReference password is too long.");
}

void
RadioReferenceModel::setAccountState(int state, const QString& message) {
    if (m_accountState == state && m_accountMessage == message) {
        return;
    }
    m_accountState = state;
    m_accountMessage = message;
    Q_EMIT accountStateChanged();
}

bool
RadioReferenceModel::fillAuth(dsd_rr_auth* auth) const {
    DSD_MEMSET(auth, 0, sizeof(*auth));
    if (m_prefs == nullptr || !credentialsReady()) {
        return false;
    }

    const QByteArray user = m_prefs->rrUsername().toUtf8();
    /* toUtf8() allocates a buffer this scope solely owns, so unlike the QString
     * it came from it can genuinely be overwritten - and it holds the password
     * in cleartext until it is. */
    QByteArray password = m_password.toUtf8();
    /* The baked key wins wherever there is one - see chooseAppKey(). Hiding the
     * field alone left a stored override still outranking the key, which made a
     * stale one - entered under a keyless build, still in the shared QSettings
     * after a keyed one is installed over it - break every request with no way
     * to reach it. Ignored rather than erased, so a keyless build run later
     * still finds the user's own key where they left it. */
    const QByteArray key = chooseAppKey(dsd_rr_builtin_app_key(), m_prefs->rrAppKey());

    const bool whole = sendable(m_prefs->rrUsername(), user) && sendable(m_password, password) && appKeySendable();
    const bool fits = whole && static_cast<size_t>(user.size()) < sizeof(auth->username)
                      && static_cast<size_t>(password.size()) < sizeof(auth->password)
                      && static_cast<size_t>(key.size()) < sizeof(auth->app_key);
    if (fits) {
        DSD_MEMCPY(auth->username, user.constData(), static_cast<size_t>(user.size()));
        DSD_MEMCPY(auth->password, password.constData(), static_cast<size_t>(password.size()));
        DSD_MEMCPY(auth->app_key, key.constData(), static_cast<size_t>(key.size()));
    }
    scrub_bytes(password);
    return fits;
}

/* ------------------------------------------------------------------------- */
/* Status                                                                     */
/* ------------------------------------------------------------------------- */

void
RadioReferenceModel::setStatus(const QString& status) {
    if (m_statusText == status) {
        return;
    }
    m_statusText = status;
    Q_EMIT statusChanged();
}

void
RadioReferenceModel::setError(int kind, const QString& text) {
    if (m_errorKind == kind && m_errorText == text) {
        return;
    }
    m_errorKind = kind;
    m_errorText = text;
    Q_EMIT statusChanged();
}

/* ------------------------------------------------------------------------- */
/* Request lifecycle                                                          */
/* ------------------------------------------------------------------------- */

void
RadioReferenceModel::startBatch(const QString& status) {
    /* Over before anything is emitted: a handler can begin another one. */
    const EndedRefresh ended = forgetRefresh();
    /* Retire anything still in flight: its reply carries the old generation and
     * will be dropped, and cancelling saves the transfer. */
    for (const quint64 id : m_pendingIds) {
        (void)dsd_rr_cancel(m_client, id);
    }
    m_pendingIds.clear();
    const bool wasBusy = busy();
    cancelLocation();
    m_outstanding = 0;
    m_systemPending = 0;
    m_generation++;
    m_errorKind = NoError;
    m_errorText.clear();
    m_statusText = status;
    Q_EMIT statusChanged();
    if (wasBusy) {
        Q_EMIT busyChanged();
    }
    /* A check in flight was just cancelled with the rest; checkAccount() itself
     * never gets here while Checking, so this only ever retires someone else's. */
    if (m_accountState == AccountChecking) {
        setAccountState(AccountNone);
    }
    /* Whatever the user just asked for retires a refresh still in flight;
     * refreshRow() records its own state after the loadSystem() that calls this,
     * so this can only ever see the previous one. Last, so the signal it emits
     * observes a consistent batch state. */
    abandonRefresh(ended);
}

void
RadioReferenceModel::abandonRefresh(const EndedRefresh& ended) {
    QVariantMap result;
    result.insert(QStringLiteral("ok"), false);
    result.insert(QStringLiteral("error"), QStringLiteral("abandoned"));
    answerRefresh(ended, result);
}

RadioReferenceModel::Request*
RadioReferenceModel::beginFetch(Fetch kind) {
    if (m_client == nullptr) {
        setError(UnsupportedError, tr("This build cannot reach RadioReference."));
        return nullptr;
    }

    auto* request = new Request;
    request->model = this;
    request->client = m_client;
    request->kind = kind;
    request->generation = m_generation;
    request->credRevision = m_credRevision;
    if (!fillAuth(&request->auth)) {
        delete request;
        setError(ConfigError, credentialProblem());
        return nullptr;
    }
    return request;
}

void
RadioReferenceModel::endFetch(quint64 id, Request* request) {
    if (request == nullptr) {
        return;
    }
    if (id == 0U) {
        delete request;
        setError(NetworkError, tr("The RadioReference request could not be started."));
        return;
    }
    m_pendingIds.append(id);
    m_outstanding++;
    if (m_outstanding == 1) {
        Q_EMIT busyChanged();
    }
}

void
RadioReferenceModel::cancel() {
    retireBatch(tr("Cancelled."));
}

void
RadioReferenceModel::retireBatch(const QString& status) {
    const EndedRefresh ended = forgetRefresh(); // as in startBatch()
    for (const quint64 id : m_pendingIds) {
        (void)dsd_rr_cancel(m_client, id);
    }
    m_pendingIds.clear();
    const bool wasBusy = busy();
    cancelLocation();
    m_outstanding = 0;
    m_systemPending = 0;
    m_generation++;
    setStatus(status);
    if (wasBusy) {
        Q_EMIT busyChanged();
    }
    /* Only a check in flight is retired with the batch. A finished verdict is
     * about the credentials, which a cancel does not change; an edit resets it
     * in onCredentialEdited() instead. */
    if (m_accountState == AccountChecking) {
        setAccountState(AccountNone);
    }
    /* A cancel is an action like any other: the bumped generation drops every
     * reply, so finishSystemLoad() - and with it completeRefresh() - can never
     * run for this batch. Without this the library caller waits forever. */
    abandonRefresh(ended);
}

void
RadioReferenceModel::closeSystem() {
    /* A load still in flight carries the live generation, so its replies would
     * land after this and finishSystemLoad() would republish the system with
     * the sid clearSystem() just zeroed - a fully populated system no view can
     * show, because the screen's stage predicate is sid > 0. cancel() is the
     * retirement the rest of this class uses: it drops the replies, settles
     * busy, and answers a library refresh riding on the same batch instead of
     * leaving it waiting for a finishSystemLoad() that must not run. */
    if (m_systemPending > 0) {
        cancel();
    }
    clearSystem();
    /* The retired error described the system just closed; keeping it would put
     * a stale failure over the results list the user went back to. */
    setError(NoError, QString());
}

/* ------------------------------------------------------------------------- */
/* Requests                                                                   */
/* ------------------------------------------------------------------------- */

void
RadioReferenceModel::checkAccount() {
    if (m_accountState == AccountChecking) {
        /* Already asking about exactly these credentials: any edit since would
         * have reset the state. A second request would only cancel the first
         * and restart the wait. */
        return;
    }
    startBatch(tr("Checking your RadioReference account…"));
    Request* request = beginFetch(FetchUserData);
    if (request == nullptr) {
        setAccountState(AccountFailed, m_errorText);
        return;
    }
    const quint64 id = dsd_rr_fetch_user_data(m_client, &request->auth, &onFetchDone, request);
    if (id != 0U) {
        /* Before endFetch(), so the busyChanged() it emits already sees it. */
        setAccountState(AccountChecking);
    }
    endFetch(id, request);
    if (id == 0U) {
        setAccountState(AccountFailed, m_errorText);
    }
}

QVariantList
rr_site_freqs_hz(const dsd_rr_site& site) {
    static_assert(kSiteFreqMaxHz == static_cast<qint64>(DSD_TRUNK_FREQ_MAX_HZ), "the import's frequency ceiling");
    std::vector<qint64> freqs;
    for (size_t i = 0; site.freqs != nullptr && i < site.freq_count; i++) {
        const long long hz = site.freqs[i].freq_hz;
        if (hz >= kSiteFreqMinHz && hz <= kSiteFreqMaxHz) {
            freqs.push_back(static_cast<qint64>(hz));
        }
    }
    std::sort(freqs.begin(), freqs.end());
    freqs.erase(std::unique(freqs.begin(), freqs.end()), freqs.end());
    QVariantList out;
    out.reserve(static_cast<qsizetype>(freqs.size()));
    for (const qint64 hz : freqs) {
        out.append(hz);
    }
    return out;
}

QVariantMap
rr_site_place(const QList<int>& countyIds, const QVariantList& systemStateIds) {
    QVariantList counties;
    QSet<int> seen;
    for (const int ctid : countyIds) {
        if (ctid > 0 && !seen.contains(ctid)) {
            seen.insert(ctid);
            counties.append(QVariantMap{{QStringLiteral("ctid"), ctid}});
        }
    }
    QVariantList candidates;
    seen.clear();
    for (const QVariant& value : systemStateIds) {
        bool ok = false;
        const int stid = value.toInt(&ok);
        if (ok && stid > 0 && !seen.contains(stid)) {
            seen.insert(stid);
            candidates.append(stid);
        }
    }
    if (counties.isEmpty() && candidates.isEmpty()) {
        return QVariantMap();
    }
    /* One state is the place's state outright; with several, which one a county is in is only known once a name
     * lookup links it. */
    const QVariantList states = candidates.size() == 1
                                    ? QVariantList{QVariantMap{{QStringLiteral("stid"), candidates.first()}}}
                                    : QVariantList();
    return {{QStringLiteral("states"), states},
            {QStringLiteral("counties"), counties},
            {QStringLiteral("candidateStates"), candidates}};
}

QString
rr_zip_from_postal(const QString& postalCode, const QString& countryCode) {
    if (countryCode != QStringLiteral("US") || postalCode.size() != 5) {
        return {};
    }
    const bool digits = std::all_of(postalCode.cbegin(), postalCode.cend(),
                                    [](QChar c) { return c >= QLatin1Char('0') && c <= QLatin1Char('9'); });
    return digits ? postalCode : QString();
}

namespace {
/* This model's name with the one-shot location broker. */
QString
location_requester() {
    return QStringLiteral("radioReference");
}
} // namespace

void
RadioReferenceModel::setLocationRequests(LocationRequests* requests) {
    if (m_locationRequests == requests) {
        return;
    }
    cancelLocation();
    if (m_locationRequests != nullptr) {
        disconnect(m_locationRequests, nullptr, this, nullptr);
    }
    m_locationRequests = requests;
    if (requests != nullptr) {
        connect(requests, &LocationRequests::answered, this, &RadioReferenceModel::onLocationAnswered);
        connect(requests, &LocationRequests::ended, this, &RadioReferenceModel::onLocationEnded);
    }
}

void
RadioReferenceModel::cancelLocation() {
    const qint64 id = m_locationRequestId;
    m_locationRequestId = 0;
    if (id != 0 && m_locationRequests != nullptr) {
        m_locationRequests->cancel(id);
    }
}

void
RadioReferenceModel::lookupNearby() {
    startBatch(tr("Finding your location…"));
    if (m_host == nullptr || !m_host->locationSupported() || m_locationRequests == nullptr) {
        setError(UnsupportedError, tr("Location is not supported on this platform."));
        return;
    }
    m_locationGeneration = m_generation;
    // The broker gives up any other requester's request first, and answers this one by its id.
    m_locationRequestId = m_locationRequests->requestCurrent(location_requester());
    Q_EMIT busyChanged();
}

void
RadioReferenceModel::onLocationAnswered(const QString& requester, qint64 id, const QVariantMap& result) {
    if (requester != location_requester()) {
        return;
    }
    applyLocation(
        id, result.value(QStringLiteral("fixOk")).toBool(), result.value(QStringLiteral("lat")).toDouble(),
        result.value(QStringLiteral("lon")).toDouble(), result.value(QStringLiteral("accuracyM")).toDouble(),
        result.value(QStringLiteral("fixAtMs")).toLongLong(), result.value(QStringLiteral("geocodeOk")).toBool(),
        result.value(QStringLiteral("postalCode")).toString(), result.value(QStringLiteral("countryCode")).toString(),
        result.value(QStringLiteral("error")).toString());
}

/* Ended unanswered: the platform cancelled it (#782), or another requester's newer request took over. Neither failed,
 * so the lookup settles with no error. */
void
RadioReferenceModel::onLocationEnded(const QString& requester, qint64 id) {
    if (requester == location_requester()) {
        applyLocationCancelled(id);
    }
}

/* A lookup the platform ended unanswered (#782): it settles like a result, with no error, since nothing failed. */
void
RadioReferenceModel::applyLocationCancelled(qint64 id) {
    if (id == 0 || id != m_locationRequestId || m_locationGeneration != m_generation) {
        return;
    }
    m_locationRequestId = 0;
    Q_EMIT busyChanged();
    setStatus(QString());
}

void
RadioReferenceModel::applyLocation(qint64 id, bool fixOk, double lat, double lon, double accuracyM, qint64 fixAtMs,
                                   bool geocodeOk, const QString& postal, const QString& country,
                                   const QString& error) {
    if (id == 0 || id != m_locationRequestId || m_locationGeneration != m_generation) {
        return;
    }
    m_locationRequestId = 0;
    Q_EMIT busyChanged();
    setStatus(QString());
    if (fixOk && m_prefs != nullptr) {
        m_prefs->setLocationFix(lat, lon, fixAtMs, accuracyM);
    }
    if (!fixOk || !geocodeOk) {
        setError(ConfigError, error.isEmpty() ? tr("Location lookup failed; use Browse.") : error);
        return;
    }
    const QString zip = rr_zip_from_postal(postal, country);
    if (zip.isEmpty()) {
        setError(ConfigError, tr("RadioReference looks up US ZIP codes only; use Browse for %1.")
                                  .arg(country.isEmpty() ? tr("this location") : country));
        return;
    }
    lookupZip(zip);
}

void
RadioReferenceModel::lookupZip(const QString& zip) {
    startBatch(tr("Looking up %1…").arg(zip));
    Request* request = beginFetch(FetchZip);
    if (request == nullptr) {
        return;
    }
    /* Checked here as well as in the client: the async entry point folds "not a
     * ZIP code" into the same 0 it returns for "queue full", and endFetch() maps
     * every 0 to "the request could not be started" - a network banner for a
     * purely local input problem. */
    bool ok = false;
    const int value = zip.trimmed().toInt(&ok);
    if (!ok || value <= 0 || value > 99999) {
        delete request;
        setError(ConfigError, tr("That is not a ZIP code."));
        return;
    }
    const QByteArray text = zip.trimmed().toUtf8();
    endFetch(dsd_rr_fetch_zipcode_info(m_client, &request->auth, text.constData(), &onFetchDone, request), request);
}

void
RadioReferenceModel::loadCountries() {
    startBatch(tr("Loading countries…"));
    Request* request = beginFetch(FetchCountries);
    if (request == nullptr) {
        return;
    }
    endFetch(dsd_rr_fetch_countries(m_client, &request->auth, &onFetchDone, request), request);
}

void
RadioReferenceModel::loadCountryStates(int coid) {
    startBatch(tr("Loading states…"));
    Request* request = beginFetch(FetchStates);
    if (request == nullptr) {
        return;
    }
    endFetch(dsd_rr_fetch_country_states(m_client, &request->auth, coid, &onFetchDone, request), request);
}

void
RadioReferenceModel::loadStateCounties(int stid) {
    startBatch(tr("Loading counties…"));
    Request* request = beginFetch(FetchCounties);
    if (request == nullptr) {
        return;
    }
    endFetch(dsd_rr_fetch_state_counties(m_client, &request->auth, stid, &onFetchDone, request), request);
}

void
RadioReferenceModel::loadStateSystems(int stid) {
    startBatch(tr("Loading systems…"));
    Request* request = beginFetch(FetchSystems);
    if (request == nullptr) {
        return;
    }
    endFetch(dsd_rr_fetch_state_trs(m_client, &request->auth, stid, &onFetchDone, request), request);
}

void
RadioReferenceModel::loadCountySystems(int ctid) {
    startBatch(tr("Loading systems…"));
    Request* request = beginFetch(FetchSystems);
    if (request == nullptr) {
        return;
    }
    endFetch(dsd_rr_fetch_county_trs(m_client, &request->auth, ctid, &onFetchDone, request), request);
}

void
RadioReferenceModel::loadSystem(int sid) {
    startBatch(tr("Loading system %1…").arg(sid));
    clearSystem();
    m_sid = sid;

    /* All four go on the worker at once; it runs them in order, so the details
     * (and with them the classification) always land before the sites they
     * describe. The preview is assembled once, when the last one arrives. */
    struct {
        Fetch kind;
        uint64_t (*fetch)(dsd_rr_client*, const dsd_rr_auth*, int, dsd_rr_done_cb, void*);
    } const calls[] = {
        {FetchDetails, &dsd_rr_fetch_trs_details},
        {FetchSites, &dsd_rr_fetch_trs_sites},
        {FetchTalkgroups, &dsd_rr_fetch_trs_talkgroups},
        {FetchTalkgroupCats, &dsd_rr_fetch_trs_talkgroup_cats},
    };

    for (const auto& call : calls) {
        Request* request = beginFetch(call.kind);
        const quint64 id = request != nullptr ? call.fetch(m_client, &request->auth, sid, &onFetchDone, request) : 0U;
        if (request != nullptr) {
            endFetch(id, request);
        }
        if (id == 0U) {
            /* The system is the four together: without one of them a load would look complete with no sites or no
             * talkgroups. beginFetch() or endFetch() has said why; the ones already submitted are retired. */
            dropBatchReplies();
            return;
        }
        m_systemPending++;
    }
}

void
RadioReferenceModel::dropBatchReplies() {
    m_systemPending = 0;
    for (const quint64 id : m_pendingIds) {
        (void)dsd_rr_cancel(m_client, id);
    }
    m_pendingIds.clear();
    m_generation++;
    if (m_outstanding > 0) {
        m_outstanding = 0;
        Q_EMIT busyChanged();
    }
}

/* ------------------------------------------------------------------------- */
/* Completion                                                                 */
/* ------------------------------------------------------------------------- */

void
RadioReferenceModel::clearSystem() {
    m_sid = 0;
    m_protocol = DSD_RR_PROTO_UNSUPPORTED;
    m_recordSaysSimulcast = false;
    m_recordSaysEsk = false;
    dsd_rr_site_list_free(&m_siteData);
    dsd_rr_talkgroup_list_free(&m_talkgroupData);
    dsd_rr_talkgroup_cat_list_free(&m_talkgroupCatData);
    m_sites.clear();
    m_systemDetails.clear();
    m_talkgroupSummary.clear();
    m_batchPlans.clear();
    m_batchGroupText.clear();
    m_batchGroupReuse.clear();
    Q_EMIT systemChanged();
}

bool
RadioReferenceModel::applySystemReply(const Reply& reply) {
    switch (reply.kind) {
        case FetchDetails:
            m_systemDetails = reply.map;
            m_protocol = static_cast<dsd_rr_protocol>(reply.map.value(QStringLiteral("protocol")).toInt());
            m_recordSaysEsk = reply.map.value(QStringLiteral("esk")).toBool();
            break;
        case FetchSites:
            if (reply.sites) {
                dsd_rr_site_list_free(&m_siteData);
                m_siteData = *reply.sites;
                /* Ownership moves here; blank the shared copy so its deleter has
                 * nothing left to release. */
                DSD_MEMSET(reply.sites.get(), 0, sizeof(*reply.sites));
            }
            break;
        case FetchTalkgroups:
            if (reply.talkgroups) {
                dsd_rr_talkgroup_list_free(&m_talkgroupData);
                m_talkgroupData = *reply.talkgroups;
                DSD_MEMSET(reply.talkgroups.get(), 0, sizeof(*reply.talkgroups));
            }
            break;
        case FetchTalkgroupCats:
            if (reply.categories) {
                dsd_rr_talkgroup_cat_list_free(&m_talkgroupCatData);
                m_talkgroupCatData = *reply.categories;
                DSD_MEMSET(reply.categories.get(), 0, sizeof(*reply.categories));
            }
            m_talkgroupSummary.insert(QStringLiteral("categories"), reply.list);
            break;
        default: return false;
    }

    /* The preview is assembled once, when the last of the four lands. */
    if (m_systemPending > 0) {
        m_systemPending--;
    }
    if (m_systemPending == 0) {
        finishSystemLoad();
    }
    return true;
}

bool
RadioReferenceModel::applyListReply(const Reply& reply) {
    switch (reply.kind) {
        case FetchUserData: applyAccountVerified(reply); return true;
        case FetchCountries: m_countries = reply.list; break;
        case FetchStates: m_states = reply.list; break;
        case FetchCounties: m_counties = reply.list; break;
        case FetchSystems:
            /* A fresh results list retires the loaded system: the screen shows
             * one stage or the other, and the user who just searched asked for
             * the list. Without this the results landed invisibly behind the
             * stale system. */
            if (m_sid != 0 || !m_systemDetails.isEmpty()) {
                clearSystem();
            }
            m_systems = reply.list;
            break;
        default: return false;
    }
    Q_EMIT listsChanged();
    return true;
}

void
RadioReferenceModel::applyAccountVerified(const Reply& reply) {
    if (reply.credRevision != m_credRevision) {
        /* Defensive: an edit retires the check in flight, so its reply is
         * already dropped by generation. Should one ever get here, the verdict
         * is about credentials that no longer exist - publish none of it. */
        setStatus(QString());
        return;
    }
    setStatus(tr("Account verified."));
    /* applyAccountVerdict() has already made the state Verified. */
    if (reply.credentials) {
        /* A copy, so a sink that replaces or removes itself mid-call does not
         * destroy the function it is running in. */
        const std::vector<OwnedSink> sinks = m_verifiedSinks;
        const bool restored = m_passwordRestored;
        for (const OwnedSink& entry : sinks) {
            if (entry.sink) {
                entry.sink(reply.credentials->username, reply.credentials->password, restored);
            }
        }
        reply.credentials->wipe();
    }
}

void
RadioReferenceModel::applyAccountVerdict(const Reply& reply, bool current) {
    if (!current) {
        return;
    }
    if (reply.kind != FetchUserData) {
        /* Any other fetch speaks for the account only when RadioReference
         * refuses these credentials (the password changed on the website, the
         * subscription lapsed): the form must not go on saying "Account
         * verified." next to a notice that says otherwise. */
        if (reply.errorKind == AuthError) {
            setAccountState(AccountRejected);
        } else if (reply.errorKind == SubscriptionError) {
            setAccountState(AccountExpired);
        } else if (reply.errorKind == NoError && reply.kind != FetchCountries && m_accountState == AccountRejected) {
            /* Answered with the very sign-in refused before: that refusal no longer stands. */
            setAccountState(AccountNone);
            if (m_errorKind == AuthError) {
                setError(NoError, QString());
            }
        }
        return;
    }
    switch (reply.errorKind) {
        case NoError: setAccountState(AccountVerified); break;
        case AuthError: setAccountState(AccountRejected); break;
        case SubscriptionError: setAccountState(AccountExpired); break;
        default: setAccountState(AccountFailed, reply.errorText); break;
    }
}

void
RadioReferenceModel::applyFailure(const Reply& reply, bool stillCurrent, bool dropped) {
    /* One failure retires the whole batch. Its siblings are still in flight
     * and carry this generation, so applySystemReply() would run
     * finishSystemLoad() once for each of them - m_systemPending is already
     * zero, so its "the last one landed" test passes every time - publishing
     * a system assembled from whatever happened to arrive on top of the
     * error. Bump the generation to drop them, and settle the busy state
     * here because the decrements that would have done it never run. */
    const EndedRefresh ended = forgetRefresh(); // as in startBatch()
    dropBatchReplies();
    /* A refusal of credentials since edited (a fetch an edit left running)
     * blames values that were never sent with the new ones: it settles the
     * batch and says nothing. */
    if (!is_refusal(reply.errorKind) || stillCurrent) {
        setError(reply.errorKind, reply.errorText);
    }
    setStatus(QString());
    if (dropped) {
        Q_EMIT credentialsChanged();
        Q_EMIT passwordChanged();
    }
    /* finishSystemLoad() will never run for this batch, so the caller would
     * otherwise wait for an answer that never comes. */
    answerRefresh(ended, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("open")}});
}

void
RadioReferenceModel::applyReply(const Reply& reply) {
    if (reply.generation != m_generation) {
        /* The user moved on; a stale reply must not overwrite fresh state. A refusal of the saved password still held is
         * no matter of what they moved on to: it must not go out again. */
        if (reply.errorKind == AuthError && m_passwordRestored) {
            noteRefusal(reply.credRevision, reply.errorText);
        }
        return;
    }

    const bool current = reply.credRevision == m_credRevision;
    const bool dropped = current && reply.errorKind == AuthError && dropRefusedPassword();
    const quint64 revision = m_credRevision;

    /* Before busy settles, so nothing that reacts to busy going false ever
     * finds the check still Checking. */
    applyAccountVerdict(reply, current);

    if (m_outstanding > 0) {
        m_outstanding--;
        if (m_outstanding == 0) {
            m_pendingIds.clear();
            Q_EMIT busyChanged();
        }
    }

    if (reply.errorKind != NoError) {
        applyFailure(reply, current && revision == m_credRevision, dropped);
        return;
    }

    if (reply.kind == FetchZip) {
        /* A ZIP only resolves IDs; the useful answer is the county's system
         * list, so chain straight into it without asking the user twice. */
        setStatus(reply.map.value(QStringLiteral("city")).toString());
        loadCountySystems(reply.map.value(QStringLiteral("ctid")).toInt());
        return;
    }
    if (applyListReply(reply)) {
        return;
    }
    (void)applySystemReply(reply);
}

void
RadioReferenceModel::finishSystemLoad() {
    dsd_rr_talkgroups_apply_categories(&m_talkgroupData, &m_talkgroupCatData);
    m_recordSaysSimulcast = false;

    QVariantList rows;
    // How many listed sites carry each id, counted once for the whole list (dsd_rr_site_id_count()'s rule).
    QHash<int, int> idUses;
    for (size_t i = 0; i < m_siteData.count; i++) {
        idUses[m_siteData.items[i].site_db_id]++;
    }
    for (size_t i = 0; i < m_siteData.count; i++) {
        const dsd_rr_site& site = m_siteData.items[i];
        QVariantMap row;
        /* siteNumber, never siteId: two database rows can share one RF site, and
         * siteId means nothing to a user. */
        row.insert(QStringLiteral("siteNumber"), site.site_number);
        /* The database id, for matching a loaded site against saved ones (#962: Add sites marks those already on the
         * card); never shown. */
        row.insert(QStringLiteral("siteId"), site.site_db_id);
        /* Another listed site has this id, so neither can be told apart by it (dsd_rr_site_id_count()): Add sites
         * shows the row as unavailable rather than as Saved, and an import of it is refused. */
        row.insert(QStringLiteral("idShared"), site.site_db_id > 0 && idUses.value(site.site_db_id) > 1);
        row.insert(QStringLiteral("descr"), field(site.descr));
        row.insert(QStringLiteral("zoneNumber"), site.zone_number);
        row.insert(QStringLiteral("zoneDescr"), field(site.zone_descr));
        row.insert(QStringLiteral("modulation"), field(site.modulation));
        row.insert(QStringLiteral("freqCount"), static_cast<int>(site.freq_count));
        row.insert(QStringLiteral("controlFreqMhz"), hz_to_mhz_text(dsd_rr_site_control_freq_hz(&site)));
        row.insert(QStringLiteral("simulcast"), dsd_rr_site_is_simulcast(&site) != 0);
        /* Both empty for a trunked system; a conventional repeater list is
         * unreadable without them. The colour code is display-only: dsd_opts has
         * no field for it because DMR decodes it off air. */
        row.insert(QStringLiteral("freqMhz"), hz_to_mhz_text(dsd_rr_site_first_freq_hz(&site)));
        row.insert(QStringLiteral("colorCode"), site.freq_count > 0 ? field(site.freqs[0].color_code) : QString());
        if (dsd_rr_site_is_simulcast(&site) != 0) {
            m_recordSaysSimulcast = true;
        }
        rows.append(row);
    }
    m_sites = rows;

    summarize_talkgroups(m_talkgroupData, m_protocol, &m_talkgroupSummary);
    if (!m_talkgroupSummary.contains(QStringLiteral("categories"))) {
        m_talkgroupSummary.insert(QStringLiteral("categories"), QVariantList());
    }

    m_systemDetails.insert(QStringLiteral("sid"), m_sid);
    m_systemDetails.insert(QStringLiteral("simulcast"), m_recordSaysSimulcast);
    m_systemDetails.insert(QStringLiteral("conventional"), conventional());
    m_systemDetails.insert(QStringLiteral("siteCount"), static_cast<int>(m_siteData.count));

    setStatus(QString());
    Q_EMIT systemChanged();
    const QVariantList stateIds = m_systemDetails.value(QStringLiteral("stateIds")).toList();
    if (!stateIds.isEmpty()) {
        Q_EMIT systemPlaceIdsReady(stateIds);
    }

    if (m_refreshRow >= 0) {
        completeRefresh();
    }
}

void
RadioReferenceModel::setTransportForTests(const dsd_rr_transport* transport) {
    dsd_rr_client_set_transport(m_client, transport);
}

/* ------------------------------------------------------------------------- */
/* Preview and import                                                         */
/* ------------------------------------------------------------------------- */

bool
RadioReferenceModel::generateFiles(const QList<dsd_rr_site>& chosen, int encryptionPolicy, QVariantMap* plan,
                                   QVariantList* warnings) const {
    dsd_rr_warning_list generated;
    DSD_MEMSET(&generated, 0, sizeof(generated));

    char* chanText = nullptr;
    size_t chanLen = 0;
    if (dsd_rr_generate_chan_csv(m_protocol, chosen.constData(), static_cast<size_t>(chosen.size()), &chanText,
                                 &chanLen, &generated)
        != 0) {
        dsd_rr_warning_list_free(&generated);
        return false;
    }
    if (chanText != nullptr) {
        plan->insert(QStringLiteral("chanCsvText"), QString::fromUtf8(chanText, static_cast<int>(chanLen)));
        /* A conventional import only produces a file when two or more repeaters
         * made it through, which is exactly when -Y is right. */
        plan->insert(QStringLiteral("scanList"), conventional());
        free(chanText);
    }

    char* groupText = nullptr;
    size_t groupLen = 0;
    if (m_talkgroupData.count > 0
        && dsd_rr_generate_group_csv_with_policy(m_protocol, m_talkgroupData.items, m_talkgroupData.count,
                                                 static_cast<dsd_rr_encrypted_tg_policy>(encryptionPolicy), &groupText,
                                                 &groupLen, &generated)
               == 0
        && groupText != nullptr) {
        plan->insert(QStringLiteral("groupCsvText"), QString::fromUtf8(groupText, static_cast<int>(groupLen)));
        free(groupText);
    }

    warnings->append(to_warning_list(generated));
    dsd_rr_warning_list_free(&generated);
    return true;
}

namespace {

/**
 * @brief Rebuild the classified system the plan builder takes.
 *
 * The model keeps only what take_details() put in m_systemDetails plus the two
 * fields applySystemReply() reads back, and everything the builder consults is
 * derivable from those - so the struct is rebuilt here rather than carried
 * through the reply queue.
 */
void
fill_system_info(dsd_rr_protocol protocol, bool recordSaysEsk, dsd_rr_system_info* info) {
    DSD_MEMSET(info, 0, sizeof(*info));
    /* Explicit: DSD_MEMSET leaves DSD_RR_PROTO_P25 (0) here, not UNSUPPORTED. */
    info->protocol = protocol;
    info->supported = (protocol != DSD_RR_PROTO_UNSUPPORTED) ? 1 : 0;
    info->conventional = dsd_rr_protocol_is_conventional(protocol);
    info->trunked = dsd_rr_protocol_is_trunked(protocol);
    info->record_says_esk = recordSaysEsk ? 1 : 0;
}

/**
 * @brief Apply the screen's option map over the follow-the-record sentinels.
 *
 * The caller MUST pass {-1, -1, 1}: a zeroed struct means "force simulcast off,
 * force ESK off, play partly encrypted talkgroups", which is a different import.
 * Only a key that is actually present overrides, so an absent key keeps the
 * record-derived answer exactly as options.value(key, default) did.
 */
void
fill_import_options(const QVariantMap& options, dsd_rr_import_options* opts) {
    if (options.contains(QStringLiteral("encryptionPolicy"))) {
        opts->encrypted_tg_policy =
            static_cast<dsd_rr_encrypted_tg_policy>(options.value(QStringLiteral("encryptionPolicy")).toInt());
    }
    if (options.contains(QStringLiteral("simulcast"))) {
        opts->simulcast = options.value(QStringLiteral("simulcast")).toBool() ? 1 : 0;
    }
    if (options.contains(QStringLiteral("esk"))) {
        opts->esk = options.value(QStringLiteral("esk")).toBool() ? 1 : 0;
    }
    if (options.contains(QStringLiteral("partialEncAsDe"))) {
        opts->partial_enc_as_de = options.value(QStringLiteral("partialEncAsDe")).toBool() ? 1 : 0;
    }
}

/** @brief QML's selection list as builder indexes; anything unusable becomes SIZE_MAX. */
std::vector<size_t>
selected_indexes(const QVariantList& siteIndexes) {
    std::vector<size_t> out;
    out.reserve(static_cast<size_t>(siteIndexes.size()));
    for (const QVariant& value : siteIndexes) {
        bool ok = false;
        const int index = value.toInt(&ok);
        /* SIZE_MAX is out of range for any site list, so the builder reports it
         * as "A selected site is no longer in the list and was ignored." -
         * exactly what the old selection loop did for a non-int or negative
         * entry. */
        out.push_back((ok && index >= 0) ? static_cast<size_t>(index) : SIZE_MAX);
    }
    return out;
}

/**
 * @brief Comma-joined site ids (an import's `site_ids`, a library row's `rrSiteIds`), blanks and repeats dropped.
 *
 * An id of 0 or less is no id (dsd_rr_site_id_count()), so it is dropped too: looked up, it would match whatever site
 * RadioReference gives no id.
 */
QList<int>
site_ids_in(const QString& joined) {
    QList<int> out;
    const QStringList parts = joined.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        bool ok = false;
        const int value = part.trimmed().toInt(&ok);
        if (ok && value > 0 && !out.contains(value)) {
            out.append(value);
        }
    }
    return out;
}

/** @brief The keys buildImportPlan() has inserted before it looks at anything. */
QVariantMap
plan_base_map(dsd_rr_protocol protocol, const QVariantMap& systemDetails) {
    QVariantMap map;
    map.insert(QStringLiteral("ok"), false);
    map.insert(QStringLiteral("protocol"), static_cast<int>(protocol));
    map.insert(QStringLiteral("protocolName"), systemDetails.value(QStringLiteral("flavorDescr")));
    map.insert(QStringLiteral("conventional"), dsd_rr_protocol_is_conventional(protocol) != 0);
    map.insert(QStringLiteral("trunking"), dsd_rr_protocol_is_trunked(protocol) != 0);
    map.insert(QStringLiteral("chanNeed"), dsd_rr_chan_map_need(protocol));
    map.insert(QStringLiteral("scanList"), false);
    map.insert(QStringLiteral("groupCsvText"), QString());
    map.insert(QStringLiteral("chanCsvText"), QString());
    map.insert(QStringLiteral("freqMhz"), QString());
    map.insert(QStringLiteral("blockedReason"), QString());
    return map;
}

/**
 * @brief Fold a built plan into the map QML reads.
 *
 * The early returns are the point: a key this function skips is a key the old
 * buildImportPlan() never inserted on that path, and RadioReferenceScreen.qml
 * reads plan fields through `screen.plan[key] !== undefined`.
 */
void
plan_into_map(const dsd_rr_import_plan& plan, QVariantMap* map) {
    map->insert(QStringLiteral("blockedReason"), field(plan.blocked_reason));
    /* Inserted before the early return, because "Select a site." is exactly the
       blocked plan this distinguishes: an unmade choice is a question, not a
       refusal, and painting it in the magenta blocked banner answers a successful
       import with a red error. dsd_rr_import_plan::awaiting_selection carries the
       same distinction the terminal panel uses. */
    map->insert(QStringLiteral("awaitingSelection"), plan.awaiting_selection != 0);
    map->insert(QStringLiteral("warnings"), to_warning_list(plan.warnings));
    if (plan.protocol == DSD_RR_PROTO_UNSUPPORTED || plan.site_count <= 0) {
        return; /* blocked before a selection resolved */
    }
    map->insert(QStringLiteral("siteCount"), plan.site_count);
    map->insert(QStringLiteral("siteIds"), field(plan.site_ids));
    map->insert(QStringLiteral("partialEncAsDe"), plan.partial_enc_as_de != 0);
    map->insert(QStringLiteral("encryptionPolicy"), static_cast<int>(plan.encrypted_tg_policy));
    // What the record of a shared file has besides (radio_reference_shared.cpp).
    map->insert(QStringLiteral("record"), QVariantMap{{QStringLiteral("siteLabel"), field(plan.site_label)},
                                                      {QStringLiteral("tuneHz"), static_cast<qlonglong>(plan.tune_hz)},
                                                      {QStringLiteral("simulcast"), plan.simulcast},
                                                      {QStringLiteral("esk"), plan.esk}});
    if (plan.chan_csv_text != nullptr) {
        map->insert(QStringLiteral("chanCsvText"),
                    QString::fromUtf8(plan.chan_csv_text, static_cast<int>(plan.chan_csv_len)));
        map->insert(QStringLiteral("scanList"), plan.scan_list != 0);
    }
    if (plan.group_csv_text != nullptr) {
        map->insert(QStringLiteral("groupCsvText"),
                    QString::fromUtf8(plan.group_csv_text, static_cast<int>(plan.group_csv_len)));
    }
    if (plan.decode_flag[0] == '\0') {
        return; /* blocked at or before generation: decodeFlag is absent and
                * freqMhz/ok keep the base map's empty/false, exactly as the
                * old code left them when it returned early. */
    }
    map->insert(QStringLiteral("decodeFlag"), field(plan.decode_flag));
    const long long tuneHz = plan.tune_hz;
    map->insert(QStringLiteral("freqMhz"), hz_to_mhz_text(tuneHz));
    map->insert(QStringLiteral("ok"), plan.ok != 0);
}

} // namespace

QVariantMap
RadioReferenceModel::planPlace(const std::vector<size_t>& selected, int siteCount) const {
    /* The counties of the sites the plan really took (a conventional list's chosen repeaters, never every county the
     * system lists): the in-range indexes, repeats dropped, in order, as rr_plan_select_sites() takes them, up to the
     * plan's site count. By index, not by site id: these are this load's records, and a site with no id or one another
     * site shares still has its own county. */
    QList<int> countyIds;
    std::vector<size_t> taken;
    for (const size_t index : selected) {
        if (static_cast<int>(taken.size()) >= siteCount) {
            break;
        }
        if (index < m_siteData.count && std::find(taken.cbegin(), taken.cend(), index) == taken.cend()) {
            taken.push_back(index);
            countyIds.append(m_siteData.items[index].county_id);
        }
    }
    return rr_site_place(countyIds, m_systemDetails.value(QStringLiteral("stateIds")).toList());
}

namespace {

/** @brief A site as the preview names it: RadioReference's description, else "Site <number>". */
QString
site_label(const dsd_rr_site& site) {
    const QString descr = field(site.descr).trimmed();
    return descr.isEmpty() ? RadioReferenceModel::tr("Site %1").arg(site.site_number) : descr;
}

/** @brief One batch site's line for QML: what the review shows, never a CSV text (#962). */
QVariantMap
batch_site_summary(const QVariantMap& plan, const dsd_rr_site& site, int row) {
    return QVariantMap{{QStringLiteral("index"), row},
                       {QStringLiteral("siteId"), site.site_db_id},
                       {QStringLiteral("siteNumber"), site.site_number},
                       {QStringLiteral("siteName"), site_label(site)},
                       {QStringLiteral("freqMhz"), plan.value(QStringLiteral("freqMhz"))},
                       {QStringLiteral("decodeFlag"), plan.value(QStringLiteral("decodeFlag"))},
                       {QStringLiteral("simulcast"), dsd_rr_site_is_simulcast(&site) != 0},
                       {QStringLiteral("chanMap"), !plan.value(QStringLiteral("chanCsvText")).toString().isEmpty()},
                       {QStringLiteral("warnings"), plan.value(QStringLiteral("warnings"))}};
}

/** @brief A blocked batch preview naming the site that blocks it, or none (an empty name). */
QVariantMap
batch_blocked(QVariantMap plan, const QString& siteName) {
    plan.insert(QStringLiteral("ok"), false);
    plan.insert(QStringLiteral("batch"), true);
    plan.insert(QStringLiteral("blockedSite"), siteName);
    plan.remove(QStringLiteral("chanCsvText"));
    plan.remove(QStringLiteral("groupCsvText"));
    return plan;
}

} // namespace

bool
RadioReferenceModel::batchGroupText(int encryptionPolicy, QString* text, QVariantList* warnings) const {
    dsd_rr_warning_list generated;
    DSD_MEMSET(&generated, 0, sizeof(generated));
    char* groupText = nullptr;
    size_t groupLen = 0;
    const bool ok = m_talkgroupData.count == 0
                    || dsd_rr_generate_group_csv_with_policy(m_protocol, m_talkgroupData.items, m_talkgroupData.count,
                                                             static_cast<dsd_rr_encrypted_tg_policy>(encryptionPolicy),
                                                             &groupText, &groupLen, &generated)
                           == 0;
    if (ok && groupText != nullptr) {
        *text = QString::fromUtf8(groupText, static_cast<qsizetype>(groupLen));
    }
    free(groupText);
    *warnings = to_warning_list(generated);
    dsd_rr_warning_list_free(&generated);
    return ok;
}

/*
 * One saved system per site (#962). Each site's plan is built without the talkgroups, which are the system's and the
 * same for every site: the list is generated once for the whole batch, or not at all when the batch reuses a saved
 * system's list (options.reuseGroupPath). The CSV texts stay here; QML gets a summary and the token performImport()
 * checks, so a selection change copies no file text into QML.
 */
QVariantMap
RadioReferenceModel::buildSiteImportPlans(const QVariantList& siteIndexes, const QVariantMap& options) {
    m_batchPlans.clear();
    m_batchGroupText.clear();
    m_batchGroupReuse.clear();
    m_batchToken++;
    QVariantMap single = options;
    single.remove(QStringLiteral("eachSite"));
    single.remove(QStringLiteral("reuseGroupPath"));
    QVariantList plans;
    QVariantList siteLines;
    QSet<int> seen;
    for (const auto& index : siteIndexes) {
        bool valid = false;
        const int row = index.toInt(&valid);
        if (!valid || row < 0 || row >= static_cast<int>(m_siteData.count)) {
            QVariantMap invalid = plan_base_map(m_protocol, m_systemDetails);
            invalid.insert(QStringLiteral("blockedReason"), tr("Select valid sites."));
            return batch_blocked(invalid, QString());
        }
        if (seen.contains(row)) {
            continue;
        }
        seen.insert(row);
        // Each site is saved as its own system, known by its RadioReference id: one without an id could not join a
        // card. One whose id another listed site shares cannot be told apart from it, which the planner refuses
        // (dsd_rr_import_plan_build()), so the plan below names it.
        if (m_siteData.items[row].site_db_id <= 0) {
            QVariantMap unusable = plan_base_map(m_protocol, m_systemDetails);
            unusable.insert(QStringLiteral("blockedReason"),
                            tr("RadioReference gives this site no id of its own, so it cannot be saved as a site."));
            return batch_blocked(unusable, site_label(m_siteData.items[row]));
        }
        QVariantMap plan = buildPlanFor({static_cast<size_t>(row)}, single, false);
        if (!plan.value(QStringLiteral("ok")).toBool()) {
            return batch_blocked(plan, site_label(m_siteData.items[row]));
        }
        siteLines.append(batch_site_summary(plan, m_siteData.items[row], row));
        // The name the review shows is the one the rows and their files take, a site with no description included.
        plan.insert(QStringLiteral("siteName"), site_label(m_siteData.items[row]));
        plans.append(plan);
    }
    if (plans.isEmpty()) {
        return batch_blocked(buildPlanFor({}, single, false), QString());
    }
    QVariantList systemWarnings;
    const QString reuse = options.value(QStringLiteral("reuseGroupPath")).toString();
    if (reuse.isEmpty()
        && !batchGroupText(plans[0].toMap().value(QStringLiteral("encryptionPolicy")).toInt(), &m_batchGroupText,
                           &systemWarnings)) {
        m_batchGroupText.clear();
    }
    m_batchGroupReuse = reuse;
    m_batchPlans = plans;
    return batchSummary(plans, siteLines, systemWarnings);
}

QVariantMap
RadioReferenceModel::batchSummary(const QVariantList& plans, const QVariantList& siteLines,
                                  const QVariantList& systemWarnings) const {
    QVariantMap result = plans[0].toMap();
    result.remove(QStringLiteral("chanCsvText"));
    result.remove(QStringLiteral("groupCsvText"));
    int chanMaps = 0;
    int simulcast = 0;
    QStringList flags;
    for (const QVariant& site : siteLines) {
        const QVariantMap map = site.toMap();
        chanMaps += map.value(QStringLiteral("chanMap")).toBool() ? 1 : 0;
        simulcast += map.value(QStringLiteral("simulcast")).toBool() ? 1 : 0;
        const QString flag = map.value(QStringLiteral("decodeFlag")).toString();
        if (!flags.contains(flag)) {
            flags.append(flag);
        }
    }
    result.insert(QStringLiteral("batch"), true);
    result.insert(QStringLiteral("token"), m_batchToken);
    result.insert(QStringLiteral("siteCount"), siteLines.size());
    result.insert(QStringLiteral("sites"), siteLines);
    result.insert(QStringLiteral("warnings"), systemWarnings);
    result.insert(QStringLiteral("chanMapCount"), chanMaps);
    result.insert(QStringLiteral("simulcastCount"), simulcast);
    result.insert(QStringLiteral("decodeFlags"), flags);
    result.insert(QStringLiteral("groupGenerated"), !m_batchGroupText.isEmpty());
    result.insert(QStringLiteral("groupReused"), !m_batchGroupReuse.isEmpty());
    result.insert(QStringLiteral("blockedSite"), QString());
    return result;
}

QVariantMap
RadioReferenceModel::buildImportPlan(const QVariantList& siteIndexes, const QVariantMap& options) {
    if (trunked() && options.value(QStringLiteral("eachSite")).toBool()) {
        return buildSiteImportPlans(siteIndexes, options);
    }
    // A newer preview that is no batch retires the last batch's token and texts with it.
    m_batchPlans.clear();
    m_batchGroupText.clear();
    m_batchGroupReuse.clear();
    m_batchToken++;
    return buildPlanFor(selected_indexes(siteIndexes), options, true);
}

QVariantMap
RadioReferenceModel::buildPlanFor(const std::vector<size_t>& selected, const QVariantMap& options,
                                  bool withTalkgroups) const {
    dsd_rr_system_info info;
    fill_system_info(m_protocol, m_recordSaysEsk, &info);

    dsd_rr_import_options opts = {-1, -1, 1, DSD_RR_TG_POLICY_LEGACY};
    fill_import_options(options, &opts);

    dsd_rr_import_plan plan;
    DSD_MEMSET(&plan, 0, sizeof(plan));
    plan.protocol = m_protocol;

    QVariantMap map = plan_base_map(m_protocol, m_systemDetails);
    if (dsd_rr_import_plan_build(&info, m_siteData.items, m_siteData.count, selected.data(), selected.size(),
                                 withTalkgroups ? m_talkgroupData.items : nullptr,
                                 withTalkgroups ? m_talkgroupData.count : 0U, &opts, &plan)
        != 0) {
        /* Too little memory, for either file: the arguments are never invalid here. */
        dsd_rr_import_plan_free(&plan);
        map.insert(QStringLiteral("blockedReason"), tr("There is not enough memory for this import. Try again."));
        map.insert(QStringLiteral("warnings"), QVariantList());
        return map;
    }
    plan_into_map(plan, &map);
    /* Whose it is: another system can be loaded before it is imported. */
    QVariantMap record = map.value(QStringLiteral("record")).toMap();
    record.insert(QStringLiteral("sid"), m_sid);
    record.insert(QStringLiteral("systemName"), m_systemDetails.value(QStringLiteral("name")));
    map.insert(QStringLiteral("record"), record);
    /* Always present, empty when RadioReference sent no county or state for the sites taken: saving the import onto
     * a row of another site then clears that site's place instead of keeping it (SavedSystemsModel::update()). */
    const bool placed = plan.protocol != DSD_RR_PROTO_UNSUPPORTED && plan.site_count > 0;
    map.insert(QStringLiteral("place"), placed ? planPlace(selected, plan.site_count) : QVariantMap());
    // The site the builder took: the first in-range index, as rr_plan_select_sites() skips the rest.
    const auto taken =
        std::find_if(selected.cbegin(), selected.cend(), [this](size_t index) { return index < m_siteData.count; });
    if (plan.site_count == 1 && taken != selected.cend()) {
        const auto& site = m_siteData.items[*taken];
        map.insert("rrSid", m_sid);
        // An id of 0 or less is no id: the row records none, as the plan's site_ids does.
        map.insert("rrSiteId", site.site_db_id > 0 ? site.site_db_id : 0);
        map.insert("siteName", field(site.descr));
        const bool positioned = site.has_position && site_position_valid(site.lat, site.lon);
        map.insert("hasSitePos", positioned);
        map.insert("siteLat", positioned ? site.lat : 0);
        map.insert("siteLon", positioned ? site.lon : 0);
        // Every frequency it lists: a saved row retuned to one of them stays this site (tuningChangeEndsSite()).
        if (site.site_db_id > 0) {
            map.insert("rrSiteFreqsHz", rr_site_freqs_hz(site));
        }
    }

    dsd_rr_import_plan_free(&plan);
    return map;
}

namespace {

/** @brief Write @p text to @p path atomically. */
bool
write_staging(const QString& path, const QString& text) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    const QByteArray bytes = text.toUtf8();
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

/** @brief What an import answers when its files were not adopted, @p adopted being importGeneratedFiles()'s result. */
QVariantMap
not_adopted(const QVariantMap& adopted) {
    // A file the library could not take back is journaled; its next load removes it. One that may be there after all is
    // named by the library's own sentence.
    const QString error = adopted.value(QStringLiteral("error")).toString();
    const bool told = error == QLatin1String("untold");
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), told ? error : QStringLiteral("import")},
            {QStringLiteral("detail"), told ? adopted.value(QStringLiteral("detail")) : QVariant()},
            {QStringLiteral("cleanupFailed"), adopted.value(QStringLiteral("cleanupFailed"))}};
}

/** @brief The files at @p paths as importResult() takes them. */
QVariantList
adopted_files(const QStringList& paths) {
    QVariantList files;
    for (const QString& path : paths) {
        files.append(QVariantMap{{QStringLiteral("path"), path}});
    }
    return files;
}

/** @brief Puts @p file, a map with its path and for a shared one its mark, into @p row as the file @p kind. */
void
name_file(const QString& kind, const QVariantMap& file, QVariantMap* row) {
    row->insert(kind + QStringLiteral("CsvPath"), file.value(QStringLiteral("path")));
    if (file.contains(QStringLiteral("mark"))) {
        row->insert(kind + QStringLiteral("CsvMark"), file.value(QStringLiteral("mark")));
    }
}

} // namespace

bool
RadioReferenceModel::takesBatch(const QVariantMap& plan) const {
    return m_importedFiles != nullptr && plan.value(QStringLiteral("ok")).toBool() && !m_batchPlans.isEmpty()
           && plan.value(QStringLiteral("token")).toULongLong() == m_batchToken;
}

RadioReferenceModel::Import
RadioReferenceModel::importOf(const QVariantMap& plan, const QString& systemName, int savedRow) const {
    Import import;
    import.plan = plan;
    import.systemName = systemName;
    import.savedRow = savedRow;
    if (plan.value(QStringLiteral("batch")).toBool()) {
        import.sites = m_batchPlans;
        import.reusedGroup = m_batchGroupReuse;
        import.groupText = m_batchGroupReuse.isEmpty() ? m_batchGroupText : QString();
    } else {
        import.groupText = plan.value(QStringLiteral("groupCsvText")).toString();
    }
    return import;
}

/*
 * A batch (#962): one talkgroup file for every site, or the reused list, and each site's channel map, adopted together
 * with one library index save, all or nothing. The result names the adopted files (adoptedPaths), so a caller whose own
 * save then fails can take them back too, and never a reused list.
 */
QVariantMap
RadioReferenceModel::performSiteImports(const QVariantMap& plan, const QString& systemName) {
    const auto failed = []() {
        return QVariantMap{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("state")}};
    };
    if (!takesBatch(plan)) {
        return failed();
    }
    if (!QDir().mkpath(staging_dir_path())) {
        return failed();
    }
    const QTemporaryDir staging(staging_dir_path() + QStringLiteral("/batch-XXXXXX"));
    if (!staging.isValid()) {
        return failed();
    }
    QVariantList files;
    const Import import = importOf(plan, systemName, -1);
    if (!stageBatchFiles(staging.path(), systemName, !import.groupText.isEmpty(), &files)) {
        return failed();
    }
    QStringList paths;
    if (!files.isEmpty()) {
        const QVariantMap adopted = m_importedFiles->importGeneratedFiles(files);
        if (!adopted.value(QStringLiteral("ok")).toBool()) {
            return not_adopted(adopted);
        }
        paths = adopted.value(QStringLiteral("paths")).toStringList();
    }
    QVariantMap result = importResult(import, adopted_files(paths));
    result.insert(QStringLiteral("adoptedPaths"), paths);
    return result;
}

bool
RadioReferenceModel::stageBatchFiles(const QString& dir, const QString& systemName, bool generatesGroup,
                                     QVariantList* files) const {
    const QVariantMap first = m_batchPlans.constFirst().toMap();
    QStringList siteIds;
    for (const QVariant& item : std::as_const(m_batchPlans)) {
        siteIds.append(item.toMap().value(QStringLiteral("siteIds")).toString());
    }
    const QVariantMap origin{
        {QStringLiteral("origin"), QStringLiteral("radioreference")},
        {QStringLiteral("rrSid"), m_sid},
        {QStringLiteral("rrPartialEnc"), first.value(QStringLiteral("partialEncAsDe"), true).toBool()},
        {QStringLiteral("rrEncryptionPolicy"), first.value(QStringLiteral("encryptionPolicy"))}};
    if (generatesGroup
        && !stageBatchFile(dir, QStringLiteral("group"), m_batchGroupText, systemName, origin,
                           siteIds.join(QLatin1Char(',')), files)) {
        return false;
    }
    for (const QVariant& item : std::as_const(m_batchPlans)) {
        const QVariantMap site = item.toMap();
        const QString text = site.value(QStringLiteral("chanCsvText")).toString();
        if (!text.isEmpty()
            && !stageBatchFile(dir, QStringLiteral("chan"), text, batchRowName(site, systemName), origin,
                               site.value(QStringLiteral("siteIds")).toString(), files)) {
            return false;
        }
    }
    return true;
}

QVariantMap
RadioReferenceModel::importResult(const Import& import, const QVariantList& files) {
    return import.sites.isEmpty() ? systemResult(import, files) : sitesResult(import, files);
}

QVariantMap
RadioReferenceModel::sitesResult(const Import& import, const QVariantList& files) {
    int next = 0;
    const QVariantMap group = !import.groupText.isEmpty() ? files.value(next++).toMap()
                                                          : QVariantMap{{QStringLiteral("path"), import.reusedGroup}};
    QVariantList rows;
    for (const QVariant& item : import.sites) {
        const QVariantMap site = item.toMap();
        QVariantMap row{{QStringLiteral("ok"), true},
                        {QStringLiteral("error"), QString()},
                        {QStringLiteral("name"), batchRowName(site, import.systemName)},
                        {QStringLiteral("savedRow"), -1},
                        {QStringLiteral("chanCsvPath"), QString()}};
        name_file(QStringLiteral("group"), group, &row);
        if (!site.value(QStringLiteral("chanCsvText")).toString().isEmpty()) {
            name_file(QStringLiteral("chan"), files.value(next++).toMap(), &row);
        }
        for (const char* key : {"freqMhz", "decodeFlag", "trunking", "rrSid", "rrSiteId", "siteName", "siteLat",
                                "siteLon", "hasSitePos", "place", "rrSiteFreqsHz"}) {
            if (site.contains(QLatin1String(key))) {
                row.insert(QLatin1String(key), site.value(QLatin1String(key)));
            }
        }
        rows.append(row);
    }
    return {{QStringLiteral("ok"), true}, {QStringLiteral("error"), QString()}, {QStringLiteral("rows"), rows}};
}

QVariantMap
RadioReferenceModel::systemResult(const Import& import, const QVariantList& files) {
    const QVariantMap& plan = import.plan;
    QVariantMap result;
    int next = 0;
    for (const QString& kind : {QStringLiteral("group"), QStringLiteral("chan")}) {
        if (!plan.value(kind + QStringLiteral("CsvText")).toString().isEmpty()) {
            name_file(kind, files.value(next++).toMap(), &result);
        }
    }
    result.insert(QStringLiteral("ok"), true);
    result.insert(QStringLiteral("error"), QString());
    result.insert(QStringLiteral("name"), import.systemName);
    result.insert(QStringLiteral("freqMhz"), plan.value(QStringLiteral("freqMhz")));
    result.insert(QStringLiteral("decodeFlag"), plan.value(QStringLiteral("decodeFlag")));
    result.insert(QStringLiteral("trunking"), plan.value(QStringLiteral("trunking")));
    result.insert(QStringLiteral("savedRow"), import.savedRow);
    for (const char* key :
         {"rrSid", "rrSiteId", "siteName", "siteLat", "siteLon", "hasSitePos", "place", "rrSiteFreqsHz"}) {
        if (plan.contains(key)) {
            result.insert(key, plan.value(key));
        }
    }
    return result;
}

QString
RadioReferenceModel::batchRowName(const QVariantMap& site, const QString& systemName) {
    return systemName + QStringLiteral(" — ") + site.value(QStringLiteral("siteName")).toString();
}

bool
RadioReferenceModel::stageBatchFile(const QString& dir, const QString& kind, const QString& text,
                                    const QString& systemName, QVariantMap origin, const QString& siteIds,
                                    QVariantList* files) {
    const QString path = dir + QStringLiteral("/%1-%2.csv").arg(kind).arg(files->size());
    if (!write_staging(path, text)) {
        return false;
    }
    origin.insert(QStringLiteral("rrKind"), kind);
    origin.insert(QStringLiteral("rrSiteIds"), siteIds);
    files->append(QVariantMap{{QStringLiteral("sourcePath"), path},
                              {QStringLiteral("fileName"), QStringLiteral("%1 %2.csv").arg(systemName, kind)},
                              {QStringLiteral("type"), kind},
                              {QStringLiteral("origin"), origin}});
    return true;
}

bool
RadioReferenceModel::discardImport(const QStringList& paths) {
    if (m_importedFiles == nullptr) {
        return paths.isEmpty();
    }
    return m_importedFiles->takeBackAdopted(paths);
}

QVariantMap
RadioReferenceModel::performImport(const QVariantMap& plan, const QString& systemName, int savedRow) {
    if (m_importedFiles != nullptr && m_importedFiles->shared()) {
        return beginSharedImport(plan, systemName, savedRow);
    }
    if (plan.value(QStringLiteral("batch")).toBool()) {
        return performSiteImports(plan, systemName);
    }

    QVariantMap result;
    result.insert(QStringLiteral("ok"), false);
    result.insert(QStringLiteral("error"), QStringLiteral("state"));
    if (m_importedFiles == nullptr || !plan.value(QStringLiteral("ok")).toBool()) {
        return result;
    }

    /* json_store_path() is string concatenation and creates nothing, unlike
     * json_store_save_array() which mkpaths its parent. */
    if (!QDir().mkpath(staging_dir_path())) {
        return result;
    }
    const QTemporaryDir staging(staging_dir_path() + QStringLiteral("/import-XXXXXX"));
    if (!staging.isValid()) {
        return result;
    }

    QVariantMap origin;
    origin.insert(QStringLiteral("origin"), QStringLiteral("radioreference"));
    origin.insert(QStringLiteral("rrSid"), m_sid);
    origin.insert(QStringLiteral("rrPartialEnc"), plan.value(QStringLiteral("partialEncAsDe"), true).toBool());
    origin.insert(QStringLiteral("rrEncryptionPolicy"), plan.value(QStringLiteral("encryptionPolicy")));
    const QString siteIds = plan.value(QStringLiteral("siteIds")).toString();
    const QString name = systemName.isEmpty() ? tr("RadioReference") : systemName;

    /* An import is one unit: the caller is told it failed and never saves a system, so a file adopted before the
     * failure would be a library row nothing references and nothing ever prunes - and every retry would add another
     * "<System> group (2).csv". Both files are adopted together, all or none, with no removal to undo (#962: a
     * removal is refused while a session is starting). */
    QVariantList files;
    for (const char* kind : {"group", "chan"}) {
        const QString text = plan.value(QStringLiteral("%1CsvText").arg(QLatin1String(kind))).toString();
        if (!text.isEmpty()
            && !stageBatchFile(staging.path(), QLatin1String(kind), text, name, origin, siteIds, &files)) {
            return result;
        }
    }
    QStringList paths;
    if (!files.isEmpty()) {
        const QVariantMap adopted = m_importedFiles->importGeneratedFiles(files);
        if (!adopted.value(QStringLiteral("ok")).toBool()) {
            return not_adopted(adopted);
        }
        paths = adopted.value(QStringLiteral("paths")).toStringList();
    }
    return importResult(importOf(plan, systemName, savedRow), adopted_files(paths));
}

/* ------------------------------------------------------------------------- */
/* Refresh                                                                    */
/* ------------------------------------------------------------------------- */

namespace {

/**
 * @brief The sites a generated row was built from, from its `rrSiteIds` provenance.
 *
 * TrsSite.siteId, never the RF site number: a system can number several sites
 * the same - the captured SARA network numbers its 35 sites
 * 1,1,10,10,10,10,10,20,... - so a number could name the wrong tower. Blanks and
 * duplicates are dropped.
 */
QList<int>
site_ids_of(const QVariantMap& entry) {
    return site_ids_in(entry.value(QStringLiteral("rrSiteIds")).toString());
}

/* Whether every entry of a library row's rrSiteIds is a site id (a whole number above 0). A channel map built with a
   site RadioReference gave no id cannot be rebuilt whole: refreshing it would drop that site's channels. */
bool
site_ids_complete(const QVariantMap& entry) {
    const QString joined = entry.value(QStringLiteral("rrSiteIds")).toString();
    // None recorded at all is the caller's "does not record" case. A NUL inside (a damaged index) would end the C
    // string early and hide the fields after it, so it makes the list incomplete.
    return joined.isEmpty()
           || (!joined.contains(QChar(u'\0')) && dsd_rr_site_ids_complete(joined.toUtf8().constData(), nullptr) != 0);
}

} // namespace

/* Why a library row's provenance cannot drive a refresh, or empty when it can. */
QString
RadioReferenceModel::refreshProvenanceRefusal(const QVariantMap& entry) {
    const int sid = entry.value(QStringLiteral("rrSid")).toInt();
    /* A talkgroup list is the system's and its listening policy's alone (completeRefresh()): only a channel map
     * needs the sites it was built from. */
    const QString kind = entry.value(QStringLiteral("rrKind")).toString();
    const bool isChan = kind == QLatin1String("chan");
    /* The recorded kind must name the row's own type: it picks which generator's text replaces the file. */
    const bool kindKnown =
        (isChan || kind == QLatin1String("group")) && entry.value(QStringLiteral("type")).toString() == kind;
    if (sid > 0 && isChan && kindKnown && !site_ids_complete(entry)) {
        return tr("This channel map includes a site RadioReference gives no id, so it cannot be refreshed.");
    }
    if (sid <= 0 || !kindKnown || (isChan && site_ids_of(entry).isEmpty())) {
        return tr("This file does not record which system it came from. Import it again to refresh it.");
    }
    return QString();
}

bool
RadioReferenceModel::refreshRow(int row) {
    if (m_importedFiles == nullptr) {
        return false;
    }
    const QVariantMap entry = m_importedFiles->get(row);
    if (entry.value(QStringLiteral("origin")).toString() != QLatin1String("radioreference")) {
        setError(ConfigError, tr("That file did not come from RadioReference."));
        return false;
    }
    const int sid = entry.value(QStringLiteral("rrSid")).toInt();
    const QList<int> wanted = site_ids_of(entry);
    const std::shared_ptr<const SharedImport> seen = m_importedFiles->seenAt(row);
    const QString refusal = seen ? sharedRefreshRefusal(*seen) : refreshProvenanceRefusal(entry);
    if (!refusal.isEmpty()) {
        setError(ConfigError, refusal);
        return false;
    }
    if (!credentialsReady()) {
        setError(ConfigError, credentialProblem());
        return false;
    }

    /* Replaces whatever system the RadioReference screen had loaded: one client,
     * one system at a time, and a refresh is started from the library rather
     * than from that screen. */
    /* The baseline before any request goes out: a write that lands after this (the decoder learning an alias while
     * the requests run) is a change the refresh must not overwrite. */
    const QVariantMap snapshot = seen ? QVariantMap() : m_importedFiles->refreshSnapshot(row);
    /* A file that is missing or cannot be read whole has no identity to hold the refresh to, so the install would
     * refuse it as changed after every request had gone out. Said now, with no request: the failure may pass, and
     * removing the file would clear what saved systems and scan lists reference. */
    const QVariantMap identity = snapshot.value(QStringLiteral("identity")).toMap();
    if (!seen
        && (identity.value(QStringLiteral("kind")).toInt() == 0
            || identity.value(QStringLiteral("sha256")).toString().isEmpty())) {
        setError(ConfigError, tr("This file could not be read, so it was not refreshed. Check that it is still there "
                                 "and try again."));
        return false;
    }
    loadSystem(sid);
    if (m_systemPending == 0) {
        /* Nothing was queued; beginFetch() has already reported why. */
        return false;
    }
    /* After loadSystem(), because the startBatch() inside it clears this. */
    m_refreshRow = row;
    m_refreshSeen = seen;
    m_refreshPath = entry.value(QStringLiteral("path")).toString();
    m_refreshSnapshot = snapshot;
    m_refreshKind = entry.value(QStringLiteral("rrKind")).toString();
    m_refreshEncryptionPolicy =
        entry
            .value(QStringLiteral("rrEncryptionPolicy"), entry.value(QStringLiteral("rrPartialEnc"), true).toBool()
                                                             ? DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL
                                                             : DSD_RR_TG_EXCLUDE_FULL)
            .toInt();
    m_refreshSiteIds = wanted;
    return true;
}

RadioReferenceModel::EndedRefresh
RadioReferenceModel::forgetRefresh() {
    const EndedRefresh ended{m_refreshRow, m_refreshSeen ? m_refreshPath : QString()};
    m_refreshRow = -1;
    m_refreshPath.clear();
    m_refreshSnapshot.clear();
    m_refreshSeen.reset();
    m_refreshKind.clear();
    m_refreshSiteIds.clear();
    m_refreshEncryptionPolicy = DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    return ended;
}

void
RadioReferenceModel::answerRefresh(const EndedRefresh& ended, const QVariantMap& result) {
    if (ended.row >= 0) {
        Q_EMIT refreshFinished(ended.sharedPath.isEmpty() ? ended.row : m_importedFiles->rowForPath(ended.sharedPath),
                               result);
    }
}

void
RadioReferenceModel::endRefresh(const QVariantMap& result) {
    answerRefresh(forgetRefresh(), result);
}

bool
RadioReferenceModel::refreshChanText(QString* text) {
    /* Matched by siteId, never by index: RadioReference is free to reorder
     * getTrsSites, and an index would refresh the wrong repeater. Never by the RF
     * site number either - a system numbers several sites the same. A site that
     * is gone is dropped rather than shifting the rest of the list. An id
     * RadioReference now lists on more than one site cannot say which of them
     * the map was built from, so the refresh stops before anything is replaced. */
    if (std::any_of(m_refreshSiteIds.cbegin(), m_refreshSiteIds.cend(), [this](int wanted) {
            return dsd_rr_site_id_count(m_siteData.items, m_siteData.count, wanted) > 1U;
        })) {
        setError(ServerError,
                 tr("RadioReference now lists more than one site with this file's id, so it was not refreshed."));
        return false;
    }
    QList<dsd_rr_site> chosen;
    for (const int wanted : std::as_const(m_refreshSiteIds)) {
        for (size_t i = 0; i < m_siteData.count; i++) {
            if (m_siteData.items[i].site_db_id == wanted) {
                chosen.append(m_siteData.items[i]);
                break;
            }
        }
    }
    if (chosen.isEmpty()) {
        setError(ServerError, tr("RadioReference no longer lists the site this file was built from."));
        return false;
    }

    QVariantMap plan;
    QVariantList warnings;
    if (!generateFiles(chosen, m_refreshEncryptionPolicy, &plan, &warnings)) {
        setError(ParseError, tr("The refreshed data could not be turned into a file."));
        return false;
    }
    *text = plan.value(QStringLiteral("chanCsvText")).toString();
    if (text->isEmpty()) {
        setError(ParseError, tr("RadioReference has no data for this file any more."));
        return false;
    }
    return true;
}

bool
RadioReferenceModel::refreshGroupText(QString* text) {
    /* Talkgroups belong to the system, not to a site: the list is built from the system's talkgroups and categories
     * and the listening policy alone, so a site added to it later keeps its refresh when the sites it was first
     * imported with are retired. The policy is the answer the original import was given, read back from provenance:
     * the UI default would silently re-block every partly-encrypted talkgroup for a user who had turned it off. */
    if (m_protocol == DSD_RR_PROTO_UNSUPPORTED) {
        /* A system whose type did not resolve (the type tables failed, or RadioReference now lists one this build
         * cannot decode) has no ID ceiling the writer can hold the list to: the stored list stays. */
        setError(ParseError,
                 tr("RadioReference did not say what kind of system this is now, so the stored copy was kept."));
        return false;
    }
    dsd_rr_warning_list generated;
    DSD_MEMSET(&generated, 0, sizeof(generated));
    char* out = nullptr;
    size_t len = 0;
    const int rc =
        m_talkgroupData.count == 0
            ? 0
            : dsd_rr_generate_group_csv_with_policy(m_protocol, m_talkgroupData.items, m_talkgroupData.count,
                                                    static_cast<dsd_rr_encrypted_tg_policy>(m_refreshEncryptionPolicy),
                                                    &out, &len, &generated);
    dsd_rr_warning_list_free(&generated);
    if (rc != 0) {
        setError(ParseError, tr("The refreshed data could not be turned into a file."));
        return false;
    }
    if (out == nullptr) {
        /* The writer skips every talkgroup it cannot give an ID, so a list can
         * come back empty while RadioReference still lists talkgroups; the
         * stored copy is kept either way, and the message says which. */
        setError(ParseError, m_talkgroupData.count > 0
                                 ? tr("None of the talkgroups RadioReference lists has an ID dsd-neo can use, so "
                                      "the stored copy was kept.")
                                 : tr("RadioReference has no data for this file any more."));
        return false;
    }
    *text = QString::fromUtf8(out, static_cast<int>(len));
    free(out);
    return true;
}

void
RadioReferenceModel::completeRefresh() {
    if (m_refreshSeen) {
        completeSharedRefresh();
        return;
    }
    QVariantMap result;
    result.insert(QStringLiteral("ok"), false);
    result.insert(QStringLiteral("error"), QStringLiteral("open"));

    const bool isChan = (m_refreshKind == QLatin1String("chan"));
    QString text;
    if (!(isChan ? refreshChanText(&text) : refreshGroupText(&text))) {
        endRefresh(result);
        return;
    }

    const QString dir = staging_dir_path();
    const QString path = dir + QLatin1Char('/') + QLatin1String(isChan ? kStagingChan : kStagingGroup);
    if (!QDir().mkpath(dir) || !write_staging(path, text)) {
        setError(ConfigError, tr("The refreshed file could not be written."));
        endRefresh(result);
        return;
    }

    /* Re-resolve the row by its stored path, never by the index the tap
     * recorded: the imports library stays interactive for the whole fetch, and a
     * row removed meanwhile shifts every later index down - writing to the stale
     * index would replace an unrelated file in place, which is exactly what
     * refreshGeneratedFile() is built to do. */
    const int target = m_importedFiles->rowForPath(m_refreshPath);
    if (target < 0) {
        QFile::remove(path);
        setError(ConfigError, tr("That file is no longer in your library, so there was nothing to refresh."));
        endRefresh(result);
        return;
    }
    m_refreshRow = target;

    /* Path preserved and staging pre-validated, so a fault page or a truncated
     * body leaves the stored copy byte-identical. */
    result = m_importedFiles->refreshGeneratedFile(m_refreshSnapshot, path);
    QFile::remove(path);
    if (result.value(QStringLiteral("error")).toString() == QLatin1String("changed")) {
        setError(ConfigError, tr("The file changed while it was refreshing, so it was left as it is."));
    } else if (result.value(QStringLiteral("error")).toString() == QLatin1String("untold")) {
        setError(ParseError, result.value(QStringLiteral("detail")).toString());
    } else if (!result.value(QStringLiteral("ok")).toBool()) {
        setError(ParseError, tr("The refreshed file could not be read back, so the stored copy was kept."));
    }
    endRefresh(result);
}

} // namespace dsd_qt
