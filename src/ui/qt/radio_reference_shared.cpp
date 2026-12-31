// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* RadioReferenceModel over the files that the terminal program has too: an import and the end of a refresh are handed to
   the library's worker, and answered once it is through. A record has what the terminal's own imports have, so that
   either program can start, refresh and remove what the other one imported. */

#include "radio_reference_model.h"

#include <QByteArray>
#include <QChar>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <memory>
#include <utility>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>

#include "imported_files_model.h"
#include "shared_imports.h"

namespace dsd_qt {

namespace {

/* How @p plan starts its system. */
dsd_rr_recipe
recipe_of(const QVariantMap& plan) {
    const QVariantMap more = plan.value(QStringLiteral("record")).toMap();
    dsd_rr_import_plan built = {};
    built.ok = plan.value(QStringLiteral("ok")).toBool() ? 1 : 0;
    built.protocol = static_cast<dsd_rr_protocol>(plan.value(QStringLiteral("protocol")).toInt());
    built.tune_hz = more.value(QStringLiteral("tuneHz")).toLongLong();
    built.trunking = plan.value(QStringLiteral("trunking")).toBool() ? 1 : 0;
    built.scan_list = plan.value(QStringLiteral("scanList")).toBool() ? 1 : 0;
    built.simulcast = more.value(QStringLiteral("simulcast")).toInt();
    built.esk = more.value(QStringLiteral("esk")).toInt();
    dsd_rr_recipe recipe = {};
    dsd_rr_recipe_from_plan(&built, &recipe);
    return recipe;
}

/* The record of the file @p kind that @p plan has, from the system it was made for and its sites @p site_ids. False for
   a channel map with more sites than a record can name. */
bool
make_record(const char* kind, const QVariantMap& plan, const QString& site_ids, dsd_import_record* record) {
    const QVariantMap more = plan.value(QStringLiteral("record")).toMap();
    *record = {};
    DSD_SNPRINTF(record->rr.kind, sizeof record->rr.kind, "%s", kind);
    record->rr.sid = more.value(QStringLiteral("sid")).toInt();
    record->rr.partial_enc_as_de = plan.value(QStringLiteral("partialEncAsDe"), true).toBool() ? 1 : 0;
    record->policy = plan.value(QStringLiteral("encryptionPolicy")).toInt();
    DSD_SNPRINTF(record->rr.system_name, sizeof record->rr.system_name, "%s",
                 more.value(QStringLiteral("systemName")).toString().toUtf8().constData());
    return dsd_import_record_set_sites(record, site_ids.toUtf8().constData()) == 0;
}

/* Makes @p record that of one site, or of the repeaters of one list: with its name and how to start it. */
void
describe_site(const QVariantMap& plan, dsd_import_record* record) {
    const QVariantMap more = plan.value(QStringLiteral("record")).toMap();
    DSD_SNPRINTF(record->rr.site_label, sizeof record->rr.site_label, "%s",
                 more.value(QStringLiteral("siteLabel")).toString().toUtf8().constData());
    record->rr.recipe = recipe_of(plan);
}

/* Why the file stays as it is, for the outcomes that RadioReference's answer decides. */
QString
stays_text(dsd_rr_refresh_outcome outcome) {
    switch (outcome) {
        case DSD_RR_REFRESH_SYSTEM_UNKNOWN:
            return RadioReferenceModel::tr(
                "RadioReference did not say what kind of system this is now, so the stored copy was kept.");
        case DSD_RR_REFRESH_SITES_GONE:
            return RadioReferenceModel::tr("RadioReference no longer lists the site this file was built from.");
        case DSD_RR_REFRESH_SITE_SHARED:
            return RadioReferenceModel::tr(
                "RadioReference now lists more than one site with this file's id, so it was not refreshed.");
        case DSD_RR_REFRESH_NONE_LISTED:
            return RadioReferenceModel::tr("RadioReference has no data for this file any more.");
        case DSD_RR_REFRESH_NO_USABLE_ID:
            return RadioReferenceModel::tr("None of the talkgroups RadioReference lists has an ID dsd-neo can use, so "
                                           "the stored copy was kept.");
        default: return RadioReferenceModel::tr("The refreshed data could not be turned into a file.");
    }
}

/* Why the library did not put the new text in, @p there whether it still lists the file. */
QString
not_refreshed_text(const QVariantMap& result, bool there) {
    const QString error = result.value(QStringLiteral("error")).toString();
    const QString detail = result.value(QStringLiteral("detail")).toString();
    if (error == QLatin1String("changed")) {
        return there ? RadioReferenceModel::tr("The file changed while it was refreshing, so it was left as it is.")
                     : RadioReferenceModel::tr(
                           "That file is no longer in your library, so there was nothing to refresh.");
    }
    if (error == QLatin1String("unusable")) {
        return RadioReferenceModel::tr("The refreshed file could not be read back, so the stored copy was kept.");
    }
    return !detail.isEmpty() ? detail : RadioReferenceModel::tr("The refreshed file could not be written.");
}

} // namespace

bool
RadioReferenceModel::sharedPairs(const Import& import, QList<SharedPair>* pairs) {
    const QString name = import.systemName.isEmpty() ? tr("RadioReference") : import.systemName;
    const bool batch = !import.sites.isEmpty();
    const QVariantList plans = batch ? import.sites : QVariantList{import.plan};
    QStringList ids;
    for (const QVariant& plan : plans) {
        ids.append(plan.toMap().value(QStringLiteral("siteIds")).toString());
    }
    const bool several = plans.size() > 1;
    SharedPair first; // of one site: the list and the map, also when it came as a batch
    first.stem = batch && !several ? batchRowName(plans.constFirst().toMap(), import.systemName) : name;
    if (!import.groupText.isEmpty()) {
        const QVariantMap plan = plans.constFirst().toMap();
        first.group = import.groupText.toUtf8();
        if (!make_record("group", plan, ids.join(QLatin1Char(',')), &first.groupRecord)) {
            return false;
        }
        if (!several) { // the list of several sites is none of them, and starts nothing
            describe_site(plan, &first.groupRecord);
        }
    }
    for (qsizetype i = 0; i < plans.size(); i++) {
        const QVariantMap plan = plans.at(i).toMap();
        SharedPair site;
        site.stem = batchRowName(plan, import.systemName);
        site.chan = plan.value(QStringLiteral("chanCsvText")).toString().toUtf8();
        if (site.chan.isEmpty()) {
            continue;
        }
        if (!make_record("chan", plan, ids.at(i), &site.chanRecord)) {
            return false;
        }
        describe_site(plan, &site.chanRecord);
        if (several) {
            pairs->append(site);
        } else {
            first.chan = site.chan;
            first.chanRecord = site.chanRecord;
        }
    }
    pairs->prepend(first);
    return true;
}

QVariantMap
RadioReferenceModel::beginSharedImport(const QVariantMap& plan, const QString& systemName, int savedRow) {
    QVariantMap result{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("state")}};
    const bool batch = plan.value(QStringLiteral("batch")).toBool();
    if (batch ? !takesBatch(plan) : !plan.value(QStringLiteral("ok")).toBool()) {
        return result;
    }
    const Import import = importOf(plan, systemName, savedRow);
    QList<SharedPair> pairs;
    if (!sharedPairs(import, &pairs)) {
        return result;
    }
    const int id = m_importedFiles->beginPairs(pairs);
    m_sharedImports.insert(id, import);
    return {{QStringLiteral("ok"), false}, {QStringLiteral("pending"), true}, {QStringLiteral("id"), id}};
}

