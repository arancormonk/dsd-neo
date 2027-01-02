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
 * it everything here is refused. <dsd-neo/app_control/library_start.h> makes the folder and the mark, and
 * Library::replace_all() new ones in the place of those that are there; nothing else here does.
 *
 * A change is made of three records: the one that was opened, the edit, and the one that is stored now. What only one
 * side changed is kept from both. What both changed is a clash: nothing is written, and the user edits again on the
 * present record. The mark in each record tells whether it is still the same library.
 *
 * A change of records waits for the lock between the programs for a quarter of a second, all its tries together, and
 * never on the thread that decodes; one with a whole backup tries for about five seconds. The lock is held while the
 * stores are read again and what is new is renamed into place, not while that is written.
 *
 * Nothing here throws but the constructor, pick_file() and library_said(), for too little memory. With too little
 * memory a change of records is Failed with nothing written, and a store CannotRead: never empty. What is there after
 * Library::remove_files(), Library::add_all() and Library::replace_all(), their answers say, as far as anybody can
 * tell. Records hold keys and passwords (stored_record.h); no message or log line made here has a value in it, but for
 * the name of an imported file.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_H
#define DSD_NEO_APP_CONTROL_LIBRARY_H

#include <cstdint>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <set>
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
        dsd_managed_refusal() says which program, or is empty when it is a record. Of a save Saved::used_by and
        Saved::users say it. */
    InUse,
    /** Two decryption profiles have the id of the one that is to go, and nobody can tell which one is meant. */
    SameId,
    /** A file is gone, or is not the one that was picked: that of the fields in Saved::clashes, or one to remove. */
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
    /** The library can be read, but not changed: no lock between programs, no right to write there, no slot
        (dsd_managed_has_slot()), or a folder that others can enter. The log says which. */
    ReadOnly,
    /** The library has no mark that can be read, or the store cannot be read now. Neither is ever taken for empty. */
    CannotRead,
    /** Something of the lists was lost (damage()), so nobody can tell who uses what is to go. */
    Lost,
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

/** A scan list with an entry, switched on, for a saved system. Without the system it cannot start until that entry is
 * taken out or switched off. */
struct ListUser {
    Text uid;
    /** What the user calls it; it can be empty. */
    Text name;
};

/** What became of a change. Anything but Ok and MaybeSaved means that the record was not changed. */
struct Saved {
    Status status = Status::Failed;
    /** The record that was added or changed. */
    Text uid;
    std::vector<Clash> clashes;
    /** A closer reason than the status, which library_said() then says. */
    dsd_session::Message message;
    /** Clash: the record as it is stored now. To say the edit again on it, once the user wants that: the program works
     * out anew what follows from the edit, and saves with this row as the one that was opened. Without fields for a
     * Clash of a Check. */
    Row present;
    /** Clash: what of @c present the same save with it as @p seen would replace, though another program changed it. It can be
     * empty: then the two changes only go together badly, and nothing of the other one would be lost. */
    std::vector<Clash> replaced;
    /** InUse by a session: who, "in use by the terminal program" (dsd_managed_refusal()). */
    std::string used_by;
    /** InUse of a saved system: all scan lists that need it now, for the question to the user. */
    std::vector<ListUser> users;
    /** The name in the library folder under which the damaged file that this replaced is kept; mostly empty. */
    std::string kept_as;
    /** Of start_holds(): the store that @c uid is from. */
    Store store = Store::Systems;
};

/** One of the changes of Library::save_all(): the saved system as it was opened, and the fields that become others. */
struct RecordEdit {
    Row opened;
    Fields draft;
};

/** What became of Library::save_all(). */
struct SavedAll {
    /** Ok: all that could go in is in. MaybeSaved: nobody can tell whether that is so. Else none of them is in. */
    Status status = Status::Failed;
    /** Of Ok and MaybeSaved, for each edit in its order: Ok, or why it was left out, as save() would say it. */
    std::vector<Saved> each;
    /** Saved::kept_as */
    std::string kept_as;
};

