// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The saved systems, scan lists, decryption profiles and settings that the programs of one user share, in
 * `<config dir>/library`: loaded, changed one record at a time, and saved without losing what another program changed.
 *
 *     <config dir>/library/mark                      32 digits 0-9 and a-f and nothing else, new with each library
 *     <config dir>/library/saved_systems.json        and scan_lists.json, decryption_profiles.json, settings.json
 *     <config dir>/library/<store>.unreadable-1      a damaged store as it was before a save replaced it
 *
 * A program calls dsd_managed_share() (<dsd-neo/core/managed_share.h>) first: that says which folder it is, and without
 * it everything here is refused. This class makes neither the folder nor the mark.
 *
 * A change is made of three records: the one that was opened, the edit, and the one that is stored now. What only one
 * side changed is kept from both. What both changed is a clash: nothing is written, and the user edits again on the
 * present record. The mark in each record tells whether it is still the same library.
 *
 * A change waits for the lock between the programs for a quarter of a second, all its tries together, and never on the
 * thread that decodes. The lock is held while the stores are read again and one is renamed into place, not while the new
 * one is written.
 *
 * Nothing here throws but the constructor and pick_file(). With too little memory a change is Failed with nothing
 * written, and a store CannotRead: never empty. Records hold keys and passwords (stored_record.h); no message or log line
 * made here has a value in it, but for the name of an imported file that could not be removed.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_H
#define DSD_NEO_APP_CONTROL_LIBRARY_H

#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dsd_library {

enum class Status {
    Ok,
    /** Another program holds the lock, or saved again and again meanwhile: worth another try. */
    Busy,
    /** Saved::clashes says which fields another program changed as well. */
    Clash,
    /** The record is not there any more. */
    Deleted,
    /** The record comes from a library that has since been replaced by another one. */
    OtherLibrary,
    /** A session, of this program or another one, or a record uses what is to go, or it cannot be told whether one does.
        dsd_managed_refusal() says which program, or is empty when it is a record. */
    InUse,
    /** A file is gone, or is not the one that was picked: that of the fields in Saved::clashes, or the one to remove. */
    FileChanged,
    /** It names a decryption profile that is not there. */
    ProfileMissing,
    /** The decryption profile cannot be used as it is, or could not be any more and a record names it. */
    ProfileUnusable,
    /** The record and its decryption profile do not go together: Saved::message is what a start would say. */
    ProfileMismatch,
    /** There are kMostPins pins. */
    Full,
    /** The program did not call dsd_managed_share(). */
    NotShared,
    /** There is no library folder. */
    Absent,
    /** The library can be read, but not changed: no lock between programs, no slot (dsd_managed_has_slot()), or a folder
        that others can enter. The log says which. */
    ReadOnly,
    /** The library has no mark that can be read, or the store cannot be read now. Neither is ever taken for empty. */
    CannotRead,
    /** The system said that it is not saved, and nobody can tell whether that is so: load() again, and look. */
    MaybeSaved,
    /** Not saved, and the log says why. */
    Failed
};

/** A field that another program changed too. */
struct Clash {
    Text key;
    /** Whether the user may be shown the value (field_rule()); if not, it says only that it changed. */
    bool shown = false;
    /** The stored value now; empty unless it may be shown. */
    Text value;
};

/** What became of a change. Anything but Ok and MaybeSaved means that the record was not changed, but for a Failed
 * Library::remove_file(). What the settings remember of a scan's other lists may be gone all the same, when the scan lists
 * had ids that were missing or came twice. */
struct Saved {
    Status status = Status::Failed;
    /** The record that was added or changed. */
    Text uid;
    std::vector<Clash> clashes;
    dsd_session::Message message;
    /** The name in the library folder under which the damaged file that this replaced is kept; mostly empty. */
    std::string kept_as;
};

/** A file that a record is to name, as it was when it was picked. */
struct PickedFile {
    Text path;
    /** Zero-filled when nothing was there, or no regular file. */
    dsd_file_mark_t mark = {};
};

/** @brief What is at @p path now, which is taken as a function that opens a file for the user takes it. */
PickedFile pick_file(const Text& path);

/** What was read last. */
struct Loaded;

/** One for a program, used by one thread at a time. References and pointers to rows are good until the next call that
 * is not const. */
class Library {
  public:
    static constexpr unsigned kWaitMs = 250;

    /** @param wait_ms How long one call may wait for other programs. */
    explicit Library(unsigned wait_ms = kWaitMs);
    ~Library();
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;

    /**
     * @brief Reads all of it. Without a call to this the first change does it.
     *
     * Saved systems, scan lists and their entries that have no id, or one that came before, get one, and that is saved
     * at once if it can be: both programs have to see the same. Profiles without an id stay as they are.
     * @return Ok also when a single store is damaged or cannot be read (state()). On Busy the rows stay as they were;
     * on anything else there are none.
     */
    Status load();

