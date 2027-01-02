// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The numbered list, its columns and what an answer to it does. */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/core/safe_api.h>
#include <string>
#include <vector>

#include "dsd-neo/app_control/session_input.h"
#include "start_prompt.h"

namespace {

using dsd_cli::Chosen;
using dsd_cli::StartPrompt;
using dsd_library::StartEntry;
using dsd_library::StartKind;
using dsd_library::Text;

void
expect(bool ok, int line, const std::string& what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%d: %s\n", line, what.c_str());
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __LINE__, #condition)

constexpr std::int64_t kNow = 1000000000;

int
columns(std::uint32_t scalar) {
    return scalar == 0x0301U ? 0 : (scalar >= 0x4E00U && scalar < 0xA000U ? 2 : 1);
}

StartEntry
entry(const Text& name, const Text& mode, std::uint32_t hz, const Text& receiver, std::int64_t heard,
      const Text& obstacle = Text()) {
    StartEntry out;
    out.id = name;
    out.name = name;
    out.mode = mode;
    out.hz = hz;
    out.receiver = receiver;
    out.last_heard = heard;
    out.obstacle = obstacle;
    return out;
}

std::vector<StartEntry>
some() {
    std::vector<StartEntry> out = {
        entry(u"County - Site A", u"P25 trunked", 851012500, u"USB", kNow - std::int64_t{2} * 86400 - 5),
        entry(u"County - Site B", u"P25 trunked", 852500000, u"USB", 0),
        entry(u"Town", u"DMR", 0, u"", 0, u"no frequency"),
        entry(u"Night round", u"scan list", 0, u"", 0, u"draft"),
        entry(u"config.ini", u"DMR", 0, u"RTL-TCP", 0),
    };
    out.back().kind = StartKind::Config;
    return out;
}

/* The list as the user sees it. */
void
check_page() {
    const std::vector<StartEntry> entries = some();
    const StartPrompt prompt(entries, kNow, columns);
    const std::string want = "Your systems (Enter for 1, n for something new, part of a name to search):\n"
                             "   1  County - Site A         P25 trunked       851.0125  USB      2 days ago\n"
                             "   2  County - Site B         P25 trunked       852.5000  USB      never\n"
                             "   3  Town                    DMR              no frequency\n"
                             "   4  Night round             scan list        draft\n"
                             "   5  config.ini              DMR                         RTL-TCP\n";
    expect(prompt.page() == want, __LINE__, prompt.page());
}

/* What tells two of one name apart has a line of its own, which no column cuts. */
void
check_told_apart() {
    std::vector<StartEntry> entries = {entry(u"County", u"P25", 851012500, u"USB", 0),
                                       entry(u"County", u"P25", 851012500, u"USB", 0),
                                       entry(u"County", u"P25", 0, u"", 0, u"no frequency")};
    entries[1].apart = u"from the terminal";
    entries[2].apart = u"RTL-TCP 192.0.2.1:1234";
    const std::string page = StartPrompt(entries, kNow, columns).page();
    const std::string want = "   1  County                  P25               851.0125  USB      never\n"
                             "   2  County                  P25               851.0125  USB      never\n"
                             "      from the terminal\n"
                             "   3  County                  P25              no frequency\n"
                             "      RTL-TCP 192.0.2.1:1234\n";
    expect(page.substr(page.find('\n') + 1) == want, __LINE__, page);

    /* A long one is cut in the middle: what differs is as often its end. */
    entries.resize(2);
    entries[0].apart = u"USB " + std::u16string(119, u'7') + u'1';
    entries[1].apart = u"USB " + std::u16string(119, u'7') + u'2';
    const std::string cut = StartPrompt(entries, kNow, columns).page();
    for (const char* const last : {"71\n", "72\n"}) {
        const std::size_t end = cut.find(last);
        CHECK(end != std::string::npos);
        const std::string line = cut.substr(cut.rfind('\n', end) + 1, end + 2 - cut.rfind('\n', end) - 1);
        expect(line.size() == 80 && line.find("      USB 777") == 0 && line.find("...") != std::string::npos, __LINE__,
               line);
    }
}

/* The widest of everything is in the 80 columns, and nothing of a mode or a time is cut. */
void
check_widths() {
    for (const std::uint32_t hz : {1699012500U, 1699012345U}) {
        const std::vector<StartEntry> entries = {
            entry(std::u16string(60, u'x'), u"P25 LSM trunked", hz, u"RTL-TCP", kNow - std::int64_t{719} * 86400),
            entry(u"x", u"NXDN48 trunked", hz, u"unknown", kNow - 3599)};
        const std::string page = StartPrompt(entries, kNow, columns).page();
        const std::string lines = page.substr(page.find('\n') + 1);
        CHECK(lines.find('\n') == 80 && lines.find("  P25 LSM trunked  ") != std::string::npos);
        CHECK(lines.find("  RTL-TCP  23 months ago\n") != std::string::npos);
        CHECK(lines.find("  NXDN48 trunked   ") != std::string::npos
              && lines.find("  59 min ago\n") != std::string::npos);
    }
}

/* Every line within 80 columns, whatever a name has in it, and the columns hold. */
void
check_names() {
    std::vector<StartEntry> entries = {
        entry(u"A name that is much longer than its column", u"YSF (C4FM)", 145006250, u"RTL-TCP",
              kNow - std::int64_t{59} * 86400),
        entry(u"\u6771\u4EAC\u6771\u4EAC\u6771\u4EAC\u6771\u4EAC\u6771\u4EAC\u6771\u4EAC\u6771\u4EAC", u"DMR",
              450500000, u"USB", 0),
        entry(u"Cafe\u0301", u"DMR", 450500000, u"USB", kNow + 50),
        entry(u"two\nlines\tand \u001B[2J\u202Eback", u"DMR", 450500000, u"USB", kNow - 3600),
        entry(u"", u"", 450500000, u"", kNow - 120),
        entry(u"bad.ini", u"", 0, u"", 0, u"an if_ key in it needs source = \"ifaudio\" in the same section"),
    };
    const StartPrompt prompt(entries, kNow, columns);
    /* In bytes, which are the same whatever set of characters the compiler writes. */
    const std::string tokyo = "\xE6\x9D\xB1\xE4\xBA\xAC";
    const std::string replaced = "\xEF\xBF\xBD";
    const std::string want = "Your systems (Enter for 1, n for something new, part of a name to search):\n"
                             "   1  A name th...ts column  YSF (C4FM)        145.00625  RTL-TCP  59 days ago\n"
                             "   2  "
                             + tokyo + tokyo + "..." + tokyo + tokyo
                             + "    DMR               450.50000  USB      never\n"
                               "   3  Cafe\xCC\x81                   DMR               450.50000  USB      just now\n"
                               "   4  two\\nline..."
                             + replaced + "[2J" + replaced
                             + "back  DMR               450.50000  USB      1 hour ago\n"
                               "   5  (no name)                                450.50000           2 min ago\n"
                               "   6  bad.ini\n"
                               "      an if_ key in it needs source = \"ifaudio\" in the same section\n";
    expect(prompt.page() == want, __LINE__, prompt.page());
}

void
check_answers() {
    const std::vector<StartEntry> entries = some();
    StartPrompt prompt(entries, kNow, columns);
    CHECK(prompt.answer("") == Chosen::Entry && prompt.choice() == 0);
    CHECK(prompt.answer(" 2\r\n") == Chosen::Entry && prompt.choice() == 1);
    CHECK(prompt.answer("n") == Chosen::SomethingNew && prompt.answer("N\n") == Chosen::SomethingNew);
    CHECK(prompt.answer("3") == Chosen::AskAgain
          && prompt.page().find("3 cannot start here: no frequency.\nYour systems (Enter for 1, n for") == 0);
    CHECK(prompt.answer("6") == Chosen::AskAgain && prompt.page().find("Nothing has \"6\" in its name.\n") == 0);
    CHECK(prompt.answer("99999999999999999999999") == Chosen::AskAgain);
    CHECK(prompt.answer("\x1B[A") == Chosen::AskAgain
          && prompt.page().find("Nothing has \"\xEF\xBF\xBD[A\" in its name.\n") == 0);
    /* With all of it shown "m" is a name's part as any other. */
    CHECK(prompt.answer("m") == Chosen::AskAgain && prompt.page().find("Nothing has \"m\" in its name.\n") == 0);

    /* Found ones keep their numbers, and Enter is for the first of them. */
    CHECK(prompt.answer("SITE b") == Chosen::AskAgain);
    CHECK(prompt.page().find("With \"SITE b\" in the name (Enter for 2, n for") == 0);
    CHECK(prompt.page().find("\n   2  County - Site B ") != std::string::npos);
    CHECK(prompt.page().find("County - Site A") == std::string::npos);
    CHECK(prompt.answer("") == Chosen::Entry && prompt.choice() == 1);
    CHECK(prompt.answer("1") == Chosen::Entry && prompt.choice() == 0);
    /* A search without a find ends the last one, and Enter is for what stands there then. */
    CHECK(prompt.answer("site b") == Chosen::AskAgain && prompt.answer("none such") == Chosen::AskAgain);
    CHECK(prompt.page().find("Nothing has \"none such\" in its name.\nYour systems (Enter for 1, n for") == 0);
    CHECK(prompt.page().find("County - Site A") != std::string::npos);
    CHECK(prompt.answer("") == Chosen::Entry && prompt.choice() == 0);
    CHECK(prompt.answer("night") == Chosen::AskAgain && prompt.answer("") == Chosen::AskAgain);
    CHECK(prompt.page().find("4 cannot start here: draft.\nWith \"night\" in the name (Enter for 4,") == 0);
    /* What Enter is for stands under each answer. */
    CHECK(prompt.answer("site b") == Chosen::AskAgain && prompt.answer("3") == Chosen::AskAgain);
    CHECK(prompt.page().find("3 cannot start here: no frequency.\nWith \"site b\" in the name (Enter for 2, n for")
          == 0);
    CHECK(prompt.page().find("\n   2  County - Site B ") != std::string::npos);
    CHECK(prompt.answer("") == Chosen::Entry && prompt.choice() == 1);
    /* A long search takes one line there. */
    CHECK(prompt.answer(std::string(200, 'z')) == Chosen::AskAgain);
    CHECK(prompt.page().find("Nothing has \"zzzzzzzzzzz...zzzzzzzzzz\" in its name.\n") == 0);
}

/* Two that differ in the end alone, and one with so many signs over one letter that only one look at each of them is done
   in time. */
void
check_long_names() {
    std::u16string marks = u"e" + std::u16string(300000, char16_t{0x0301}) + std::u16string(40, u'x');
    std::vector<StartEntry> entries = {entry(u"config.ini:County Fire East", u"DMR", 0, u"", 0),
                                       entry(u"config.ini:County Fire West", u"DMR", 0, u"", 0),
                                       entry(marks, u"DMR", 0, u"", 0)};
    std::string page = StartPrompt(entries, kNow, columns).page();
    CHECK(page.find("config.ini...Fire East  ") != std::string::npos);
    CHECK(page.find("config.ini...Fire West  ") != std::string::npos);
    /* Profiles of a config, which can differ in the beginning as well. */
    for (const char* const profile :
         {"North County Fire", "South County Fire", "County Fire East", "County Fire West"}) {
        entries.push_back(entry(u"config.ini:" + dsd_library::text_from_utf8(profile), u"DMR", 0, u"", 0));
        entries.back().config_profile = profile;
    }
    page = StartPrompt(entries, kNow, columns).page();
    for (const char* const shown : {"config.ini:Nort...Fire  ", "config.ini:Sout...Fire  ", "config.ini:Coun...East  ",
                                    "config.ini:Coun...West  "}) {
        CHECK(page.find(shown) != std::string::npos);
    }
    CHECK(page.find("xxxxxxxxx...xxxxxxxxx  DMR") != std::string::npos);
}

/* Twenty at a time. */
void
check_pages() {
    std::vector<StartEntry> entries;
    for (int i = 1; i <= 45; ++i) {
        entries.push_back(entry(i == 30 ? u"m" : u"x", u"DMR", 450500000, u"USB", 0));
    }
    StartPrompt prompt(entries, kNow, columns);
    CHECK(prompt.page().find("\n  20  x") != std::string::npos && prompt.page().find("\n  21  ") == std::string::npos);
    CHECK(prompt.page().find("      m for 25 more\n") != std::string::npos);
    CHECK(prompt.answer("45") == Chosen::Entry && prompt.choice() == 44);
    CHECK(prompt.answer("m") == Chosen::AskAgain && prompt.page().find("\n  21  x") != std::string::npos);
    CHECK(prompt.page().find("\n  20  ") == std::string::npos
          && prompt.page().find("m for 5 more") != std::string::npos);
    CHECK(prompt.answer("M") == Chosen::AskAgain && prompt.page().find("\n  45  x") != std::string::npos);
    CHECK(prompt.page().find(" more\n") == std::string::npos
          && prompt.page().find("(Enter for 41,") != std::string::npos);
    CHECK(prompt.answer("") == Chosen::Entry && prompt.choice() == 40); /* not one of another page */
    CHECK(prompt.answer("m") == Chosen::AskAgain && prompt.page().find("\n  30  m") != std::string::npos);

    /* Entries with their reason on a line of its own: as many lines, not as many entries. */
    for (std::size_t i = 1; i < entries.size(); ++i) {
        entries[i].obstacle = u"a reason that has no room beside the name of the system and its mode";
    }
    StartPrompt long_ones(entries, kNow, columns);
    CHECK(std::count(long_ones.page().begin(), long_ones.page().end(), '\n') == 1 + 19 + 1);
    CHECK(long_ones.page().find("      m for 35 more\n") != std::string::npos);
    CHECK(long_ones.answer("M") == Chosen::AskAgain && long_ones.page().find("\n  11  x") != std::string::npos);
    /* The same page comes again after a reason. */
    CHECK(long_ones.answer("2") == Chosen::AskAgain && long_ones.page().find("(Enter for 11,") != std::string::npos);
    CHECK(long_ones.page().find("\n  11  x") != std::string::npos);
}

} // namespace

int
main() {
    check_page();
    check_told_apart();
    check_widths();
    check_names();
    check_answers();
    check_long_names();
    check_pages();
    return 0;
}