/** A record that a start was made from, as it was read. */
struct UsedRecord {
    Store store = Store::Systems;
    Row row;
};

/** What the library says of the call recordings, for a pass that keeps their storage limit. */
struct RecordingProtection {
    /** The files that saved systems play, and those that an option typed for a system or for all opens as the input
     * (-i), as they are spelled there. They stay, whatever the limit is. A path that is not absolute once it is
     * expanded is one from the folder that a program is started in, which says nothing in another program: every
     * recording with its file name stays then, whatever the case of its letters. */
    std::vector<std::string> played;
    /** In bytes, 1,000,000 for each MB that the user chose, as the window counts; 0 is none. */
    std::int64_t limit = 0;
};

/** @brief The file name at the end of @p path so that names which one disk or another takes for the same are: without the
 * case of a letter, and with one sign for letters outside of ASCII, whose case and form nobody can tell here. */
std::string loose_name(const std::string& path);

/** @brief The loose_name() of each file in RecordingProtection::played that is not absolute once it is expanded. */
std::set<std::string> loose_names(const RecordingProtection& protection);

/** A file that a record is to name, as it was when it was picked. */
struct PickedFile {
    Text path;
    /** Zero-filled when nothing was there, or no regular file. */
    dsd_file_mark_t mark = {};
    /** That of its import record, `<path>.rr`; zero-filled when there was none. When nobody can tell, @c mark is
     * zero-filled too, and no save takes the file. */
    dsd_file_mark_t record = {};
    /** The field that it was picked for, "compiled" for one that a profile's compiled form names. Then it is looked at
     * also when the record names that path already, and no pick of the path without a field counts for that one. Empty:
     * for any other field, but only when the record does not name the path. Two picks for one field and path that are
     * not the same refuse it. A system's replay file (`filePath`) is no import, and is not looked at. */
    Text key;
};

/** @brief What is at @p path now, which is taken as a function that opens a file for the user takes it. */
PickedFile pick_file(const Text& path, const Text& key = Text());

/**
 * Somebody who names an import, or a file of the bundle that goes with it, and what they lose when it goes. The
 * question to the user is made of these, and Library::remove_files() is handed those that it said.
 *
 * A record names the files in its fields, and what a channel map or a target list of the imports that it names has in
 * it. Lists elsewhere are the user's own and are not looked at, nor are the extra options of a system or of all.
 */
struct FileUser {
    Store store = Store::Systems;
    /** The record. Empty for a profile without an id, and two profiles can have one. */
    Text uid;
    /** What the user calls it: the name of a system or a scan list, the label of a profile; empty when it has none. For
        the question alone: remove_files() does not compare it. */
    std::string name;
    /** Its field that names the file, or the list @c through. */
    Text key;
    /** The import, as dsd_app_import_entry::path has it. Empty when nobody can tell which file is named: any, then. */
    std::string file;
    /** The channel map or target list that has the file in it; empty when it is the field that names it. */
    std::string through;
    /** The system also loses the site from RadioReference and the place that came with the file. */
    bool ends_site = false;
    /** Whether the record can let go of the file. A decryption profile cannot, nor who names it @c through a list, nor
        anybody when the import cannot be read or when nobody can tell which file is named. */
    bool can_let_go = false;
};

/** What became of Library::remove_files(). */
struct Removed {
    /** Ok: all of them are gone, but for what @c files names. Busy, FileChanged, InUse, OtherLibrary, CannotRead,
        ReadOnly, NotShared: nothing was changed. */
    Status status = Status::Failed;
    /** The library that was asked, for remove_files(). */
    std::string mark;
    /** InUse: all who name one of the files, also those who may lose it, to ask again. None when a session uses one
        (dsd_managed_refusal()), which is asked only once all who name one have agreed. Failed, MaybeSaved: those who
        name one now, as the stores were read again after it. When they could not be, all who named one before: then
        load() has to come before anybody is asked again. */
    std::vector<FileUser> users;
    /** Ok: those of which something is still there, as a record can be that could not be removed after its file: one that
        nobody understands is still listed then, and can be removed again. That is looked for once the lock is given
        back: a new import that takes the name in that moment is taken for it, and with too little memory it is not
        said. FileChanged: the imports that are not as they were picked. InUse: one that a session uses. Failed,
        MaybeSaved: those of which something is still there or that somebody still names; all, when the stores could not
        be read. To remove these again, as they are then, finishes it. None when there was no memory to begin with. */
    std::vector<std::string> files;
    /** Failed, MaybeSaved: somebody has let go of a file already, or may have, when the stores could not be read. */
    bool let_go = false;
    /** Failed: what is not certain to be as it was, and the folder with what was there (dsd_app_import_commit()). */
    dsd_app_import_left left = {};
};

