// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the programs say once about the shared library (dsd-neo/app_control/library_notices.h): the part of
 * APP_CONTROL_LIBRARY_* (test_app_control_library.cpp) on that.
 */

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_left.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <memory>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_made.h"
#include "stored_record_checks.h"
#include "text_rules.h"

/* dsd_user_data_dir() for library_left.cpp (tests/CMakeLists.txt). */
extern "C" int test_user_data_dir(char* out, std::size_t out_size);

namespace library_checks {

const char* g_user_data_dir = nullptr;

namespace {

using dsd_library::Damage;
using dsd_library::Made;
using dsd_library::Owed;
using dsd_library::Pairing;
using dsd_library::Program;
using dsd_library::StaysFile;

Pairing
ours() {
    Pairing out;
    out.is = Pairing::Is::Ours;
    return out;
}

std::string
sentence(const dsd_session::Message& message) {
    return narrow(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

/* The sentences of @p owed, a line each. */
std::string
lines(const std::vector<Owed>& owed) {
    std::string out;
    for (const Owed& one : owed) {
        out += sentence(one.said) + "\n";
    }
    return out;
}

/* What @p program says of a library that was made as @p made says. */
std::string
said(const Made& made, Program program, const Pairing& data = ours()) {
    Fields settings;
    dsd_library::note_made(made, &settings);
    put_text(store_file(Store::Settings), object(settings));
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    return lines(library.owed(program, data, false));
}

Made
made_by(Program by, int of_terminal, int of_window) {
    Made out;
    out.by = by;
    out.of_terminal = of_terminal;
    out.of_window = of_window;
    return out;
}

} // namespace

std::string
settings_of_user(const Fields& settings, Made* made) {
    Fields out = settings;
    CHECK(dsd_library::read_made(settings, made));
    for (const char16_t* const key : {u"made/by", u"made/brought", u"made/left"}) {
        out.erase(key);
    }
    return object(out);
}

/* What each program says of how the library was made: for one and for several, and nothing when nothing came. */
int
notices_of_making() {
    const Program terminal = Program::Terminal;
    const Program window = Program::Window;
    make_library();
    share();
    Library untold(kPatientMs);
    CHECK(untold.load() == Status::Ok && untold.owed(window, ours(), false).empty());
    for (const Program by : {terminal, window}) {
        CHECK(said(made_by(by, 0, 0), terminal).empty() && said(made_by(by, 0, 0), window).empty());
    }
    CHECK(said(made_by(terminal, 1, 0), terminal) == "1 saved system was made of your import.\n");
    CHECK(said(made_by(terminal, 3, 0), terminal) == "3 saved systems were made of your imports.\n");
    CHECK(said(made_by(terminal, 3, 0), window) == "Both programs use the same lists and settings now.\n");
    CHECK(said(made_by(window, 1, 4), window)
          == "1 saved system came from the terminal.\nBoth programs use the same lists and settings now.\n");
    CHECK(said(made_by(window, 2, 4), window).find("2 saved systems came from the terminal.\n") == 0);
    CHECK(said(made_by(window, 0, 4), window).empty());
    CHECK(said(made_by(window, 0, 4), terminal) == "Both programs use the same lists and settings now.\n");
    CHECK(said(made_by(window, 2, 0), terminal).empty());
    /* Nobody says that both use the same while others use the folder too. */
    Pairing several;
    several.is = Pairing::Is::Several;
    several.others = {"/else/dsd-neo"};
    const std::string here = dsd_managed_config_dir(); /* the same, as the program calls it */
    CHECK(said(made_by(window, 0, 4), terminal, several).find("Both programs") == std::string::npos);
    CHECK(said(made_by(window, 0, 4), window, several)
          == "These are the lists in " + here + ". Those in /else/dsd-neo were left as they are.\n");
    several.others.emplace_back("/third");
    CHECK(said(made_by(window, 0, 4), window, several)
          == "These are the lists in " + here + ". Those in /else/dsd-neo, /third were left as they are.\n");
    Pairing old;
    old.is = Pairing::Is::NotBrought;
    CHECK(said(made_by(terminal, 3, 0), window, old)
          == "These are the lists in " + here + ". Older ones of the window were left as they are.\n");

    Made made = made_by(terminal, 0, 0);
    made.left.imports = {{"Metro", StaysFile::ReceiverNumber}};
    CHECK(said(made, terminal)
          == "1 import could not become a saved system: config.ini names the receiver by its number.\n");
    made.left.imports.push_back({"County", StaysFile::ReceiverNumber});
    CHECK(said(made, window)
          == "2 imports could not become saved systems: config.ini names the receiver by its number.\n");
    made.left.imports.push_back({"Town", StaysFile::NoRecipe});
    CHECK(said(made, window) == "3 imports could not become saved systems.\n");
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const dsd_library::LeftOut left = library.left_out();
    CHECK(left.imports.size() == 3 && left.imports[2].name == "Town" && left.imports[2].why == StaysFile::NoRecipe);
    /* A reason that is an import's own is not said of several. */
    made.left.imports = {{"Town", StaysFile::NoRecipe}, {"Port", StaysFile::NoRecipe}};
    CHECK(said(made, window) == "2 imports could not become saved systems.\n");
    /* Files are another thing than imports: both are said, and one does not stand for the other. */
    made.left.window_files = {"/w/a.csv"};
    CHECK(said(made, window) == "2 imports could not become saved systems.\n1 imported file was left where it was.\n");
    CHECK(library.load() == Status::Ok);
    CHECK(library.told(window, {library.owed(window, ours(), false).front()}).status == Status::Ok);
    CHECK(lines(library.owed(window, ours(), false)) == "1 imported file was left where it was.\n");
    made.left.imports.clear();
    made.left.window_files.emplace_back("/w/b.csv");
    CHECK(said(made, window) == "2 imported files were left where they were.\n");
    CHECK(library.load() == Status::Ok && library.left_out().window_files == made.left.window_files);
    for (std::size_t i = 0; i < dsd_library::kStaysFileReasons; ++i) {
        CHECK(dsd_library::left_out_reason(static_cast<StaysFile>(i))[0] != '\0');
    }
    return 0;
}

/* Each is said until the user has seen it, in each program for itself, and is nobody's setting. */
int
notices_told() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    Fields settings = fields(R"({"tuner/ppm":3})");
    dsd_library::note_made(made_by(Program::Window, 2, 4), &settings);
    put_text(store_file(Store::Settings), object(settings));
    CHECK(library.load() == Status::Ok);
    const std::vector<dsd_library::UsedRecord> used = {{Store::Settings, library.rows(Store::Settings)[0]}};
    std::vector<Owed> owed = library.owed(Program::Window, ours(), true);
    CHECK(owed.size() == 3
          && sentence(owed[2].said)
                 == "Saved systems use the settings shown here now. Check recording and upload before listening.");
    CHECK(library.told(Program::Window, {owed[0], owed[2]}).status == Status::Ok);
    CHECK(library.told(Program::Window, {owed[0]}).status == Status::Ok);
    CHECK(lines(library.owed(Program::Window, ours(), true)) == "Both programs use the same lists and settings now.\n");
    CHECK(library.owed(Program::Terminal, ours(), true).size() == 1);
    CHECK(library.told(Program::Terminal, library.owed(Program::Terminal, ours(), true)).status == Status::Ok);
    CHECK(library.owed(Program::Terminal, ours(), true).empty());
    CHECK(library.owed(Program::Window, ours(), true).size() == 1); /* whom the other one has not told */
    /* What is on the screen still comes along, as long as it is so and is of this library. */
    CHECK(library.told(Program::Window, {owed[1]}).status == Status::Ok);
    CHECK(library.owed(Program::Window, ours(), true).empty());
    CHECK(library.owed(Program::Window, ours(), true, owed).size() == 3);
    Pairing with_others = ours();
    with_others.is = Pairing::Is::Several;
    with_others.others = {"/b"};
    CHECK(lines(library.owed(Program::Window, with_others, false, {owed[1]})).find("Both programs")
          == std::string::npos);
    std::vector<Owed> elsewhere = owed;
    for (Owed& one : elsewhere) {
        one.mark = "another library";
    }
    CHECK(library.owed(Program::Window, ours(), true, elsewhere).empty());
    /* A start that began before is none with other settings. */
    CHECK(library.start_holds(used).status == Status::Ok);

    /* A loss is told once, once more when somebody has saved over it, and the next one in any case. */
    const auto lost = [&library]() {
        CHECK(library.load() == Status::Ok);
        return library.owed(Program::Terminal, ours(), false);
    };
    const auto tell = [&](const std::string& sentence) {
        owed = lost();
        CHECK(lines(owed) == sentence);
        CHECK(library.told(Program::Terminal, owed).status == Status::Ok && lost().empty());
    };
    const std::string damaged = "Some of your scan lists could not be read. The file is kept.\n";
    const std::string gone = "Your saved systems could not be found. You can restore a backup.\n";
    const std::string unknown = "It cannot be told any more what your lists lost before.\n";
    for (int i = 0; i < 2; ++i) {
        put_text(store_file(Store::ScanLists), "[7]");
        tell(damaged);
        put_text(store_file(Store::ScanLists), "[8]");
        tell(damaged);
        CHECK(peer.add(Store::ScanLists, "a", "{}") == Status::Ok);
        tell(damaged);
        CHECK(library.accept(library.damage()).status == Status::Ok && lost().empty());
        CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
        tell(gone);
        CHECK(library.accept(library.damage()).status == Status::Ok && lost().empty());
        put_text(loss_note_file(), "");
        tell(unknown);
        CHECK(library.accept(library.damage()).status == Status::Ok && lost().empty());
    }
    /* Settings that are gone are not written for it, and nothing is known of the making any more. */
    CHECK(dsd_remove_file(store_file(Store::Settings).c_str()) == 0);
    owed = lost();
    CHECK(lines(owed) == "Your settings could not be found. You can restore a backup.\n");
    CHECK(library.told(Program::Terminal, owed).status == Status::Ok && !is_there(store_file(Store::Settings)));
    CHECK(lost().size() == 1);
    return 0;
}

/* Each loss is told by itself, whatever is saved in which order, and what needs no settings is told without them. */
int
notices_of_losses() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto owed = [&library]() {
        CHECK(library.load() == Status::Ok);
        return library.owed(Program::Terminal, ours(), false);
    };
    CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
    CHECK(dsd_remove_file(store_file(Store::ScanLists).c_str()) == 0);
    CHECK(owed().size() == 1 && owed()[0].incidents.size() == 2);
    CHECK(library.told(Program::Terminal, owed()).status == Status::Ok && owed().empty());
    /* What was there when it was told is told by itself: one more takes nothing with it. */
    CHECK(peer.add(Store::ScanLists, "a", "{}") == Status::Ok);
    CHECK(peer.add(Store::Systems, kSystem, "{}") == Status::Ok && owed().front().incidents.size() == 2);
    CHECK(library.told(Program::Terminal, owed()).status == Status::Ok && owed().empty());
    CHECK(dsd_remove_file(store_file(Store::Profiles).c_str()) == 0);
    CHECK(lines(owed()) == "Your decryption profiles could not be found. You can restore a backup.\n");
    /* What is said of a library is noted in no other one. */
    const std::vector<Owed> of_this = owed();
    const std::string before = text_at(store_file(Store::Settings));
    put_text(at("library/mark"), kOtherMark);
    CHECK(library.told(Program::Terminal, of_this).status == Status::Ok);
    CHECK(text_at(store_file(Store::Settings)) == before && owed().size() == 1);
    /* Settings that cannot be read hide nothing, and nothing counts as told. */
    put_text(store_file(Store::Settings), std::string(std::size_t{17} << 20, ' '));
    Pairing several = ours();
    several.is = Pairing::Is::Several;
    several.others = {"/else/dsd-neo"};
    CHECK(library.load() == Status::Ok && library.owed(Program::Window, several, true).size() == 3);
    CHECK(library.told(Program::Window, library.owed(Program::Window, several, true)).status == Status::CannotRead);
    CHECK(library.told(Program::Terminal, of_this).status == Status::Ok); /* they are of no library that is here */
    put_text(store_file(Store::Settings), "{}");
    /* Each data folder, and each set of others in it, is told by itself. */
    Pairing old = ours();
    old.is = Pairing::Is::NotBrought;
    const auto elsewhere = [&library](const Pairing& data) {
        CHECK(library.load() == Status::Ok);
        std::vector<Owed> out;
        for (const Owed& one : library.owed(Program::Window, data, false)) {
            if (one.what == dsd_library::Notice::Elsewhere) {
                out.push_back(one);
            }
        }
        CHECK(library.told(Program::Window, out).status == Status::Ok);
        return out.size();
    };
    /* It is known by what it is as well: another one can come to its path. */
    const std::string folder = in_temporary("data");
    old.data_dir = folder;
    CHECK(dsd_mkdir(folder.c_str(), 0700) == 0 && dsd_path_object(folder.c_str(), &old.object) == 0);
    CHECK(elsewhere(old) == 1);
    CHECK(elsewhere(old) == 0);
    CHECK(dsd_move_to_free(folder.c_str(), (folder + "-away").c_str(), DSD_PATH_TYPE_DIR) == 0);
    CHECK(dsd_mkdir(folder.c_str(), 0700) == 0 && dsd_path_object(folder.c_str(), &old.object) == 0);
    CHECK(elsewhere(old) == 1);
    for (Pairing* const data : {&old, &several}) {
        data->data_dir = "/one";
        CHECK(elsewhere(*data) == 1);
        CHECK(elsewhere(*data) == 0);
        data->data_dir = "/two";
        CHECK(elsewhere(*data) == 1);
        CHECK(elsewhere(*data) == 0);
    }
    several.others = {"/else/dsd-neo", "/third"};
    CHECK(elsewhere(several) == 1);
    several.others = {"/third", "/else/dsd-neo"};
    CHECK(elsewhere(several) == 0);
    return 0;
}

/* Every sentence has room in the terminal's line, whatever is in it. */
int
notices_fit() {
    const Program terminal = Program::Terminal;
    make_library();
    share();
    Library library(kPatientMs);
    const auto check = [&library](const Pairing& data) {
        CHECK(library.load() == Status::Ok);
        const std::vector<Owed> owed = library.owed(Program::Terminal, data, false);
        std::string all;
        for (const Owed& one : owed) { /* in bytes, as the terminal gets it */
            const std::string text =
                dsd_session::c_text(dsd_session::message_text(dsd_session::message_source(one.said.id), one.said.args));
            CHECK(!text.empty() && text.size() <= 110 && text.find('%') == std::string::npos);
            all += text + "\n";
        }
        CHECK(!all.empty());
        return all;
    };
    for (std::size_t why = 0; why < dsd_library::kStaysFileReasons; ++why) {
        for (const std::size_t count : {1, 2, 12345}) {
            Made made = made_by(terminal, 99999, 0);
            made.left.imports.assign(count, {"x", static_cast<StaysFile>(why)});
            made.left.window_files.assign(count, "x");
            Fields settings;
            dsd_library::note_made(made, &settings);
            put_text(store_file(Store::Settings), object(settings));
            (void)check(ours());
        }
    }
    put_text(store_file(Store::Settings), "{}");
    for (int shift = 0; shift < 3; ++shift) {
        Pairing data = ours();
        data.is = Pairing::Is::Several;
        data.others = {"/" + std::string(static_cast<std::size_t>(shift), 'a')};
        for (int i = 0; i < 100; ++i) {
            data.others[0] += "\xC3\xBC";
        }
        data.others[0] += std::string(static_cast<std::size_t>(shift), 'b');
        std::string text = check(data);
        CHECK(text.find("...") != std::string::npos);
        for (std::size_t at = text.find("\xC3\xBC"); at != std::string::npos; at = text.find("\xC3\xBC")) {
            text.erase(at, 2);
        }
        CHECK(std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80U; }));
        data.others[0] = "/\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF" + std::string(100, 'x'); /* each is shown as three */
        (void)check(data);
        data.is = Pairing::Is::NotBrought;
        (void)check(data);
    }
    for (const char* const store : {"systems", "scanLists", "profiles", "settings"}) {
        for (const char* const why :
             {"damaged", "gone", "beganEmpty", "oldStore", "keptBefore", "settingsMended", "otherId"}) {
            put_text(loss_note_file(), std::string(R"({"id":"1","lost":[{"id":"2","store":")") + store + R"(","why":")"
                                           + why + R"("}]})");
            (void)check(ours());
        }
    }
    /* The window's list of imported files has no store here, and is called what it is. */
    for (const char* const why :
         {R"(","store":"systems","why":"oldStore"}]})", R"(.unreadable-1","store":"systems","why":"keptBefore"}]})"}) {
        put_text(loss_note_file(), std::string(R"({"id":"1","lost":[{"id":"2","kept":"imported_files.json)") + why);
        CHECK(check(ours()) == "Your list of imported files could not be read. The file is kept.\n");
        CHECK(dsd_library::lost_name(library.damage().all.front()) == std::string("list of imported files"));
    }
    put_text(loss_note_file(), "");
    CHECK(check(ours()) == "It cannot be told any more what your lists lost before.\n");
    return 0;
}

