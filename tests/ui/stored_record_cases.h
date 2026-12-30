// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the parts of UI_QT_STORED_RECORD and UI_QT_STORED_PROFILE share: generated records as JSON text, and
 * records as facts.
 *
 * A record's facts are its fields by name, each as one text that tells values apart exactly when a start or a screen
 * does. The window's side makes them from what its own models hold, with the expressions its own readers use, the other
 * side from the structs of stored_record.h.
 */
#ifndef DSD_NEO_TESTS_UI_STORED_RECORD_CASES_H
#define DSD_NEO_TESTS_UI_STORED_RECORD_CASES_H

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <random>
#include <vector>

namespace stored_record_test {

using Facts = QMap<QString, QString>;

/** @brief Counts a failure and names it: what was compared, and @p detail, which holds made-up values alone. */
void fail_at(int line, const char* what, const QString& detail = QString());
int failures();

/* EXPECT(condition, what[, detail]): the detail is made for a failure only. */
#define EXPECT(condition, ...)                                                                                         \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            stored_record_test::fail_at(__LINE__, __VA_ARGS__);                                                        \
        }                                                                                                              \
    } while (false)

/** @brief Names the facts that differ. */
void expect_same_facts_at(int line, const Facts& ours, const Facts& windows, const char* what, const QByteArray& text);

/** The same numbers on every platform: no distribution of the library is used. */
class Random {
  public:
    explicit Random(std::uint32_t seed) : m_engine(seed) {}

    std::size_t
    below(std::size_t count) {
        return m_engine() % count;
    }

    bool
    percent(std::size_t chance) {
        return below(100) < chance;
    }

  private:
    std::mt19937 m_engine;
};

/** A field and the JSON it has. */
struct FieldCases {
    const char* key = nullptr;
    /** As its editor stores it, which the window writes unchanged. */
    std::vector<const char*> usual;
    /** As an older version or a person's own editor stored it. */
    std::vector<const char*> older = {};
    /** The field gets no number beyond int: the running Qt reads one otherwise in a time, and the window writes a
        coordinate of -2^63, which is none, in another spelling than the one its own reader gives it. */
    bool no_wide = false;
    /** Qt makes a list of a text's characters: a list gets no text, and no object. */
    bool is_list = false;
};

/** @brief An object with some of @p fields in it: mostly usual values, some of a wrong type, white space, names out of
 * order, escaped or twice, and members nobody knows. @p uid is its JSON, empty for none. */
QByteArray record_text(Random& random, const std::vector<FieldCases>& fields, const QByteArray& uid);

/** @brief One to four of @p fields with usual values, as an editor hands them over. */
QVariantMap edit_of(Random& random, const std::vector<FieldCases>& fields);

/** @brief The members of the JSON object @p text. */
dsd_library::Fields fields_of(const QByteArray& text);
dsd_library::Fields fields_of(const QVariantMap& map);
QVariantMap map_of(const QByteArray& text);

/** @brief @p array_text as the window writes it once it has loaded it. */
QByteArray rewritten(const QByteArray& array_text);

QByteArray joined(dsd_library::Store store, const std::vector<dsd_library::Row>& rows);
std::vector<dsd_library::Row> split(dsd_library::Store store, const QByteArray& text);

/** A store of the window's and what both sides make of its records. */
struct StoreCase {
    dsd_library::Store store = dsd_library::Store::Systems;
    const char* file = nullptr;
    /** Loads the file into the window's model: the facts of every row. */
    std::function<std::vector<Facts>()> window;
    /** The same, then saves each edit that is not empty through the model. Gives what its editor makes of each. */
    std::function<std::vector<QVariantMap>(const std::vector<QVariantMap>& edits)> window_edit;
    std::function<Facts(const dsd_library::Fields&)> ours;
    /** For differing_unknown(). */
    QMap<QString, QStringList> known;
};

/** @brief @p fields with @p draft saved into them. */
dsd_library::Fields edited(dsd_library::Store store, const dsd_library::Fields& fields,
                           const dsd_library::Fields& draft);

/** A copy of a store that this side saves its edits into. */
struct OurStore {
    std::vector<dsd_library::Row> rows;
    /** The window wrote it: then it must stay the window's byte for byte, but for a member nobody knows in an object that
        an edit replaced, which the window drops. */
    bool by_window = false;
};

/** @brief Both sides save @p edits, one for each row of the file as it is or an empty one for none, and load again: the
 * window its file, this side each of @p stores. */
void check_edits(const StoreCase& store, const std::vector<QVariantMap>& edits, std::vector<OurStore>* stores);

/** @brief Edits the file, whose rows are @p rows here, twice: @p rows itself, and after the first time also what the
 * window has written by then. */
void check_two_edits(const StoreCase& store, const std::vector<dsd_library::Row>& rows,
                     const std::vector<QVariantMap>& first, const std::vector<QVariantMap>& second);

/** @brief The fields that differ in two rows as the window sees them. */
QStringList window_differing(const StoreCase& store, const Facts& a, const Facts& b, const QByteArray& text_a,
                             const QByteArray& text_b);

/** @brief Compares differing_fields() of two rows, both ways round, with window_differing(). */
void check_pair(const StoreCase& store, const Facts& a, const Facts& b, const QByteArray& text_a,
                const QByteArray& text_b);

/** @brief Replaces @p name in the application's data folder, or reads it. */
void write_store(const char* name, const QByteArray& text);
QByteArray read_store(const char* name);

QString fact(const QString& text);
QString fact(const dsd_session::Text& text);
QString fact(bool value);
QString fact(std::int64_t value);
QString fact(double value);
QString fact(const dsd_session::OptionalInt& value);
QString fact(const dsd_session::OptionalText& value);
QString fact(const dsd_session::AirspyInput& airspy);

/** @brief Every member of a builder's input. */
Facts input_facts(const dsd_session::SystemInput& input);
Facts input_facts(const dsd_session::ScanListInput& input);

/** @brief The facts that differ. */
QStringList differing(const Facts& a, const Facts& b);

/** @brief The fields differing_fields() gives, sorted. */
QStringList differing(dsd_library::Store store, const dsd_library::Fields& a, const dsd_library::Fields& b);

/** @brief The fields of @p a and @p b outside @p known that differ, and those of @p known with a list of members whose
 * other members differ. */
QStringList differing_unknown(const QVariantMap& a, const QVariantMap& b, const QMap<QString, QStringList>& known);

/* The parts. */
void check_numbers_and_texts();
void check_files();
void check_systems();
void check_scan_lists();
void check_settings();

} // namespace stored_record_test

#endif /* DSD_NEO_TESTS_UI_STORED_RECORD_CASES_H */