/** What was read last. */
struct Loaded;

/* A backup and what adding it comes to: <dsd-neo/app_control/library_backup.h>. */
struct Backup;
struct AddPlan;
struct AddedAll;
struct ReplacePlan;
struct ReplacedAll;

/* Who owns something: <dsd-neo/app_control/library_owners.h>. */
enum class Owners;
enum class OwnerUse;
struct Pairing;
struct Damage;
class OwnersLock;

/* What is said once: <dsd-neo/app_control/library_notices.h>. */
enum class Program;
struct Owed;
struct LeftOut;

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

    /** @brief What the last reading came to, by load() or by a change: Ok, or why the rows are not those of now. On Busy
     * they are those of the reading before: they can be shown, and nothing is decided by them. */
    Status reading() const;

    /** @brief Whether the library could be changed when it was read: Ok, ReadOnly, or reading() when that is not Ok. Each
     * change finds out anew. */
    Status may_change() const;

    /** @brief Another number each time the rows became others, by a reading or by a change. */
    std::uint64_t revision() const;

    /** @brief The mark of the library that was read last; empty for none. */
    const std::string& mark() const;

    /** @brief Whether rows() has all of @p store. Damaged: what could be read of it. */
    StoredRows::State state(Store store) const;

    /** @brief The records of @p store. Of the settings there is one, without fields when nothing is stored. After a change
     * that is MaybeSaved they are as they were stored when its write began, until load(). */
    const std::vector<Row>& rows(Store store) const;

    /** @brief The record of @p store with the id @p uid, which is empty for the settings; null for none. */
    const Row* find(Store store, const Text& uid) const;

    /**
     * @brief Adds @p draft, made for the library of its mark, as the last record of @p store.
     *
     * It keeps its id if it has one: an add that nobody can tell the end of is said again with the same draft then, and
     * is Ok when the first one is in. Another record with that id is a Clash of "uid". Without one it gets a new one
     * (Saved::uid), and so does an entry of a scan list, which is another one each time then: to say that again is a
     * Clash, as it is of two lists that had an entry id in common. Two of one id in @p drafts are a Clash too, without
     * Saved::present. Not for the settings.
     *
     * The record has to go together with its decryption profile, and a profile with the records and scan entries that name
     * it. @p files has each file in `imports` or `library` that the record names, as it was picked: another one there by
     * now, or one that is not in @p files, is not saved. Files elsewhere are the user's own, and not looked at.
     */
    Saved add(Store store, const Row& draft, const std::vector<PickedFile>& files = {});

    /** Asked whenever a change is worked out, on the records it is worked out on, which are those that are stored when
     * it goes in: false, and it is a Clash without fields. It only reads, and must not throw. */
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
     *
     * @param check What else has to be so in the library that the change goes into, as that a profile is there; null
     *              for nothing.
     * @param insists Every field of @p draft is to be stored as it says, also one that @p opened has the same: another
     *                value there by now is a Clash, and not left alone.
     * @param seen For the save that came to a Clash once more, over what another program made of the record: the Saved::present
     * of it. What @p draft changes is taken, and all else of theirs stays; how a saved system is received goes as a whole,
     * and so does where a scan list goes. It is a Clash again when the record is not that one any more, but for when it was
     * last heard.
     */
    Saved save(Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files = {},
               const Check& check = nullptr, bool insists = false, const Row* seen = nullptr);

    /**
     * @brief save() of all @p edits with one save. For saved systems alone: for any other @p store it is Failed.
     *
     * One that save() would refuse is left out and told (SavedAll::each), and the others go in. For what is asked for
     * again the next time, as names from RadioReference are. A record is in @p edits once. An edit cannot name a file
     * in `imports` or `library` that its record did not name before: that is FileChanged. One that lies elsewhere is
     * the user's own.
     */
    SavedAll save_all(Store store, const std::vector<RecordEdit>& edits, const Check& check = nullptr);

    /**
     * @brief Removes the record @p opened. One that another program changed since is a Clash, but for when it was last
     * heard; one that is gone is Ok. Not for the settings, nor for a profile without an id.
     *
     * A saved system that scan lists need is InUse, with those lists (Saved::users), unless each of them is in @p
     * agreed: the ids of the lists that the user was told. Their entries stay. What could not be read of a damaged
     * store is not told; while the scan lists cannot be read at all it is CannotRead.
     *
     * A decryption profile goes only while no saved system, no scan entry that takes keys and no session uses it, and
     * not when another one has its id (SameId). The files that were made for it stay until remove_made_files().
     */
    Saved remove(Store store, const Row& opened, const std::vector<Text>& agreed = {});

    /**
     * @brief Removes the key files that were made for the decryption profile @p removed, once remove() took it out, or for
     * a save of it that did not go in: those in `library/decryption/<uid>` that it names.
     *
     * Only one whose name is as they are made, and that name no record mentions by now, in a field or through a channel
     * map or target list. What the user attached has another name. All stay while nobody can tell what every record
     * mentions, and while something of the lists is lost.
     * @return Ok, InUse when a session uses one, which stays, or why they stayed, which is in the log.
     */
    Saved remove_made_files(const Row& removed);

    /**
     * @brief Removes every key file in the folders of `library/decryption` that no record mentions, as said for
     * remove_made_files(), and that is more than an hour old: until then somebody can be about to save its profile. They are of
     * earlier saves, and of a program that ended before it saved a profile or could not remove them with it.
     *
     * @return Ok when all was looked at, InUse when a session uses one, or why not all was done. The log has that once in
     * a run.
     */
    Saved remove_left_key_files();

    /**
     * @brief Whether a start may go on: each of @p used is in the library as it was used, and it is the same library.
     *
     * To be asked once dsd_managed_session_begin() said that every file counts as used by the session, right before the
     * decoder takes over. It reads the library again; a store that is not whole is CannotRead. When a record was last
     * heard is not compared, nor what the settings say of the start screen and of RadioReference. Any other change is a
     * Clash, one that is gone Deleted.
     */
    Saved start_holds(const std::vector<UsedRecord>& used);

    /**
     * @brief What a pass that keeps the storage limit of the call recordings has to know, as it is now.
     *
     * To be asked when the pass begins, and again when owners_hold() says no, which is asked before each removal with
     * the revision() of this answer.
     * @param data Whose the data folder with the recordings is.
     * @return False when owners() is not Certain now: then nothing may be removed.
     */
    bool recording_protection(const Pairing& data, RecordingProtection* out);

    /* Who owns something (<dsd-neo/app_control/library_owners.h>). */

    /** @brief Whether all who can own something are in the lists that were read last. */
    Owners owners(const Pairing& data, OwnerUse use) const;

    /**
     * @brief Whether owners() is still Certain for the rows of @p seen, a revision(), and stays so until @p lock is
     * released: no program saves meanwhile, or comes to the data folder with other lists. For one removal of what lies
     * outside of the library. It does not wait: no also when another program has one of the locks right now.
     */
    bool owners_hold(const Pairing& data, OwnerUse use, std::uint64_t seen, OwnersLock* lock) const;

    /** @brief What was lost of the lists, as they were read last. */
    Damage damage() const;

    /** @brief Whether @p store was read just now and is whole, and nothing of the lists was lost (damage()): what is
     * not in it somebody removed, or it was never there. For what a program saves or forgets without being asked. */
    bool is_complete(Store store) const;

    /**
     * @brief Goes on with what is here: what was lost is not waited for any more, and owners() can be Certain again.
     *
     * A store that is damaged is kept beside the new one, and what could be read of it is saved. When the settings are
     * among it no limit of the recordings is set then, and none goes until the user sets one.
     * @param shown What the user was told (damage()). When it is something else by then, nothing is changed: a Clash.
     */
    Saved accept(const Damage& shown);

    /* What is said once (<dsd-neo/app_control/library_notices.h>). */

    /** @brief What @p program has not told the user yet, in the order in which it is said. @p has_variable: whether
     * DSD_NEO_CONFIG is set. @p besides: what was told and is on the screen still, which is given as well as long as it
     * is so. */
    std::vector<Owed> owed(Program program, const Pairing& data, bool has_variable,
                           const std::vector<Owed>& besides = {}) const;

    /** @brief Notes that the user has seen @p notices, some of owed(), in @p program. */
    Saved told(Program program, const std::vector<Owed>& notices);

    /** @brief What stayed out of the library when it was made. */
    LeftOut left_out() const;

    /* What goes over more than one record, or says something new whatever is stored. Each is for the library that the
       record came @p from, told by its mark. */

    /** @brief Notes that the saved system or scan list @p uid was last heard at @p when, in seconds, unless a later time
     * is noted. */
    Saved heard(Store store, const std::string& from, const Text& uid, std::int64_t when);

    /** @brief Pins @p which last; one that is pinned is Ok, one whose record is gone Deleted. Which pin stands for a card,
     * and what becomes of it when a group of sites changes, is the window's to say: a pin is taken as it is here. */
    Saved pin(const std::string& from, const StoredPin& which);
    Saved unpin(const std::string& from, const StoredPin& which);

    /** @brief Notes what was started last, all three together. @param check As for save(). */
    Saved last_started(const std::string& from, const Text& kind, const Text& uid, const std::vector<Text>& companions,
                       const Check& check = nullptr);

    /**
     * @brief Names @p list, a talkgroup list that was exported from a session on the system @p started, in that system.
     *
     * Only while the system is tuned as it was, is the same site on the same receiver and names no list: otherwise a
     * Clash with the fields that are others, and the file stays what it is.
     */
    Saved attach_list(const Row& started, const PickedFile& list);

    /* A backup (<dsd-neo/app_control/library_backup.h>). Not for the thread that decodes. Each waits for other programs
       for about five seconds: one that is just starting counts as using every file. */

    /** @brief What adding @p backup comes to, for the question before add_all(). Nothing is changed. */
    AddPlan plan_add(const Backup& backup);

    /**
     * @brief Adds what of @p backup is not here, if that is still what @p agreed says, of the library it says that of.
     *
     * Its files first, then its profiles, systems and scan lists, with one hold of the lock: no other program sees a
     * record without what it names. The profiles come without what the decoder takes, so no record is held to them: the
     * window makes that when it loads the library.
     */
    AddedAll add_all(const Backup& backup, const AddPlan& agreed);

    /** @brief What goes when @p backup takes the place of everything, for the question before replace_all(). Nothing is
     * changed. */
    ReplacePlan plan_replace(const Backup& backup);

    /**
     * @brief Puts the records and the shared settings of @p backup in the place of all that are here, if that is still
     * what @p shown says, and while no session of any program uses a managed file or a decryption profile.
     *
     * It is another library then, with a mark of its own: what another program is about to save for the old one is told
     * OtherLibrary. All imports stay. What the backup brings of them comes in, unless an equal one is here, which is
     * used. After Ok the new library is what this one has, or it has none when that could not be read right then:
     * load(). After anything but Ok and MaybeSaved nothing of the old one was written.
     */
    ReplacedAll replace_all(const Backup& backup, const ReplacePlan& shown);

    /* Imports (<dsd-neo/app_control/import_list.h>). Not for the thread that decodes. Where the list of all is needed
       it is read with a wait of its own (dsd_app_import_list_read()). */

    /** @brief Who names @p files, for the question before remove_files(): Removed::users. Nothing is changed. */
    Removed users_of(const std::vector<dsd_app_import_entry>& files);

    /**
     * @brief Removes the imports @p files with their records and bundles, all or none, if all is as the user was told.
     *
     * Each has to be as @p files has it, from dsd_app_import_list_read() or dsd_app_import_read(). No session uses one,
     * and nobody names one but those in @p may_lose, in the same way. One that is not there at all any more is only let
     * go of; a file without a record is the user's own and refused.
     *
     * A bundle goes with its import, unless another record has it too, picked or not, which only a hand can make, or
     * may have it, as one that nobody understands: it stays then, and the import goes alone. Who names a file in a
     * bundle that goes names the import.
     *
     * Saved systems let go of the files first, then scan lists, and one without its target list is a draft then. A
     * system is no longer the site that a file from RadioReference came with, which the import's record says, or any
     * file that is not its talkgroup list. Then all files go in one change. Stopped half way, or failed, no record
     * names a file that is gone, and doing it again with what is there then finishes it.
     *
     * All of this holds against every program that takes the lock. What a hand does to links, folders, records or files
     * in the moments of a removal is not excluded: a link that is turned, a second hard link of a record, a link to a
     * folder inside a bundle, two records that name one bundle in two spellings.
     *
     * @param from The mark of the library that was asked (Removed::mark), or mark() of a caller who asks nobody. When
     *             it is another one by now the answer is OtherLibrary, and nothing is changed.
     * @param may_lose What the user agreed to (users_of()). Who is in it and names none of the files does no harm.
     */
    Removed remove_files(const std::string& from, const std::vector<dsd_app_import_entry>& files,
                         const std::vector<FileUser>& may_lose);

    /**
     * @brief Takes away the records of imports whose file is gone. To be called once after a program has started.
     *
     * One that somebody names stays, for it says whose file that was: let go of it with remove_files(). So does one
     * whose bundle is still there, since a file in that can be named, one that a session uses, and what is more than
     * 256. Not seen are a name that is saved after it was asked who names them, and one that a disk takes for the same
     * although it differs in the case of a letter outside of A to Z.
     * @return Ok also when there was none, or some had to stay. Else nothing went: Absent or CannotRead when nobody can
     *         tell who names them, and InUse when somebody names a file and nobody can tell which.
     */
    Status remove_left_records();

    /** @brief Hands every file that a saved system, a scan list or a profile names in a field to
     * dsd_app_import_names_add(), before a new import gets a name. Those of the records as they were loaded last.
     * @return CannotRead when a store is not whole: only what could be read of it is handed over. Failed: no memory. */
    Status add_names(dsd_app_import_names* names) const;

  private:
    std::unique_ptr<Loaded> m_loaded;
    unsigned m_wait_ms;
};

/**
 * @brief The sentence for the user about what became of a change; none for Ok.
 *
 * It is true whichever program changed something, and holds no value of a record but the names of a saved system and of
 * a scan list. A Clash is said without its fields, for which a frontend has its own words (Saved::clashes).
 * @param name What the user calls the saved system that was to be removed (Saved::users).
 */
dsd_session::Message library_said(const Saved& saved, const Text& name = Text());

/**
 * @brief What @p replaced of a record of @p store (Saved::replaced) is called in a sentence, each once: "frequency (now
 * 851.5)", "mode", "keys". With the value only where the user may see it and typed it: the name, the frequency and the
 * host.
 */
std::vector<std::string> clash_words(Store store, std::vector<Clash> replaced);

/** @brief What a sentence calls the field @p key of a record of @p store, or what it is a part of: "frequency", "keys". */
const char* field_word(Store store, const Text& key);

/** @brief library_said() for a start, which saves nothing: what start_holds() came to. */
dsd_session::Message library_start_said(const Saved& saved);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_H */