/* Going on: what the user was shown, in one order, and what came of it. */
int
notices_go_on() {
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    make_library();
    share();
    Library library(kPatientMs);
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0);
    CHECK(dsd_library::pair_folder(data, config).is == Pairing::Is::Ours);
    const Pairing alone = dsd_library::pair_folder(data, config);
    CHECK(dsd_library::pair_folder(data, other).is == Pairing::Is::Several);
    const Pairing several = dsd_library::pair_folder(data, config);
    CHECK(library.load() == Status::Ok && library.damage().empty());
    const Damage nothing = library.damage();
    /* The folder is for the lists that were shown, also when nothing was lost of them. */
    CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
    dsd_library::WentOn went = dsd_library::go_on(&library, nothing, several);
    CHECK(!went.done && went.data.is == Pairing::Is::Several);
    CHECK(sentence(went.said) != "" && dsd_library::pair_folder(data, config).is == Pairing::Is::Several);
    /* Nobody was told of the others: the losses are settled, and the folder is another question. */
    const std::string again = "Your lists are settled. Press it again for the recordings' folder.";
    went = dsd_library::go_on(&library, library.damage(), alone);
    CHECK(!went.done && sentence(went.said) == again && went.data.is == Pairing::Is::Several);
    CHECK(library.load() == Status::Ok && library.damage().empty());
    /* Nor of a third one. */
    const std::string third = in_temporary("third");
    CHECK(dsd_mkdir(third.c_str(), 0700) == 0);
    CHECK(dsd_library::pair_folder(data, third).is == Pairing::Is::Several);
    went = dsd_library::go_on(&library, library.damage(), several);
    CHECK(!went.done && sentence(went.said) == again && went.data.others.size() == 2);
    const Pairing three = went.data;
    /* Nor when it cannot be taken. */
    put_text(store_file(Store::ScanLists), "[7]");
    CHECK(library.load() == Status::Ok);
    {
        dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
            const bool is_it = step == dsd_library::FileStep::Write && std::strstr(path, "shared-with") != nullptr;
            errno = EIO;
            return is_it ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
        });
        went = dsd_library::go_on(&library, library.damage(), three);
        dsd_library::step_hook_for_test(nullptr);
    }
    CHECK(!went.done && sentence(went.said) == again);
    CHECK(library.load() == Status::Ok && library.damage().empty());
    went = dsd_library::go_on(&library, library.damage(), went.data);
    CHECK(went.done && went.said.id == dsd_session::MessageId::None && went.data.is == Pairing::Is::Ours);
    /* The limit is lost only while there is no valid one. */
    CHECK(dsd_remove_file(store_file(Store::Settings).c_str()) == 0);
    CHECK(library.load() == Status::Ok && dsd_library::accept_said(library.damage(), went.data).size() == 2);
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"recording/limitMb":250})")).status
          == Status::Ok);
    CHECK(library.damage().has_settings() && dsd_library::accept_said(library.damage(), went.data).size() == 1);
    return 0;
}

