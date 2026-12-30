// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Stored saved systems, scan lists and shared settings: taken apart and written as the window writes its own files.
 * Saved systems are read, compared and made ready to be saved.
 *
 * A record keeps each field as the text it was stored as (Fields). A StoredSystem is what read_system() makes of a
 * whole record: a field's meaning can hang on another one, so no field is read alone. Fields the reader does not know
 * are kept, and compared by their text.
 *
 * A value that is not of its field's type is read by one rule, the same in every build:
 * - A text field takes a number or true/false as it is written; anything else reads as empty.
 * - A number field takes a number, rounded half away from zero, a text of digits, true as 1 and false as 0. What is
 *   out of range or anything else reads as the field's default.
 * - A yes/no field takes true and false, a number that does not round to zero as yes, and a text other than "", "0" and
 *   "false" as yes; anything else is no.
 *
 * Nothing here opens a file. Records hold keys and passwords: a record's storage is wiped when it is freed, the texts of
 * a struct and short-lived copies are not. Never show or log a value whose field_rule() does not say it may be shown.
 *
 * With too little memory split_rows() gives CannotRead, and every other function throws std::bad_alloc and leaves its
 * arguments as they were. Nothing reads as empty for want of memory.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_STORED_RECORD_H
#define DSD_NEO_APP_CONTROL_STORED_RECORD_H

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace dsd_library {

using dsd_session::OptionalInt;
using dsd_session::Text;

/* ---- Stored text ---- */

/** @brief Overwrites the @p size bytes at @p storage, which are about to be freed. */
void wipe_storage(void* storage, std::size_t size) noexcept;

/** Wipes what it frees. For a vector, whose elements never lie inside the object itself as a short string's do. */
template <typename T>
struct WipingAllocator {
    using value_type = T;

    WipingAllocator() = default;

    template <typename U>
    explicit WipingAllocator(const WipingAllocator<U>& /*other*/) noexcept {}

    static T*
    allocate(std::size_t count) {
        return static_cast<T*>(::operator new(count * sizeof(T)));
    }

    static void
    deallocate(T* storage, std::size_t count) noexcept {
        wipe_storage(storage, count * sizeof(T));
        ::operator delete(storage);
    }
};

template <typename T, typename U>
bool
operator==(const WipingAllocator<T>& /*a*/, const WipingAllocator<U>& /*b*/) noexcept {
    return true;
}

template <typename T, typename U>
bool
operator!=(const WipingAllocator<T>& /*a*/, const WipingAllocator<U>& /*b*/) noexcept {
    return false;
}

/** One JSON value as split_rows() leaves it and the window writes it: no white space, the names of an object sorted and
 * each once, texts and numbers in their one spelling. Two of them are the same value when they are the same bytes. */
using Json = std::vector<char, WipingAllocator<char>>;

/** The fields of one record by name, in the order they are written in. */
using Fields = std::map<Text, Json, std::less<>>;

struct Row {
    /** The library this record was read from. */
    std::string mark;
    /** The record's id as its reader takes it; empty when it has none or one that is no id, and for the settings. Two
        rows of a damaged file can have the same. */
    Text uid;
    Fields fields;
};

enum class Store { Systems, ScanLists, Profiles, Settings };

struct StoredRows {
    enum class State {
        Whole,
        /** Not the store's grammar or type, then without rows, or with elements that are no records, which are left out. */
        Damaged,
        /** Over 16 MB, as it is or as the window would write it, over a million values or 32 levels, or there is too
            little memory. Not damaged, for all this can tell. It has no rows. */
        CannotRead
    };

    State state = State::Whole;
    std::vector<Row> rows;
};

/** @brief The records in the @p size bytes at @p text, the content of @p store's file: an array of objects, for the
 * settings one object, which gives one row. */
StoredRows split_rows(Store store, const char* text, std::size_t size, const std::string& mark);

/** @brief The content of @p store's file with @p rows in it, byte for byte as the window writes the same records. Of the
 * settings only the first row is written. */
Json join_rows(Store store, const std::vector<Row>& rows);

/* ---- Saved systems ---- */

/** A saved system. A field that is left out reads as the default here, as one that cannot be read does. */
struct StoredSystem {
    Text name;
    Text source;
    Text host;
    Text file_path;
    dsd_session::AirspyInput airspy;
    Text rtl_serial;
    Text ppm;
    Text freq_mhz;
    Text decode_flag;
    dsd_session::RadioInput radio;
    Text hangtime;
    Text extra_args;
    Text channel_csv;
    Text group_csv;
    Text bandplan_csv;
    Text source_csv;
    std::vector<dsd_session::DmrChannel> dmr_channels;
    /** The key's kind. Stored as a number by old versions, whose 0 was a basic key or, without a value, no key. */
    Text key_type;
    Text key_value;
    Text profile_uid;
    Text key_csv;
    /** The states and counties, checked and each id once, as the window saves them; "{}" for none. A record that is no
        site can have them. */
    Json place = {'{', '}'};
    std::int64_t last_heard = 0;
    /* Nothing in a record that is no site (is_site()), as has_site_pos and avoid_site are. */
    Text site_name;
    std::vector<std::int64_t> site_freqs_hz;
    double site_lat = 0.0;
    double site_lon = 0.0;

    int rr_sid = 0;
    int rr_site_id = 0;
    /** 0 for none and for a value that is no whole number; one above 65535 stays, and no start takes it. */
    int port = 0;
    /** -1 follows the app, 0 is off, 1 is on. A stored false is an old store's untouched switch, which follows. */
    int bias_tee = -1;
    /** -1 for the app's, else 0 to 49. */
    int gain_db = -1;
    int bandwidth_khz = -1;
    int force_key = 0;
    bool trunking = false;
    bool key_csv_hex = false;
    bool has_site_pos = false;
    bool avoid_site = false;
    bool remember_talkgroups = true;

    /** Whether the record names a RadioReference site. */
    bool
    is_site() const {
        return rr_sid > 0 && rr_site_id > 0;
    }
};

StoredSystem read_system(const Fields& fields);

/** @brief What @p system gives a start. What a start adds is not in it: the decryption profile that profile_uid names,
 * the file made from dmr_channels, the app receiver and the ranges of a Signal search. */
dsd_session::SystemInput system_input(const StoredSystem& system);

/* ---- Comparing and saving ---- */

/** Fields that are one to the user: a change of any of them is a change of the group. Bits, for FieldRule::with. */
enum FieldGroup : unsigned {
    kNoGroup = 0,
    kReceiverGroup = 1U << 0,
    kModeGroup = 1U << 1,
    kSiteGroup = 1U << 2,
    kKeysGroup = 1U << 3,
    kProfileGroup = 1U << 4
};

struct FieldRule {
    /** One FieldGroup; kNoGroup for a field that stands alone. */
    unsigned group = kNoGroup;
    /** The other groups this field clashes with. */
    unsigned with = kNoGroup;
    /** Whether a message may hold the field's value. */
    bool may_show = false;
};

/** @brief The rule of field @p key; of a field the readers do not know, one that stands alone and is not shown. */
FieldRule field_rule(Store store, const Text& key);

/** @brief Whether a change of @p key here and one of @p other there cannot both be kept. */
bool fields_clash(Store store, const Text& key, const Text& other);

/** @brief The fields that do not mean the same in @p a and @p b, two records of @p store. Known fields are compared by
 * what the reader makes of the whole record, unknown ones by their text, also inside a field that is an object. Scan
 * lists and settings have no reader yet: all their fields are unknown. The id is not compared, nor is what follows from
 * another field. */
std::vector<Text> differing_fields(Store store, const Fields& a, const Fields& b);

/**
 * @brief Makes @p row, the record @p before with fields of @p draft in it, ready to be saved. For a new record @p before
 * is empty.
 *
 * Where the meaning of a field that @p draft leaves alone hangs on one it changes, the field gets the value it had or
 * now has, so that no old value comes back with a later change. The id stays. So does what the reader does not know
 * inside an object that @p draft replaces, but for the radio settings: a start refuses one that nobody knows, and new
 * ones end that.
 *
 * What an editor does before it saves is the caller's: to end the site when the tuning changes, and to give a place that
 * is imported again with ids alone the names and states it had.
 */
void settle(Store store, const Fields& before, const Fields& draft, Fields* row);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_STORED_RECORD_H */