void
RadioReferenceModel::cancelSharedImport(int id) {
    const auto import = m_sharedImports.find(id);
    if (import != m_sharedImports.end()) {
        import->dropped = true;
        m_importedFiles->cancelImport(id);
    }
}

void
RadioReferenceModel::onSharedFinished(int id, const QVariantMap& result) {
    const bool ok = result.value(QStringLiteral("ok")).toBool();
    if (m_sharedRefreshes.contains(id)) {
        const QString path = m_sharedRefreshes.take(id);
        const bool idle = !busy();
        QVariantMap told = result;
        if (!ok) {
            told.insert(QStringLiteral("detail"), not_refreshed_text(result, m_importedFiles->rowForPath(path) >= 0));
        }
        if (idle) {
            Q_EMIT busyChanged();
        }
        Q_EMIT refreshFinished(m_importedFiles->rowForPath(path), told);
        return;
    }
    if (!m_sharedImports.contains(id)) {
        return; // somebody else's
    }
    const Import import = m_sharedImports.take(id);
    const QVariantList files = result.value(QStringLiteral("files")).toList();
    const bool untold = result.value(QStringLiteral("error")).toString() == QLatin1String("untold");
    const QVariant detail = result.value(QStringLiteral("detail"));
    QVariantMap told{{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), untold ? QStringLiteral("untold") : QStringLiteral("import")},
                     {QStringLiteral("detail"), detail}};
    if (import.dropped) {
        if (untold) { // nobody is there any more to be told
            LOG_WARN("Imports: %s\n", detail.toString().toUtf8().constData());
        }
        told = {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("cancelled")}};
    } else if (ok) {
        told = importResult(import, files);
        told.insert(QStringLiteral("files"), files);
    }
    Q_EMIT importAnswered(id, told);
}