    /** @brief Whether the files are others than those that were read or written last, by their size and time; with
     * @p read_again by their content, and yes for a store that could not be read. Then load(). */
    bool changed(bool read_again) const;

    /** @brief The mark of the library that was read last; empty for none. */
    const std::string& mark() const;

    /** @brief Whether rows() has all of @p store. Damaged: what could be read of it. */
    StoredRows::State state(Store store) const;

    /** @brief The records of @p store. Of the settings there is one, without fields when nothing is stored. */
    const std::vector<Row>& rows(Store store) const;

    /** @brief The record of @p store with the id @p uid, which is empty for the settings; null for none. */
    const Row* find(Store store, const Text& uid) const;

    /**
     * @brief Adds @p draft, made for the library of its mark, as the last record of @p store.
     *
     * It keeps its id if it has one: an add that is tried again then finds the first one and is a Clash of "uid". Without
     * one it gets a new one (Saved::uid). Not for the settings.
     *
     * The record has to go together with its decryption profile, and a profile with the records and scan entries that name
     * it. @p files has each file in `imports` or `library` that the record names, as it was picked: another one there by
     * now, or one that is not in @p files, is not saved. Files elsewhere are the user's own, and not looked at.
     */
    Saved add(Store store, const Row& draft, const std::vector<PickedFile>& files = {});

    /** Asked whenever a change is worked out, on the records it is worked out on, which are those that are stored when
     * it goes in: false, and it is a Clash without fields. It only reads. */
    using Check = std::function<bool(const Library& now)>;

    /**
     * @brief add() of all @p drafts with one save, in their order, or of none.
     *
     * Each is held to what add() asks of one, and Saved::uid is the one that was refused. They have one mark.
     * @param check What else has to be so, for a caller who looked at other records before; null for nothing.
     * @param uids Optional. Receives the ids they get, also when nothing is saved.
     */
    Saved add(Store store, const std::vector<Row>& drafts, const std::vector<PickedFile>& files, const Check& check,
              std::vector<Text>* uids);

    /**
     * @brief Changes the fields of @p draft in the stored record that @p opened is a copy of. A field that @p draft does
     * not have is not touched; the id is not one of them.
     *
     * Only what @p draft means otherwise than @p opened is a change. One that is stored already is Ok. Profiles and
     * @p files are as for add(), but only for what the change touches: a system's profile or mode, the scan entries that
     * are new or others and switched on, a profile's protocol and whether it can be used, and the files the record did not
     * name before.
     *
     * Who gives a profile a new `runtimeRef` adds the old one to its `pastRuntimeRefs`: sessions are known by it (remove()).
     */
    Saved save(Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files = {});

    /** @brief Removes the record @p opened. One that another program changed since is a Clash, but for when it was last
     * heard; one that is gone is Ok. Not for the settings, nor for a profile without an id. A
     * decryption profile only while no saved system, no scan entry that takes keys and no session uses it; the files made
     * for it (`library/decryption/<uid>`) are the caller's to remove then. */
    Saved remove(Store store, const Row& opened);

    /* What goes over more than one record, or says something new whatever is stored. Each is for the library that the
       record came @p from, told by its mark. */

    /** @brief Notes that the saved system or scan list @p uid was last heard at @p when, in seconds, unless a later time
     * is noted. */
    Saved heard(Store store, const std::string& from, const Text& uid, std::int64_t when);

    /** @brief Pins @p which last; one that is pinned is Ok, one whose record is gone Deleted. Which pin stands for a card,
     * and what becomes of it when a group of sites changes, is the window's to say: a pin is taken as it is here. */
    Saved pin(const std::string& from, const StoredPin& which);
    Saved unpin(const std::string& from, const StoredPin& which);

    /** @brief Notes what was started last, all three together. */
    Saved last_started(const std::string& from, const Text& kind, const Text& uid, const std::vector<Text>& companions);

    /**
     * @brief Names @p list, a talkgroup list that was exported from a session on the system @p started, in that system.
     *
     * Only while the system is tuned as it was, is the same site on the same receiver and names no list: otherwise a
     * Clash with the fields that are others, and the file stays what it is.
     */
    Saved attach_list(const Row& started, const PickedFile& list);

    /**
     * @brief Removes the imported file @p file with its sidecar, once nothing names it any more.
     *
     * Not while a session or a decryption profile uses it. Saved systems and scan lists let go of it first; a scan list
     * without its targets is a draft then. Stopped half way it is done by calling this again, with what is there then.
     * A file that is named in the extra options of a system or of all is not looked for.
     * @param describes_site Whether the file came with a site from RadioReference, which the systems that name it are no
     *                       longer without it. A file that is not their talkgroup list always did.
     */
    Saved remove_file(const PickedFile& file, bool describes_site);

  private:
    std::unique_ptr<Loaded> m_loaded;
    unsigned m_wait_ms;
};

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_H */
