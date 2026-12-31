// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a kind in the record beside a shared import (dsd_rr_provenance::kind) is called in the window.
 */

#ifndef DSD_NEO_SRC_UI_QT_IMPORT_KINDS_H_
#define DSD_NEO_SRC_UI_QT_IMPORT_KINDS_H_

#include <QByteArray>
#include <QLatin1String>
#include <QString>
#include <algorithm>
#include <iterator>

namespace dsd_qt {

struct ImportKind {
    const char* kind;
    /** The type in imported_files.json and of ImportedFilesModel. */
    const char* type;
};

constexpr ImportKind kImportKinds[] = {{"group", "group"},       {"chan", "chan"},        {"iden", "p25Bandplan"},
                                       {"src", "src"},           {"keysDec", "keysDec"},  {"keysHex", "keysHex"},
                                       {"vertex", "vertexKeys"}, {"tgkeys", "dmrTgKeys"}, {"targets", "trunkTargets"}};

/** @brief The type of a file whose record has @p kind; empty for a kind that is unknown. */
inline QString
import_type_of(const char* kind) {
    const auto* const found = std::find_if(std::begin(kImportKinds), std::end(kImportKinds),
                                           [kind](const ImportKind& one) { return qstrcmp(one.kind, kind) == 0; });
    return found != std::end(kImportKinds) ? QString::fromLatin1(found->type) : QString();
}

/** @brief The kind in the record of a file of @p type; "" for a type that is unknown. */
inline const char*
import_kind_of(const QString& type) {
    const auto* const found = std::find_if(std::begin(kImportKinds), std::end(kImportKinds),
                                           [&type](const ImportKind& one) { return type == QLatin1String(one.type); });
    return found != std::end(kImportKinds) ? found->kind : "";
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_IMPORT_KINDS_H_ */
