// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Stored saved systems, scan lists, decryption profiles and shared settings: read as the window reads its own
 * files, compared, and made ready to be saved.
 *
 * A record keeps each field as the text it was stored as (Fields). The structs are what a reader makes of a whole record
 * (read_system() and the like): a field's meaning can hang on another one, so no field is read alone. Fields the readers
 * do not know are kept, and compared by their text.
 *
 * A value that is not of its field's type is read by one rule, the same in every build:
 * - A text field takes a number or true/false as it is written; anything else reads as empty.
 * - A number field takes a number, rounded half away from zero, a text of digits, true as 1 and false as 0. What is
 *   out of range or anything else reads as the field's default.
 * - A yes/no field takes true and false, a number that does not round to zero as yes, and a text other than "", "0" and
 *   "false" as yes; anything else is no.
 *
 * Nothing here opens a file; is_readable_file() only asks about one. Records hold keys and passwords: a record's
 * storage is wiped when it is freed, the texts of a struct and short-lived copies are not. Never show or log a value
 * whose field_rule() does not say it may be shown.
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
#include <dsd-neo/app_control/session_message.h>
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
        CannotRead,
        /** Of a library: there is no file, and it always has one. It has no rows; of the settings there is one without
            fields. It can be saved like a damaged one. */
        Missing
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

/* ---- Scan lists ---- */

/** A number of a scan list, which is checked by its text and used as a number. */
struct StoredNumber {
    OptionalInt number;
    /** Empty for a stored null. */
    Text text;
};

/** One target of a scan list. */
struct StoredScanEntry {
    /** Empty for one that has none. */
    Text uid;
    /** "system" or "freq". */
    Text kind = u"freq";
    Text system_uid;
    Text name;
    Text protocol;
    Text freq_mhz;
    bool enabled = true;
    /* Not valid for a value whose text is no whole number. */
    OptionalInt dwell_ms = {true, 0};
    OptionalInt hold_ms = {true, 0};
    OptionalInt gain_db = {true, -1};
    Text modulation;
    /** "inherit", "profile" or "none". */
    Text decryption_mode = u"inherit";
    Text profile_uid;
    /** The members of the entry that are none of these. */
    Fields unknown;
};

struct StoredScanList {
    Text name;
    Text source = u"usb";
    /** Whether the source was stored as text: a start checks the endpoint only then. */
    bool source_is_text = true;
    Text host;
    dsd_session::PortInput port = {true, 1234};
    dsd_session::AirspyInput airspy;
    Text rtl_serial;
    dsd_session::BiasTeeInput bias_tee = {false, false, {true, -1}};
    Text bias_text = u"-1";
    Text ppm;
    StoredNumber gain_db = {{true, -1}, u"-1"};
    StoredNumber bandwidth_khz = {{true, -1}, u"-1"};
    bool voice_only = false;
    bool skip_silent = false;
    StoredNumber dwell_ms = {{true, 0}, u"0"};
    StoredNumber hold_ms = {{true, 0}, u"0"};
    Text group_csv;
    Text source_csv;
    std::int64_t last_heard = 0;
    bool is_draft = false;
    /** "csv" for the targets of a file, "entries" for its own. */
    Text target_source = u"entries";
    /** Empty unless target_source is "csv". */
    Text targets_csv;
    /** None when target_source is "csv". */
    std::vector<StoredScanEntry> entries;
};

StoredScanList read_scan_list(const Fields& fields);

/** @brief What @p list gives a scan. The targets come from its entries or its file, and are not in it. */
dsd_session::ScanListInput scan_list_input(const StoredScanList& list);

/* ---- Decryption profiles ---- */

/** Why a saved decryption profile cannot be used. */
enum class ProfileRefusal {
    None,
    /** There is none with that id. */
    Missing,
    /** What the decoder takes was not made from it yet, or has a reference that is none: it has to be saved again. */
    SaveAgain,
    /** A key file of it, or its talkgroup key map, is no file that can be read. */
    KeyFile
};

/** @brief The sentence for @p refusal; None for none. */
dsd_session::Message profile_refused(ProfileRefusal refusal);

/** What a running session is asked for a profile, beyond the key fields and the profile of a SystemInput. */
struct LiveProfile {
    /** Its keystream is a vendor's, by its record or by what was compiled, or it has arguments of one: only a start can
        take it, and a running session refuses it. */
    bool vendor = false;
    /** DSD_APP_KEY_SOURCE_NONE, _COLLECTION or _DIRECT of commands.h. */
    int source = 0;
    /** The forcing to set, 0 for none. Not valid when the session keeps its own. */
    OptionalInt force;
};

/** @brief Whether @p path is a file, or a link to one, that can be read. It is not opened. */
bool is_readable_file(const Text& path);

