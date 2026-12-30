// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Answers of the window held to what they are known to be: in full, or by a checksum where there are more of them
 * than a table can show.
 */
#ifndef DSD_NEO_TESTS_UI_KNOWN_ANSWERS_H
#define DSD_NEO_TESTS_UI_KNOWN_ANSWERS_H

#include <QByteArray>
#include <QCryptographicHash>
#include <QLatin1Char>
#include <QLatin1String>
#include <QString>
#include <QStringList>
#include <QtGlobal>
#include <cstddef>
#include <cstdio>
#include <qtenvironmentvariables.h>

#include <dsd-neo/core/safe_api.h>

namespace known_answers {

/** @brief The number of wrong answers so far. */
inline int&
failures() {
    static int count = 0;
    return count;
}

/** @brief Holds the answer in row @p row of @p table to @p expected. */
inline void
expect_text(const char* table, qsizetype row, const QString& actual, const QString& expected) {
    if (actual != expected) {
        DSD_FPRINTF(stderr, "FAIL: %s, row %lld gives\n  %s\nnot\n  %s\n", table, static_cast<long long>(row),
                    actual.toUtf8().constData(), expected.toUtf8().constData());
        ++failures();
    }
}

/** @brief Holds @p answers to the rows of @p expected, one to each. */
template <std::size_t Rows>
void
expect_table(const char* table, const QStringList& answers, const char* const (&expected)[Rows]) {
    if (static_cast<std::size_t>(answers.size()) != Rows) {
        DSD_FPRINTF(stderr, "FAIL: %s has %zu rows, not %lld\n", table, Rows, static_cast<long long>(answers.size()));
        ++failures();
        return;
    }
    for (std::size_t row = 0; row < Rows; ++row) {
        const auto at = static_cast<qsizetype>(row);
        expect_text(table, at, answers.at(at), QString::fromUtf8(expected[row]));
    }
}

/** @brief @p words on one line, from which each can be told: one that is empty or has a blank, a quote or a backslash
 * stands in quotes. The names of folders that differ from one machine to the next go before that (each_told()): one with a
 * blank in it would bring quotes with it. */
inline QString
line_of(const QStringList& words) {
    QStringList line;
    for (QString word : words) {
        const bool plain = !word.isEmpty() && !word.contains(QLatin1Char(' ')) && !word.contains(QLatin1Char('"'))
                           && !word.contains(QLatin1Char('\\'));
        if (!plain) {
            word.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
            word.replace(QLatin1Char('"'), QLatin1String("\\\""));
            word = QLatin1Char('"') + word + QLatin1Char('"');
        }
        line << word;
    }
    return line.join(QLatin1Char(' '));
}

/** @brief @p words, each as @p told makes it. */
template <typename Told>
QStringList
each_told(QStringList words, const Told& told) {
    for (QString& word : words) {
        word = told(word);
    }
    return words;
}

/** @brief Holds @p answers to @p checksum. When it differs and the change is meant, run the test with
 * DSD_NEO_TEST_PRINT_ANSWERS set before and after the change, and compare what it prints. */
inline void
expect_answers(const char* table, const QStringList& answers, const char* checksum) {
    if (qEnvironmentVariableIsSet("DSD_NEO_TEST_PRINT_ANSWERS")) {
        for (const QString& answer : answers) {
            DSD_FPRINTF(stderr, "%s: %s\n", table, answer.toUtf8().constData());
        }
    }
    const QByteArray hash =
        QCryptographicHash::hash(answers.join(QLatin1Char('\n')).toUtf8(), QCryptographicHash::Sha256).toHex();
    expect_text(table, answers.size(), QString::fromLatin1(hash.left(16)), QString::fromLatin1(checksum));
}

} // namespace known_answers

#endif /* DSD_NEO_TESTS_UI_KNOWN_ANSWERS_H */