/* Why nothing is cleaned up, and what it means to go on. */
int
notices_of_owners() {
    using dsd_library::Owners;
    Pairing several;
    several.is = Pairing::Is::Several;
    const auto why = [](Owners owners, const Pairing& data) {
        return sentence(dsd_library::owners_said(owners, data));
    };
    CHECK(why(Owners::Certain, ours()).empty());
    CHECK(why(Owners::NotNow, ours()) == "Nothing is cleaned up now: your lists cannot be read at the moment.");
    CHECK(why(Owners::NoLock, ours()) == "Nothing is cleaned up: other programs cannot be kept out meanwhile.");
    CHECK(why(Owners::OtherFolder, several) == "Nothing is cleaned up: this folder is used with other lists too.");
    CHECK(why(Owners::OtherFolder, Pairing()) == "Nothing is cleaned up: it cannot be told whose files these are.");
    CHECK(why(Owners::Lost, ours()) == "Nothing is cleaned up until you have seen what was lost.");
    const auto unavailable = [](dsd_app_lists_reason reason, const char* name) {
        return sentence(dsd_library::unavailable_said({reason, name}));
    };
    CHECK(unavailable(DSD_APP_LISTS_OTHERS_RUN, "") == "Another DSD-neo is busy with the lists.");
    CHECK(unavailable(DSD_APP_LISTS_UNREADABLE, "/c/library") == "/c/library cannot be read now.");
    CHECK(unavailable(DSD_APP_LISTS_NO_ROOM, "") == "There is no room left on the disk. Make some, then try again.");
    CHECK(unavailable(DSD_APP_LISTS_NO_RIGHT, "/c")
          == "DSD-neo cannot use /c. Look whether it may write there, then try again.");
    CHECK(unavailable(DSD_APP_LISTS_GONE, "/c/library")
          == "Your saved lists were removed. Close DSD-neo and open it again to begin new ones.");
    CHECK(unavailable(DSD_APP_LISTS_NO_RIGHT, "").empty() && unavailable(DSD_APP_LISTS_THERE_NOW, "").empty());
    Damage lost;
    CHECK(dsd_library::accept_said(lost, ours()).size() == 1);
    lost.unsets_limit = true;
    const std::vector<dsd_session::Message> both = dsd_library::accept_said(lost, ours());
    CHECK(both.size() == 2
          && sentence(both[1])
                 == "No storage limit for recordings is set any more. Set one to have old recordings removed again.");
    return 0;
}

