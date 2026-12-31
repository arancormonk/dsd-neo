// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_imports_radioreference.h"

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <functional>
#include <stdlib.h>
#include <utility>

#include "imported_files_model.h"
#include "radio_reference_model.h"
#include "shared_imports_checks.h"

#ifndef DSD_NEO_TEST_RR_FIXTURE_DIR
#error "DSD_NEO_TEST_RR_FIXTURE_DIR must be defined by the build"
#endif

namespace shared_imports_checks {

namespace {

/* What is between @p from and @p to in @p text. */
QByteArray
between(const QByteArray& text, const char* from, const char* to) {
    const qsizetype begin = text.indexOf(from);
    const qsizetype start = begin + static_cast<qsizetype>(qstrlen(from));
    const qsizetype end = begin < 0 ? -1 : text.indexOf(to, start);
    return end < 0 ? QByteArray() : text.mid(start, end - start);
}

/* The recorded answer to @p request. */
QByteArray
recorded_answer(const QByteArray& request) {
    static const QMap<QByteArray, QByteArray> leaves = {{"getTrsType", "trs_types"},
                                                        {"getTrsFlavor", "trs_flavors"},
                                                        {"getTrsVoice", "trs_voices"},
                                                        {"getTrsDetails", "trs_details_"},
                                                        {"getTrsSites", "trs_sites_"},
                                                        {"getTrsTalkgroups", "trs_talkgroups_"},
                                                        {"getTrsTalkgroupCats", "trs_talkgroup_cats_p25"}};
    const QByteArray sid = between(between(request, "<sid ", "/sid>"), ">", "<");
    QByteArray leaf = leaves.value(between(request, "<ns1:", ">"));
    if (leaf.endsWith('_')) {
        leaf += sid == "6673" ? "p25" : sid == "220" ? "edacs" : "dmr_conv";
        leaf += leaf == "trs_sites_dmr_conv" ? "_small" : "";
    }
    return leaf.isEmpty() ? QByteArray()
                          : file_at(QStringLiteral(DSD_NEO_TEST_RR_FIXTURE_DIR "/") + QString::fromUtf8(leaf + ".xml"));
}

int
perform(void* context, const dsd_rr_request* request, dsd_rr_response* response) {
    auto* const recorded = static_cast<Recorded*>(context);
    DSD_MEMSET(response, 0, sizeof *response);
    recorded->calls++;
    Gate* const gate = recorded->gate;
    if (gate != nullptr) {
        gate->pass();
    }
    QByteArray text = recorded_answer(QByteArray(request->body, static_cast<qsizetype>(request->body_len)));
    for (const auto& edit : recorded->edits) {
        text.replace(edit.first, edit.second);
    }
    const auto size = static_cast<size_t>(text.size());
    response->body = text.isEmpty() ? nullptr : static_cast<char*>(malloc(size + 1U));
    if (response->body == nullptr) {
        response->status = DSD_RR_ERR_HTTP;
        return -1;
    }
    DSD_MEMCPY(response->body, text.constData(), size + 1U);
    response->body_len = size;
    response->http_status = 200;
    response->status = DSD_RR_OK;
    return 0;
}

} // namespace

Window::Window() : m_transport{&perform, &recorded} {
    using Model = dsd_qt::RadioReferenceModel;
    prefs.setRrUsername(QStringLiteral("somebody"));
    prefs.setRrAppKey(QStringLiteral("key"));
    model.setPassword(QStringLiteral("word"));
    model.setTransportForTests(&m_transport);
    QObject::connect(&model, &Model::importAnswered, &model,
                     [this](int id, const QVariantMap& result) { answers.append({id, result}); });
    QObject::connect(&model, &Model::refreshFinished, &model, [this](int row, const QVariantMap& result) {
        rows.append(row);
        refreshed.append(result);
    });
    settle(files);
}

bool
Window::until(const std::function<bool()>& done) {
    return wait_for(files, done);
}

void
Window::load(int sid) {
    model.loadSystem(sid);
    expect("the system is loaded", until([this]() { return !model.busy(); }) && !model.sites().isEmpty());
}

QVariantMap
Window::begin(const QList<int>& sites, const QVariantMap& options) {
    QVariantList chosen;
    for (const int site : sites) {
        chosen.append(site);
    }
    return model.performImport(model.buildImportPlan(chosen, options), QStringLiteral("SARA — Johnson"), -1);
}

QVariantMap
Window::answer_to(int id) {
    const auto is_it = [id](const QPair<int, QVariantMap>& answer) { return answer.first == id; };
    expect("a request is answered", until([&]() { return std::any_of(answers.cbegin(), answers.cend(), is_it); }));
    settle(files); // whatever would be a second answer has come by then
    expect("once", std::count_if(answers.cbegin(), answers.cend(), is_it) == 1);
    const auto answer = std::find_if(answers.cbegin(), answers.cend(), is_it);
    return answer != answers.cend() ? answer->second : QVariantMap();
}

QVariantMap
Window::import(const QList<int>& sites, const QVariantMap& options) {
    const QVariantMap begun = begin(sites, options);
    expect("an import is begun", begun.value(QStringLiteral("pending")).toBool());
    return answer_to(begun.value(QStringLiteral("id")).toInt());
}

QVariantMap
Window::refresh(const QString& name) {
    const qsizetype before = refreshed.size();
    expect("a refresh is begun", model.refreshRow(files.rowForPath(import_path(name))));
    expect("a refresh is answered", until([&]() { return refreshed.size() > before; }));
    settle(files);
    expect("once", refreshed.size() == before + 1);
    return refreshed.value(before);
}

} // namespace shared_imports_checks