QString
RadioReferenceModel::sharedRefreshRefusal(const SharedImport& file) {
    switch (dsd_rr_refresh_record_refusal(&file.entry.record.rr)) {
        case DSD_RR_REFRESH_NONE: return {};
        case DSD_RR_REFRESH_IDS_INCOMPLETE:
            return tr("This channel map includes a site RadioReference gives no id, so it cannot be refreshed.");
        case DSD_RR_REFRESH_NO_MEMORY: return stays_text(DSD_RR_REFRESH_NO_MEMORY);
        default: return tr("This file does not record which system it came from. Import it again to refresh it.");
    }
}

void
RadioReferenceModel::completeSharedRefresh() {
    const std::shared_ptr<const SharedImport> seen = m_refreshSeen;
    const dsd_import_record& before = seen->entry.record;
    dsd_rr_system_info info = {};
    info.protocol = m_protocol;
    DSD_SNPRINTF(info.name, sizeof info.name, "%s",
                 m_systemDetails.value(QStringLiteral("name")).toString().toUtf8().constData());
    const dsd_rr_refresh_system system = {
        m_sid, &info, m_siteData.items, m_siteData.count, m_talkgroupData.items, m_talkgroupData.count, 0};
    const dsd_rr_refresh_file file = {&before.rr, before.policy};
    dsd_rr_refresh_result made = {};
    if (dsd_rr_refresh_build(&system, &file, 1U, &made) != 0) {
        made.outcome = DSD_RR_REFRESH_NOT_MADE;
    }
    if (made.outcome != DSD_RR_REFRESH_DONE) {
        const EndedRefresh ended = forgetRefresh();
        const QString why = stays_text(made.outcome);
        dsd_rr_refresh_results_free(&made, 1U);
        setError(ServerError, why);
        answerRefresh(ended, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("open")}});
        return;
    }
    dsd_import_record record = before;
    record.rr = made.record;
    record.policy = made.policy;
    const QByteArray text(made.text, static_cast<qsizetype>(made.text_len));
    dsd_rr_refresh_results_free(&made, 1U);
    const bool idle = !busy();
    const EndedRefresh ended = forgetRefresh(); // first: beginRenewal() tells that an import runs
    m_sharedRefreshes.insert(m_importedFiles->beginRenewal(seen, text, record), ended.sharedPath);
    if (idle) { // until the file is in: one refresh at a time
        Q_EMIT busyChanged();
    }
}

} // namespace dsd_qt