/* Why there are no shared lists in this run. */
int
notices_of_no_lists() {
    const auto said = [](dsd_library::Source source, dsd_app_lists_reason why, const char* name) {
        return sentence(dsd_library::lists_said(source, {why, name}));
    };
    const std::string own = ", so each program keeps its own lists.";
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_NO_REASON, "") == "There is no shared list of saved systems yet.");
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_WINDOW_STORES, "/w/a").find("The desktop window has to bring") == 0);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_RESTORE_WAITS, "/w/r").find("A restore in the desktop window") == 0);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_OTHERS_RUN, "").find("Another DSD-neo is running.") == 0);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_OTHER_OWNER, "/c").find("/c belongs to another user") == 0);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_UNREADABLE, "/c") == "/c cannot be read" + own);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_NO_RIGHT, "/c") == "/c cannot be written" + own);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_NO_RIGHT, "") == "There is no folder for shared lists" + own);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_NO_ROOM, "") == "The disk is full" + own);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_TOO_MANY, "") == "There are too many imported files to share" + own);
    CHECK(said(DSD_APP_LISTS_OLD, DSD_APP_LISTS_TOO_LARGE, "a.json") == "a.json is too large to share" + own);
    for (const dsd_app_lists_reason why :
         {DSD_APP_LISTS_OTHERS_RUN, DSD_APP_LISTS_UNREADABLE, DSD_APP_LISTS_THERE_NOW}) {
        CHECK(said(DSD_APP_LISTS_NONE, why, "/c") == "Saved lists are unavailable. Try again.");
    }
    CHECK(said(DSD_APP_LISTS_NONE, DSD_APP_LISTS_GONE, "/c").find("Your saved lists were removed.") == 0);
    return 0;
}

