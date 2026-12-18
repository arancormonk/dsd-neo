// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #1037: the Android service's check of a start's arguments (android/start_argv.cpp), given the UTF-16 units the
   JVM holds: one program name put first, a lone .ini file in any case, empty values, and arguments that cannot be read
   (a null element, U+0000 inside one) refused; every message printable ASCII, so a valid JNI string. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>

#include "start_argv.h"

namespace {

int g_failures = 0;

void
expect(bool ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* An argument from UTF-8 text with only ASCII, or from explicit units. */
std::vector<uint16_t>
units_of(const char* ascii) {
    std::vector<uint16_t> out;
    for (const char* p = ascii; *p != '\0'; p++) {
        out.push_back(static_cast<unsigned char>(*p));
    }
    return out;
}

struct Case {
    std::vector<std::vector<uint16_t>> args;
    std::vector<bool> present;
    int want_refused;
    const char* want_text;
    const char* what;
};

void
run(const Case& c) {
    std::vector<dsd_android::Utf16Arg> items;
    for (size_t i = 0; i < c.args.size(); i++) {
        const bool present = i < c.present.size() ? c.present[i] : true;
        items.push_back(
            dsd_android::Utf16Arg{present ? c.args[i].data() : nullptr, present ? c.args[i].size() : 0U, present});
    }
    char msg[256];
    DSD_MEMSET(msg, 'x', sizeof msg);
    const int refused =
        dsd_android::check_start_argv_utf16(items.empty() ? nullptr : items.data(), items.size(), msg, sizeof msg);
    bool printable = true;
    for (const char* m = msg; *m != '\0'; m++) {
        printable = printable && *m >= ' ' && *m < 0x7F;
    }
    const bool ok = refused == c.want_refused && std::strstr(msg, c.want_text) != nullptr && printable
                    && (refused || msg[0] == '\0');
    if (!ok) {
        DSD_FPRINTF(stderr, "  %s: refused %d \"%s\"\n", c.what, refused, msg);
    }
    expect(ok, c.what);
}

} // namespace

int
main() {
    /* A DSD_NEO_CONFIG the caller exported would give a --profile its config: hidden, as a host would (issue #1043). */
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
    const uint16_t nul_inside[] = {'r', 't', 0, 'l'};
    const uint16_t e_acute_short[] = {'-', 0x00E9};
    const uint16_t lone_surrogate[] = {0xD800};
    const std::vector<Case> cases = {
        {{}, {}, 0, "", "no arguments: the program name alone"},
        {{units_of("Saved.INI")}, {}, 0, "", "a lone .ini file in any case is the config"},
        {{units_of("stray")},
         {},
         1,
         "argument 1 is an unexpected file name",
         "one program name: argument 1 is the first"},
        {{units_of("--api-token"), units_of(""), units_of("-i"), units_of("rtl")}, {}, 0, "", "an empty value"},
        {{units_of("-i"), units_of("rtl"), units_of("--frame-log"), units_of("--print-config")},
         {},
         1,
         "--frame-log needs a value, but an option follows it",
         "an option where a value belongs"},
        {{units_of("-i"), std::vector<uint16_t>(nul_inside, nul_inside + 4)},
         {},
         1,
         "could not be read",
         "U+0000 inside an argument"},
        {{units_of("-i"), units_of("rtl")}, {true, false}, 1, "could not be read", "a null element"},
        {{std::vector<uint16_t>(e_acute_short, e_acute_short + 2)},
         {},
         1,
         "Unrecognized option (argument 1)",
         "a non-ASCII short option, named by position"},
        {{units_of("-J"), std::vector<uint16_t>(lone_surrogate, lone_surrogate + 1)},
         {},
         0,
         "",
         "a lone surrogate in a value reads as U+FFFD"},
        /* The value pass (issue #1037): a file name starting with '-' and an -o that names no output, refused by the
           option alone; before, both started. ./-x and NULL (the null output) start. */
        {{units_of("-J"), units_of("-x")}, {}, 1, "-J: a file or folder name starting with '-'", "a dash file name"},
        {{units_of("-o"), units_of("pulsefoo")}, {}, 1, "-o: no such output", "an -o that names no output"},
        {{units_of("-J"), units_of("./-x")}, {}, 0, "", "a dash file name written ./-x"},
        {{units_of("-o"), units_of("NULL")}, {}, 0, "", "-o NULL"},
        /* A vendor key its option does not take (issue #1037 B1), refused before USB by its option and position;
           before, the engine started and loaded what it could read of it. A valid one starts. */
        {{units_of("-i"), units_of("rtl"), units_of("-5"), units_of("0A1B2C")},
         {},
         1,
         "-5 (argument 3): must be 32 hex digits (spaces and 0x allowed)",
         "a TYT EP key of the wrong length"},
        {{units_of("-S"), units_of("49:zz")},
         {},
         1,
         "-S (argument 1): invalid hex bytes for keystream (format bits:hex[:offset[:step]])",
         "a static keystream with bad hex"},
        {{units_of("-A"), units_of("0x1234"), units_of("-9"), units_of("32767")}, {}, 0, "", "valid vendor keys"},
        /* A key profile reference outside its grammar (issue #1037 B4), refused before USB by its option and
           position; before, an option after it became the reference. A valid one starts. */
        {{units_of("-i"), units_of("rtl"), units_of("--key-profile-ref"), units_of("--print-config")},
         {},
         1,
         "--key-profile-ref (argument 3): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'",
         "a key profile reference that is an option"},
        {{units_of("--key-profile-ref=-x")},
         {},
         1,
         "--key-profile-ref (argument 1): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'",
         "a key profile reference starting with '-'"},
        {{units_of("--key-profile-ref"), units_of("site-A_1")}, {}, 0, "", "a valid key profile reference"},
        /* A profile with no config to read it from (issue #1043), refused before USB; before, it did nothing. One the
           extra options load a config for starts, and a name no section can have is refused by its position. */
        {{units_of("-i"), units_of("rtl"), units_of("--profile"), units_of("night")},
         {},
         1,
         "--profile (argument 3): needs a config file to read the profile from",
         "a profile with no config"},
        {{units_of("--config"), units_of("/data/a.ini"), units_of("--profile"), units_of("night")},
         {},
         0,
         "",
         "a profile with its config"},
        {{units_of("--config"), units_of("/data/a.ini"), units_of("--profile"), units_of("night ")},
         {},
         1,
         "--profile (argument 3): no config section can have this name",
         "a profile name ending in a space"},
    };
    for (const Case& c : cases) {
        run(c);
    }
    char msg[8];
    expect(dsd_android::check_start_argv_utf16(nullptr, 2, msg, sizeof msg) == 1, "null arguments with a count");
    /* The refused values are not in the messages. */
    const std::vector<uint16_t> k_dash_args[] = {units_of("-J"), units_of("-xSENTINEL")};
    const std::vector<uint16_t> k_out_args[] = {units_of("-o"), units_of("pulseSENTINEL")};
    const std::vector<uint16_t> k_key_args[] = {units_of("-5"), units_of("0ASENTINEL")};
    const std::vector<uint16_t> k_ref_args[] = {units_of("--key-profile-ref"), units_of("-SENTINEL")};
    for (const std::vector<uint16_t>* args : {k_dash_args, k_out_args, k_key_args, k_ref_args}) {
        const dsd_android::Utf16Arg items[] = {{args[0].data(), args[0].size(), true},
                                               {args[1].data(), args[1].size(), true}};
        char text[256];
        expect(dsd_android::check_start_argv_utf16(items, 2, text, sizeof text) == 1
                   && std::strstr(text, "SENTINEL") == nullptr,
               "a refused value is not in the message");
    }
    if (g_failures == 0) {
        std::printf("ANDROID_START_ARGV: OK\n");
    }
    return g_failures == 0 ? 0 : 1;
}