/**
 * @brief Puts what the decoder takes of the profile @p uid, the first in @p profiles with that id, into @p system: its
 * key fields and its profile, a direct key as the decoder reads it.
 *
 * A start and a scan entry give the system that uses the profile. What the profile leaves out stays there as it was. A
 * running session gives an empty one and also asks for @p live, whose refusal of a vendor's keystream comes after those
 * here. When the profile is refused, @p system and @p live stay as they were.
 *
 * @p readable is asked for each file the profile names.
 */
ProfileRefusal use_profile(const std::vector<Row>& profiles, const Text& uid, dsd_session::SystemInput* system,
                           LiveProfile* live = nullptr,
                           const std::function<bool(const Text& path)>& readable = is_readable_file);

/* ---- Settings ---- */

/** A shortcut pinned to the start screen. */
struct StoredPin {
    /** "system", "site", "scan", "search" or "explore". */
    Text kind;
    /** Of a system or a site its id in one form; empty for the last two. */
    Text uid;
};

/** How many of them count. */
constexpr std::size_t kMostPins = 6;

/** The receiver a Signal search or Explore was last started on. */
struct StoredTuner {
    /** "usb", "airspy" or "rtltcp"; empty for none yet. */
    Text source;
    Text host;
    int port = 1234;
};

/** The settings the programs share. Each reads as its default when it is left out or holds what it cannot. */
struct StoredSettings {
    Text last_started_kind;
    Text last_started_uid;
    /** The other scan lists of the scan last started. */
    std::vector<Text> last_started_companions;
    std::vector<StoredPin> pinned;
    bool skip_encrypted = true;
    bool persist_lockouts = true;
    double hangtime_sec = 2.0;
    bool auto_ppm = false;
    bool relaxed_crc = false;
    Text extra_args;
    int gain_db = 30;
    int ppm = 0;
    int bandwidth_khz = 48;
    bool bias_tee = false;
    Text squelch = dsd_session::kDefaultSquelch;
    /** Damaged when one is stored that cannot be used; left out is no choice. */
    dsd_session::AppReceiver receiver;
    Text rr_username;
    Text rr_app_key;
    StoredTuner explore;
    Text explore_freq_mhz;
    StoredTuner search;
    /** The ranges of a Signal search as they are stored. What one may hold is the search's own rule. */
    Json search_ranges = {'[', ']'};
    bool record_calls = false;
    bool record_unknown_only = false;
    int recording_limit_mb = 1000;
    int analog_max_gap_ms = dsd_session::kDefaultMaxGapMs;
    int analog_preroll_ms = dsd_session::kDefaultPrerollMs;
};

StoredSettings read_settings(const Fields& fields);

/** @brief Whether @p fields have a storage limit of the recordings, one that read_settings() takes. */
bool has_recording_limit(const Fields& fields);

/* ---- Comparing and saving ---- */

/** Fields that are one to the user: a change of any of them is a change of the group. Bits, for FieldRule::with. */
enum FieldGroup : unsigned {
    kNoGroup = 0,
    kReceiverGroup = 1U << 0,
    kModeGroup = 1U << 1,
    kSiteGroup = 1U << 2,
    kKeysGroup = 1U << 3,
    kProfileGroup = 1U << 4,
    kTargetsGroup = 1U << 5,
    kExploreGroup = 1U << 6,
    kSearchGroup = 1U << 7,
    kLastStartedGroup = 1U << 8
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
 * what the reader makes of the whole record, unknown ones by their text, also inside a field that is an object and
 * inside a scan list's entries. The id is not compared, nor is what follows from another field. */
std::vector<Text> differing_fields(Store store, const Fields& a, const Fields& b);

/**
 * @brief Makes @p row, the record @p before with fields of @p draft in it, ready to be saved. For a new record @p before
 * is empty.
 *
 * Where the meaning of a field that @p draft leaves alone hangs on one it changes, the field gets the value it had or
 * now has, so that no old value comes back with a later change. The id stays. So does what the readers do not know
 * inside an object that @p draft replaces, but for the radio settings: a start refuses one that nobody knows, and new
 * ones end that. In a scan list's entries it stays with the first entry of the same id. A new app receiver keeps what
 * is stored for the other kinds of receiver, unless it is damaged itself.
 *
 * What an editor does before it saves is the caller's: to end the site when the tuning changes
 * (tuning_change_ends_site()), and to give a place that is imported again with ids alone the names and states it had.
 */
void settle(Store store, const Fields& before, const Fields& draft, Fields* row);

/**
 * @brief Whether the edit @p draft of the saved system @p opened makes it another one than the RadioReference site that
 * it is: another mode, file or key file does, and another frequency that the site does not have (`rrSiteFreqsHz`).
 *
 * A field that @p draft does not have is no change, nor is another spelling of the same frequency. A text that is no
 * frequency, in either, is another one.
 */
bool tuning_change_ends_site(const Fields& opened, const Fields& draft);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_STORED_RECORD_H */