/* The same in the window, which says what to do about it, or what it means until then. */
int
notices_of_own_lists() {
    const struct {
        const char* name;
        const char* said;
        dsd_app_lists_reason why;
        bool only_on_request;
    } table[] = {
        {"", "", DSD_APP_LISTS_NO_REASON, false},
        {"/w/a", "", DSD_APP_LISTS_WINDOW_STORES, false},
        {"", "", DSD_APP_LISTS_THERE_NOW, false},
        {"",
         "A restore was still waiting when this window opened. Close DSD-neo and open it again to share your lists "
         "with "
         "the terminal program. Until then each program keeps its own lists.",
         DSD_APP_LISTS_RESTORE_WAITS, false},
        {"",
         "Another DSD-neo was using your lists. Close it, then open this window again to share them. Until then each "
         "program keeps its own lists.",
         DSD_APP_LISTS_OTHERS_RUN, false},
        {"",
         "There was not enough room on the disk to share your lists. Free some space, then open DSD-neo again. Until "
         "then each program keeps its own lists.",
         DSD_APP_LISTS_NO_ROOM, false},
        {"",
         "There were too many imported files to share. Remove those that you do not need, then open DSD-neo again. "
         "Until then each program keeps its own lists.",
         DSD_APP_LISTS_TOO_MANY, false},
        {"/c",
         "/c could not be used to share your lists. Look whether DSD-neo may read and write there, then open it again. "
         "Until then each program keeps its own lists.",
         DSD_APP_LISTS_UNREADABLE, false},
        {"/c",
         "/c could not be used to share your lists. Look whether DSD-neo may read and write there, then open it again. "
         "Until then each program keeps its own lists.",
         DSD_APP_LISTS_NO_RIGHT, false},
        {"a.json", "a.json could not be read whole, so it is not shared.", DSD_APP_LISTS_TOO_LARGE, true},
        {"/c", "/c belongs to another user, so nothing is shared there.", DSD_APP_LISTS_OTHER_OWNER, true},
        {"", "No folder was found for shared lists, so each program keeps its own.", DSD_APP_LISTS_NO_RIGHT, true},
    };

    for (const auto& one : table) {
        const dsd_library::OwnLists own = dsd_library::own_lists_said({one.why, one.name});
        std::string said;
        for (const dsd_session::Message& message : own.said) {
            said += (said.empty() ? "" : " ") + sentence(message);
        }
        CHECK(said == one.said && own.only_on_request == one.only_on_request);
    }
    return 0;
}

