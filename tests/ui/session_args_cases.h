// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What UI_QT_SESSION_ARGS_DIFFERENTIAL gives the window's start rules and the session plan's: values, options,
 * whole starts and scans, known ones and random ones. The random ones are the same on every run and every platform.
 */

#ifndef DSD_NEO_TESTS_UI_SESSION_ARGS_CASES_H_
#define DSD_NEO_TESTS_UI_SESSION_ARGS_CASES_H_

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

#include <dsd-neo/app_control/session_message.h>

#include "session_args.h"

/* A value of each type a record can hold, and texts that numbers and yes or no fields read differently. */
QVariantList typed_values();

const QStringList& key_types();
const QStringList& flags();
const QStringList& squelches();
/* Words of every sort: options with and without a value, known and not, grouped, their values attached or not, words
   that are none, and the end of the options. */
const QStringList& option_words();
/* Each option a gate names, and options that begin like one. */
const QStringList& gated_options();

/* A number below @p count. One draw a statement: compilers do not agree on the order of arguments. */
unsigned draw(unsigned count);

template <typename List>
auto
one_of(const List& list) {
    return list.at(static_cast<qsizetype>(draw(static_cast<unsigned>(list.size()))));
}

/* @p text as it is in half of the cases, else with one to three characters put in, taken out or replaced. */
QString spoiled(QString text);
/* A value for a field that usually holds a text of @p texts. */
QVariant field_value(const QStringList& texts);
QVariantMap random_airspy();
QString random_key();
QString random_options();

struct StartCase {
    QVariantMap system;
    dsd_qt::SessionArgPrefs prefs;
    /* What the window's build says of a known start with one fault. */
    dsd_qt::SessionArgsError error = dsd_qt::SessionArgsError::None;
};

/* A start that nothing is wrong with. */
QVariantMap sound_system(const QString& source);
/* One for each refusal of a start, in the order a start asks for them, and for each way to one that has several. */
const QList<StartCase>& faulty_starts();
/* @p first with what is wrong with @p second added: its fields in place of those of the same name, but its typed
   options after the others. */
StartCase with_fault(StartCase first, const StartCase& second);
/* Starts that turn on one rule each, whatever becomes of them. */
QList<StartCase> special_starts();
StartCase random_start();

struct ScanCase {
    /* The list and the app's settings; the refusal of a start is not used. */
    StartCase start;
    QString first_freq = QStringLiteral("155.5");
    QStringList paths{QStringLiteral("/lists/a.csv")};
    bool tetra = false;
    /* Whose sentence the window's build gives for a known scan with one fault. */
    dsd_session::MessageId refusal = dsd_session::MessageId::None;
};

/* A list that nothing is wrong with. */
QVariantMap sound_list(const QString& source);
/* One for each refusal of a scan, in the order a scan asks for them, and for each way to one that has several. */
const QList<ScanCase>& faulty_scans();
/* with_fault() for a scan: what is wrong with @p second added to @p first. */
ScanCase with_fault(ScanCase first, const ScanCase& second);
/* Scans that turn on one rule each, whatever becomes of them. */
QList<ScanCase> special_scans();
ScanCase random_scan();

/* The settings that keep two lists apart, in the order they are looked at: each the change of one that sound_list("usb")
   does not have. */
const QList<QVariantMap>& list_changes();
/* @p list with @p changes in place of its own fields. */
QVariantMap changed(QVariantMap list, const QVariantMap& changes);
/* Two lists for one receiver that differ in up to two settings, or in how one is written. */
QPair<QVariantMap, QVariantMap> random_lists();

#endif /* DSD_NEO_TESTS_UI_SESSION_ARGS_CASES_H_ */