/* The terminal's side of it: the notices, what was left out, and going on without what was lost. */
int
notices_in_c() {
    const std::string data = in_temporary("data");
    const std::unique_ptr<dsd_app_left, void (*)(dsd_app_left*)> left(dsd_app_left_new(), dsd_app_left_free);
    dsd_app_left* const all = left.get();
    g_user_data_dir = data.c_str();
    make_library();
    CHECK(all != nullptr && dsd_app_left_read(all) == 0 && dsd_app_left_said(all)[0] != '\0');
    share();
    Made made = made_by(Program::Terminal, 2, 0);
    made.left.imports = {{"Metro", StaysFile::ReceiverNumber}};
    made.left.window_files = {"/w/a.csv"};
    Fields settings;
    dsd_library::note_made(made, &settings);
    put_text(store_file(Store::Settings), object(settings));
    CHECK(dsd_app_left_read(all) == 1 && dsd_app_left_said(all)[0] == '\0' && is_there(data + "/shared-with"));
    CHECK(dsd_app_left_notice_count(all) == 3);
    CHECK(dsd_app_left_notice(all, 0) == std::string("2 saved systems were made of your imports."));
    CHECK(dsd_app_left_told(all, 0) == 1 && dsd_app_left_notice_count(all) == 3);
    CHECK(dsd_app_left_read(all) == 1 && dsd_app_left_notice_count(all) == 2);
    CHECK(dsd_app_left_told(all, 0) == 1 && dsd_app_left_told(all, 1) == 1);
    CHECK(dsd_app_left_told(all, 7) == 0);
    CHECK(dsd_app_left_count(all) == 2 && dsd_app_left_question(all)[0] == '\0');
    CHECK(dsd_app_left_row(all, 0) == std::string("Metro: config.ini names the receiver by its number"));
    CHECK(dsd_app_left_row(all, 1) == std::string("/w/a.csv"));
    /* Something is lost while the user reads what was lost. */
    put_text(store_file(Store::ScanLists), "[7]");
    CHECK(dsd_app_left_read(all) == 1 && dsd_app_left_count(all) == 3);
    /* The loss comes first. */
    CHECK(dsd_app_left_row(all, 0) == std::string("Scan lists: could not be read"));
    CHECK(dsd_app_left_row(all, 2) == std::string("/w/a.csv"));
    CHECK(dsd_app_left_question(all)
          == std::string("Scan lists: could not be read\n"
                         "Old recordings, copies and talkgroups of systems that are not here will be cleaned up "
                         "again."));
    CHECK(dsd_remove_file(store_file(Store::Settings).c_str()) == 0);
    CHECK(dsd_app_left_accept(all) == 0 && dsd_app_left_said(all)[0] != '\0');
    CHECK(std::string(dsd_app_left_question(all)).find("No storage limit") != std::string::npos);
    CHECK(dsd_app_left_accept(all) == 1 && dsd_app_left_said(all)[0] == '\0');
    CHECK(dsd_app_left_count(all) == 0 && dsd_app_left_question(all)[0] == '\0');
    /* The data folder is used with other lists too, until the user says that these count. */
    const std::string far = "/" + std::string(600, 'f') + "/dsd-neo";
    put_text(data + "/shared-with", R"({"folders":["/else/dsd-neo",")" + far + R"("]})");
    CHECK(dsd_app_left_read(all) == 1 && dsd_app_left_notice_count(all) == 1);
    CHECK(std::string(dsd_app_left_notice(all, 0)).find("...") != std::string::npos);
    /* The question leaves out nothing. */
    const std::string others = "no more for those in /else/dsd-neo, " + far + ".";
    CHECK(std::string(dsd_app_left_question(all)).find(others) != std::string::npos);
    /* One more has come since: nobody is put out, and the next question has that one too. */
    put_text(data + "/shared-with", R"({"folders":["/else/dsd-neo",")" + far + R"(","/third"]})");
    CHECK(dsd_app_left_accept(all) == 0 && text_at(data + "/shared-with").find("/third") != std::string::npos);
    CHECK(std::string(dsd_app_left_question(all)).find(far + ", /third") != std::string::npos);
    CHECK(dsd_app_left_accept(all) == 1 && dsd_app_left_read(all) == 1);
    CHECK(dsd_app_left_notice_count(all) == 0 && dsd_app_left_question(all)[0] == '\0');
    /* Nobody can tell where it is. */
    g_user_data_dir = nullptr;
    CHECK(dsd_app_left_read(all) == 1 && dsd_app_left_question(all)[0] != '\0');
    CHECK(dsd_app_left_accept(all) == 0 && dsd_app_left_said(all)[0] != '\0');
    return 0;
}

} // namespace library_checks

extern "C" int
test_user_data_dir(char* out, std::size_t out_size) {
    if (library_checks::g_user_data_dir == nullptr) {
        errno = ENOENT;
        return -1;
    }
    DSD_SNPRINTF(out, out_size, "%s", library_checks::g_user_data_dir);
    return 0;
}
