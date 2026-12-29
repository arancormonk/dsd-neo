// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests (issue #1044): the session builder checks a start's argv as the decoder's structural check
 * (dsd_cli_check_argv()) will, before any USB request or stop, and names the field that holds the fault: the source's or
 * the app's extra arguments, the decode options, or another stored setting. Also the bugs found on the way: one
 * tokenization for the field gates and the argv (B7), a lone surrogate that stopped the split (B9), the decode options'
 * gate (B8), a stored path that starts with '-' (B10) and an argument holding U+0000 (B6). Called from
 * test_ui_qt_session_args.cpp's main. */

#include <QChar>
#include <QFile>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/app_control/session_message.h>
#include <stdio.h>
#include <utility>
#include "app_prefs.h"
#include "app_receiver.h"
#include "decoder_host.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "test_ui_qt_session_args_structure.h"
#include "ui_words.h"

#include "dsd-neo/core/safe_api.h"

using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsError;
using dsd_qt::SessionArgsFault;
using dsd_qt::SessionArgsField;

namespace {

int g_failures = 0;

void
expect(const QString& what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", qPrintable(what));
        g_failures++;
    }
}

QVariantMap
usb_system(void) {
    return {{QStringLiteral("sourceType"), QStringLiteral("usb")},
            {QStringLiteral("freqMhz"), QStringLiteral("851.375")},
            {QStringLiteral("trunking"), false}};
}

const char k_operand_2[] = "argument 2 is an unexpected file name; use -r for MBE playback";

/* Each typed field, each fault the decoder refuses there: the field named, the decoder's own sentence, its argument
   number counted inside the field. Before the change every one of these built and went to the host. */
void
test_refused_fields(void) {
    const struct {
        const char* tag;
        QString system;
        QString app;
        QString decode;
        SessionArgsField field;
        QString detail;
    } cases[] = {
        {"an unknown option in the source's arguments", "--bogus", "", "", SessionArgsField::SystemExtras,
         "Unrecognized option (argument 1)"},
        {"a stray word in the source's arguments", "-F stray", "", "", SessionArgsField::SystemExtras, k_operand_2},
        {"an option where the app's long option wants its value", "", "--frame-log --print-config", "",
         SessionArgsField::AppExtras, "--frame-log needs a value, but an option follows it"},
        {"a long option written with '=' it does not take", "", "--frame-log=x", "", SessionArgsField::AppExtras,
         "--frame-log takes its value as the next argument, not after '='"},
        {"a long option in a short option's value", "", "-J --print-config -F", "", SessionArgsField::AppExtras,
         "-J needs a value, but an option follows it"},
        {"an unknown option after the source's valid one", "--strict-crc", "--bogus", "", SessionArgsField::AppExtras,
         "Unrecognized option (argument 1)"},
        {"an unknown option among the decode options", "", "", "-fs --bogus", SessionArgsField::DecodeFlag,
         "Unrecognized option (argument 2)"},
        {"decode options that end the options (B8)", "", "", "-fs --", SessionArgsField::DecodeFlag, ""},
        {"decode options that take what follows them (B8)", "", "", "-J -- -J", SessionArgsField::DecodeFlag, ""},
        /* issue #1037: the value check refuses a file -r plays that starts with '-', named by its place in the field */
        {"a dash-leading file -r plays in the app's arguments", "", "-r -", "", SessionArgsField::AppExtras,
         "argument 2: a file name starting with '-' is written as ./<name> for -r"},
        {"an -o that is no output in the app's arguments", "", "-o bogus", "", SessionArgsField::AppExtras,
         "-o: no such output; use pulse[:sink], null, udp[:host[:port]], m17udp[:host[:port]] or - (stdout)"},
        /* issue #1037 part 2: a number, and a calculator setting without --calc-lcn, named by their place in the
           field, as the decoder's own sentence counts the whole argv */
        {"a number out of range in the app's arguments", "", "--p25-cc-grace 31", "", SessionArgsField::AppExtras,
         "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {"a number in the source's arguments", "-F -t nan", "", "", SessionArgsField::SystemExtras,
         "-t (argument 2): must be a number of seconds, 0 or more"},
        {"a number attached to its short option", "", "-F -t-1", "", SessionArgsField::AppExtras,
         "-t (argument 2): must be a number of seconds, 0 or more"},
        {"a number among the decode options", "", "", "-fs -t inf", SessionArgsField::DecodeFlag,
         "-t (argument 2): must be a number of seconds, 0 or more"},
        {"a calculator setting without --calc-lcn", "", "-F --calc-step 12500", "", SessionArgsField::AppExtras,
         "--calc-step (argument 2): needs --calc-lcn on the same command line"},
        /* issue #1037 B1: a vendor key its option does not take, named by its place in the field, never by its value;
           before, the decoder started and loaded what it could read of it */
        {"a TYT EP key of the wrong length in the app's arguments", "", "-F -5 0A1B2C", "", SessionArgsField::AppExtras,
         "-5 (argument 2): must be 32 hex digits (spaces and 0x allowed)"},
        {"a Kenwood key past 15 bits in the source's arguments", "-9 32768", "", "", SessionArgsField::SystemExtras,
         "-9 (argument 1): must be a whole number from 0 to 32767"},
        {"an attached Anytone key past 16 bits", "", "-F -A12345", "", SessionArgsField::AppExtras,
         "-A (argument 2): must be a hex value from 0 to FFFF"},
        {"a static keystream with bad hex among the decode options", "", "", "-fs -S 49:zz",
         SessionArgsField::DecodeFlag,
         "-S (argument 2): invalid hex bytes for keystream (format bits:hex[:offset[:step]])"},
        /* issue #1037 B4: a key profile reference outside its grammar, named by its place in the field; before, an
           option after it became the reference */
        {"a key profile reference that is an option in the app's arguments", "", "-F --key-profile-ref --print-config",
         "", SessionArgsField::AppExtras,
         "--key-profile-ref (argument 2): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'"},
        {"a key profile reference starting with '-' in the source's arguments", "--key-profile-ref=-x", "", "",
         SessionArgsField::SystemExtras,
         "--key-profile-ref (argument 1): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'"},
        /* the desktop window's option: refused before the app takes a receiver for a start that cannot be one */
        {"the desktop window in the source's arguments", "-F --frontend=gui", "", "", SessionArgsField::SystemExtras,
         "--frontend gui opens the desktop window and takes no other options"},
        /* issue #1043: a profile with no config to read it from, a name no section can have, and a validation of
           another file than the profile's, each named by its place in the field; before, the first did nothing and
           the others started the decoder */
        {"a profile with no config in the app's arguments", "", "-F --profile night", "", SessionArgsField::AppExtras,
         "--profile (argument 2): needs a config file to read the profile from; add --config [PATH] or set "
         "DSD_NEO_CONFIG"},
        {"a profile name no section can have in the source's arguments",
         "--config /data/a.ini --profile abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcd", "", "",
         SessionArgsField::SystemExtras,
         "--profile (argument 3): no config section can have this name: at most 55 bytes, no ']' or line feed, no "
         "white space at the end"},
        {"a validation of another file than the profile's", "",
         "--config /data/a.ini --profile night --validate-config /data/b.ini", "", SessionArgsField::AppExtras,
         "--validate-config (argument 5): with --profile it checks the config the profile loads from; leave out its "
         "path, or write it exactly as the config path is written"},
    };

    for (const auto& c : cases) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("extraArgs"), c.system);
        sys.insert(QStringLiteral("decodeFlag"), c.decode);
        SessionArgPrefs prefs;
        prefs.extraArgs = c.app;
        SessionArgsError error = SessionArgsError::None;
        SessionArgsFault fault;
        const QStringList args = dsd_qt::session_args_build(sys, prefs, &error, nullptr, &fault);
        expect(QStringLiteral("%1: refused").arg(QLatin1String(c.tag)),
               args.isEmpty() && error == SessionArgsError::ExtraStructure);
        expect(QStringLiteral("%1: the field").arg(QLatin1String(c.tag)), fault.field == c.field);
        expect(QStringLiteral("%1: the decoder's sentence (%2)").arg(QLatin1String(c.tag), fault.detail),
               fault.detail == c.detail);
    }
}

/* A key fragment after a key option is a word the decoder refuses, named by its place in the field, never by its text;
   and a word holding U+0000, which the Android service refuses to convert (B6), likewise. */
void
test_no_argument_text(void) {
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("-H 1234 5678"));
    SessionArgsError error = SessionArgsError::None;
    SessionArgsFault fault;
    (void)dsd_qt::session_args_build(sys, SessionArgPrefs(), &error, nullptr, &fault);
    expect(QStringLiteral("the third word of the field (%1)").arg(fault.detail),
           error == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::SystemExtras
               && fault.detail.startsWith(QLatin1String("argument 3 ")));
    const QString text = dsd_qt::session_args_structure_text(fault, QStringLiteral("County"), true);
    expect("no fragment of the key in any sentence",
           !text.contains(QLatin1String("1234")) && !text.contains(QLatin1String("5678")));

    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("--frame-log x") + QChar(0) + QStringLiteral("y");
    error = SessionArgsError::None;
    (void)dsd_qt::session_args_build(usb_system(), prefs, &error, nullptr, &fault);
    expect(QStringLiteral("a word holding U+0000 is refused, in the app's field (%1)").arg(fault.detail),
           error == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::AppExtras
               && fault.detail == QStringLiteral("argument 2 holds a character the decoder cannot read"));
}

/* B7: the field gates read the field as the argv carries it, trimmed at its own ends. A trailing no-break space after
   "--" passed the gate (its raw split kept "-- ") and the argv then carried "--". B9: a lone surrogate stopped
   the whitespace split, so both fields went to the decoder as one argument; it is U+FFFD now, as the service makes
   it, and the words stay apart. */
void
test_one_tokenization(void) {
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("-J --") + QChar(0x00A0);
    SessionArgsError error = SessionArgsError::None;
    (void)dsd_qt::session_args_build(usb_system(), prefs, &error);
    expect("a field ending in \"--\" and a no-break space is incomplete", error == SessionArgsError::ExtraIncomplete);
    expect("and the app's own to mend",
           dsd_qt::session_args_error_owner(error, usb_system(), prefs) == QStringLiteral("appExtras"));

    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("--strict-crc"));
    prefs.extraArgs = QStringLiteral("-F ") + QChar(0xD800);
    SessionArgsFault fault;
    error = SessionArgsError::None;
    (void)dsd_qt::session_args_build(sys, prefs, &error, nullptr, &fault);
    expect(QStringLiteral("a lone surrogate is its own word, in the app's field (%1)").arg(fault.detail),
           error == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::AppExtras
               && fault.detail == QLatin1String(k_operand_2));
}

/* B10: a stored path that starts with '-' is passed as ./path, the same file, so it never reads as an option or as the
   end of the options. */
void
test_stored_paths(void) {
    for (const QString& name : {QStringLiteral("--print-config"), QStringLiteral("--")}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("groupCsvPath"), name);
        sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("--strict-crc"));
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = dsd_qt::session_args_build(sys, SessionArgPrefs(), &error);
        const qsizetype at = args.indexOf(QStringLiteral("-G"));
        expect(QStringLiteral("a group file named %1 starts").arg(name), error == SessionArgsError::None);
        expect(QStringLiteral("as ./%1").arg(name), at >= 0 && args.value(at + 1) == QStringLiteral("./") + name);
    }
    QVariantMap file;
    file.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
    file.insert(QStringLiteral("filePath"), QStringLiteral("-capture.wav"));
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = dsd_qt::session_args_build(file, SessionArgPrefs(), &error);
    expect("a recording named like an option is passed as ./name",
           error == SessionArgsError::None && args.value(args.indexOf(QStringLiteral("-i")) + 1) == "./-capture.wav");
}

/* Review r1: every gate reads the decode options as the argv carries them, so a lone surrogate cannot hide a prohibited
   option from the safety gate while the argv still splits it off; and the argv keeps each word as it always split it,
   a no-break space inside a value included (the start trims only the joined text's ends; a scan trims nothing). */
void
test_gates_read_what_the_argv_carries(void) {
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decodeFlag"),
               QStringLiteral("-fs -J ") + QChar(0xD800) + QStringLiteral(" --show-keys"));
    SessionArgsError error = SessionArgsError::None;
    expect("--show-keys after a lone surrogate in the decode options is refused",
           dsd_qt::session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
               && error == SessionArgsError::UnsafeOption);

    sys = usb_system();
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("--frame-log myfile") + QChar(0x00A0));
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("-F");
    QStringList args = dsd_qt::session_args_build(sys, prefs, &error);
    const QString value = QStringLiteral("myfile") + QChar(0x00A0);
    expect("a no-break space inside the source's last value stays",
           error == SessionArgsError::None && args.value(args.indexOf(QStringLiteral("--frame-log")) + 1) == value);

    prefs.extraArgs = QStringLiteral("--frame-log scanfile") + QChar(0x00A0);
    QString scanError;
    args = dsd_qt::session_args_scan_build_lists(usb_system(), QStringLiteral("851.375"),
                                                 QStringList{QStringLiteral("/lists/scan.csv")}, prefs, &scanError);
    expect("a scan keeps its extra options untrimmed, as it always has",
           scanError.isEmpty()
               && args.value(args.indexOf(QStringLiteral("--frame-log")) + 1)
                      == QStringLiteral("scanfile") + QChar(0x00A0));
}

/* Review r6: the editor's bandwidth checks read a restored decode flag as the start does (a leading no-break space
   trimmed): TETRA at App default runs at 72 kHz, and 48 kHz chosen is refused by both. */
void
test_decode_preset_read_as_the_start_reads_it(void) {
    const QString tetra = QChar(0x00A0) + QStringLiteral("-fT");
    dsd_qt::SessionArgsBuilder builder(nullptr);
    expect("App default runs TETRA at 72 kHz", builder.effectiveBandwidthKhz(tetra, QStringLiteral("usb"), -1) == 72);
    expect("the editor refuses 48 kHz", !builder.tetraRateError(tetra, QStringLiteral("usb"), 48).isEmpty());
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decodeFlag"), tetra);
    sys.insert(QStringLiteral("bandwidthKhz"), 48);
    SessionArgsError error = SessionArgsError::None;
    (void)dsd_qt::session_args_build(sys, SessionArgPrefs(), &error);
    expect("and so does the start", error == SessionArgsError::TetraRate);
}

/* Review r4: Settings' note that its extra options set the analog pause hold or pre-roll reads them as it always has,
   untrimmed: a word that starts with a no-break space is no option. */
void
test_recording_option_notes(void) {
    expect("the option itself",
           dsd_qt::session_args_extra_sets_pause_hold(QStringLiteral("--analog-record-max-gap-ms=750")));
    expect("a word that starts with a no-break space is none",
           !dsd_qt::session_args_extra_sets_pause_hold(QChar(0x00A0) + QStringLiteral("--analog-record-max-gap-ms=750"))
               && !dsd_qt::session_args_extra_sets_preroll(QChar(0x00A0)
                                                           + QStringLiteral("--analog-record-preroll-ms=300")));
}

/* Review r1 (B10 completed): a scan's target file and a Vertex keystream file named like an option are passed as
   ./name too; a vendor key's own value is passed as it is. */
void
test_every_stored_path(void) {
    QString error;
    const QStringList scan =
        dsd_qt::session_args_scan_build_lists(usb_system(), QStringLiteral("851.375"),
                                              QStringList{QStringLiteral("--print-config")}, SessionArgPrefs(), &error);
    expect("a target file named --print-config scans as ./--print-config",
           error.isEmpty()
               && scan.value(scan.indexOf(QStringLiteral("--trunk-scan")) + 1) == QStringLiteral("./--print-config"));

    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decryptionVendorArgs"),
               QStringList{QStringLiteral("--dmr-vertex-ks-csv"), QStringLiteral("--print-config")});
    SessionArgsError built = SessionArgsError::None;
    QStringList args = dsd_qt::session_args_build(sys, SessionArgPrefs(), &built);
    expect("a Vertex keystream file named like an option is ./name",
           built == SessionArgsError::None
               && args.value(args.indexOf(QStringLiteral("--dmr-vertex-ks-csv")) + 1)
                      == QStringLiteral("./--print-config"));
    const QString ep = QStringLiteral("0A1B2C3D4E5F6071 8293A4B5C6D7E8F9");
    sys.insert(QStringLiteral("decryptionVendorArgs"), QStringList{QStringLiteral("-5"), ep});
    args = dsd_qt::session_args_build(sys, SessionArgPrefs(), &built);
    expect("a vendor key's value is passed as it is",
           built == SessionArgsError::None && args.value(args.indexOf(QStringLiteral("-5")) + 1) == ep);
}

/* Issue #1037 B4 (rule Q, T5): an argument a decryption profile generated (its vendor options, its --key-profile-ref)
   that the decoder's check refuses is the profile's to mend: the build refuses it as ProfileArguments, whose sentence
   is the profile's own ("Open this decryption profile and save it again."), never the generic one and never the value.
   The same option typed in an extra-options field keeps its field and its place there. */
void
test_profile_arguments_refused(void) {
    const QString resave = QStringLiteral("Open this decryption profile and save it again.");
    const QStringList ep{QStringLiteral("-5"), QStringLiteral("0A1B2C3D4E5F6071 8293A4B5C6D7E8F9")};

    const struct {
        const char* tag;
        QStringList vendor;
        QString ref;
        QString appExtras;
        QString overrides;
    } refused[] = {
        {"a generated EP key of the wrong length",
         {QStringLiteral("-5"), QStringLiteral("0A1B2C")},
         QString(),
         QString(),
         QString()},
        {"a generated Kenwood key past 15 bits",
         {QStringLiteral("-9"), QStringLiteral("99999")},
         QString(),
         QString(),
         QString()},
        {"a generated reference that is an option", ep, QStringLiteral("--print-config"), QString(), QString()},
        {"a generated reference starting with '-'", ep, QStringLiteral("-SENTINEL"), QString(), QString()},
        {"a generated key holding U+0000",
         {QStringLiteral("-5"), QStringLiteral("0A1B") + QChar(0) + QStringLiteral("SENTINEL")},
         QString(),
         QString(),
         QString()},
        /* first in the argv: the profile's, before the same option typed in the app's arguments */
        {"a generated key before the same typed one",
         {QStringLiteral("-5"), QStringLiteral("0A1B2C")},
         QString(),
         QStringLiteral("-5 0A1B2C"),
         QString()},
        /* a generated "--" ends the decoder's options there, so a saved system's DMR channels go in before it: the
           whole run of the profile's arguments moves on by two, and its reference, now an operand, is still its own */
        {"a generated end of options before the reference",
         {QStringLiteral("--")},
         QStringLiteral("site-A_1"),
         QString(),
         QStringLiteral("/data/dmr/channels.csv")},
        /* an option inserted after the profile's arguments (a saved system's DMR channels) leaves them the profile's */
        {"a generated key whose value ends the options",
         {QStringLiteral("-5"), QStringLiteral("--")},
         QString(),
         QString(),
         QStringLiteral("/data/dmr/channels.csv")},
    };

    for (const auto& c : refused) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("decryptionVendorArgs"), c.vendor);
        if (!c.ref.isEmpty()) {
            sys.insert(QStringLiteral("decryptionProfileRef"), c.ref);
        }
        if (!c.overrides.isEmpty()) {
            sys.insert(QStringLiteral("dmrChanOverridesPath"), c.overrides);
        }
        SessionArgPrefs prefs;
        prefs.extraArgs = c.appExtras;
        SessionArgsError built = SessionArgsError::None;
        SessionArgsFault fault;
        const QStringList args = dsd_qt::session_args_build(sys, prefs, &built, nullptr, &fault);
        expect(QStringLiteral("%1: the profile's to mend (%2)").arg(QLatin1String(c.tag), fault.detail),
               args.isEmpty() && built == SessionArgsError::ProfileArguments && fault.detail.isEmpty()
                   && dsd_qt::session_args_error_text(built) == resave
                   && dsd_qt::session_args_error_code(built) == QStringLiteral("encryption"));
    }

    /* A profile's generated key files are the profile's too (append_profile_args()); the same option a source names
       itself (its legacy key file) keeps its own sentence. */
    const QString longPath = QStringLiteral("/data/") + QString(1100, QLatin1Char('a')) + QStringLiteral(".csv");
    {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("keysHexCsvPath"), longPath);
        SessionArgsError built = SessionArgsError::None;
        SessionArgsFault fault;
        const QStringList args = dsd_qt::session_args_build(sys, SessionArgPrefs(), &built, nullptr, &fault);
        expect(QStringLiteral("a profile's over-long generated key file is the profile's (%1)").arg(fault.detail),
               args.isEmpty() && built == SessionArgsError::ProfileArguments && fault.detail.isEmpty());
        sys.remove(QStringLiteral("keysHexCsvPath"));
        sys.insert(QStringLiteral("keyCsvPath"), longPath);
        sys.insert(QStringLiteral("keyCsvHex"), true);
        (void)dsd_qt::session_args_build(sys, SessionArgPrefs(), &built, nullptr, &fault);
        expect(QStringLiteral("a source's own over-long key file keeps its sentence (%1)").arg(fault.detail),
               built == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::Item
                   && fault.detail == QStringLiteral("-K path is too long"));
    }

    /* Typed by the user, the same options keep their field and their place in it. */
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decryptionVendorArgs"), ep);
    sys.insert(QStringLiteral("decryptionProfileRef"), QStringLiteral("site-A_1"));

    const struct {
        const char* tag;
        QString app;
        QString detail;
    } typed[] = {
        {"a typed EP key of the wrong length", QStringLiteral("-5 0A1B2C"),
         QStringLiteral("-5 (argument 1): must be 32 hex digits (spaces and 0x allowed)")},
        {"a typed reference that is an option", QStringLiteral("-F --key-profile-ref --print-config"),
         QStringLiteral(
             "--key-profile-ref (argument 2): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'")},
    };

    for (const auto& c : typed) {
        SessionArgPrefs prefs;
        prefs.extraArgs = c.app;
        SessionArgsError built = SessionArgsError::None;
        SessionArgsFault fault;
        (void)dsd_qt::session_args_build(sys, prefs, &built, nullptr, &fault);
        expect(QStringLiteral("%1: the field's (%2)").arg(QLatin1String(c.tag), fault.detail),
               built == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::AppExtras
                   && fault.detail == c.detail);
    }
    SessionArgsError built = SessionArgsError::None;
    expect("a sound profile builds",
           !dsd_qt::session_args_build(sys, SessionArgPrefs(), &built).isEmpty() && built == SessionArgsError::None);

    /* The start's verdict: the encryption category with the profile's sentence, as a profile that cannot be used. */
    dsd_qt::SessionArgsBuilder builder(nullptr);
    sys.insert(QStringLiteral("name"), QStringLiteral("County"));
    sys.insert(QStringLiteral("decryptionVendorArgs"), QStringList{QStringLiteral("-5"), QStringLiteral("0A1B2C")});
    const QVariantMap verdict = builder.build(sys);
    expect(QStringLiteral("the verdict names the profile (%1)").arg(verdict.value("errorText").toString()),
           !verdict.value("ok").toBool() && verdict.value("error") == QStringLiteral("encryption")
               && verdict.value("profileError") == resave && verdict.value("errorText") == resave
               && verdict.value("category") == QStringLiteral("item") && !verdict.contains(QStringLiteral("field")));
}

/* What the decoder takes still builds: a negative saved squelch, a free value that reads like an option, files to play
   after -r, a key's value; and a start the app receiver replaced is checked with its receiver last. */
void
test_still_taken(void) {
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("radioSettings"), QVariantMap{{QStringLiteral("squelch"), QStringLiteral("-60")}});
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("-r a.mbe b.mbe"));
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("--rdio-api-key --print-config");
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = dsd_qt::session_args_build(sys, prefs, &error);
    expect("valid fields build", error == SessionArgsError::None && !args.isEmpty());
    expect("and the decoder takes their argv", dsd_qt::session_args_argv_sound(args));
    expect("an unknown option is not sound", !dsd_qt::session_args_argv_sound({QStringLiteral("--bogus")}));

    prefs.appReceiver.kind = QStringLiteral("usb");
    prefs.extraArgs = QStringLiteral("--bogus");
    SessionArgsFault fault;
    (void)dsd_qt::session_args_build(usb_system(), prefs, &error, nullptr, &fault);
    expect("a replaced start's unknown app option is refused as the app's",
           error == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::AppExtras);
}

/* Review r2: an IF audio input the app's own arguments pick is the app's to mend, even when those arguments also leave
   an option without its value (the app-only extras gate would name that first). */
void
test_fixed_stream_owner(void) {
    SessionArgPrefs prefs;
    prefs.extraArgs = QChar(0x00A0) + QStringLiteral("-i ifaudio -J");
    QString message;
    const SessionArgsError error = dsd_qt::session_args_preflight_error(usb_system(), prefs, &message);
    expect("the IF input is refused", error == SessionArgsError::FixedStreamInput);
    expect("by Settings", dsd_qt::session_args_error_owner(error, usb_system(), prefs) == QStringLiteral("appExtras"));
    QVariantMap own = usb_system();
    own.insert(QStringLiteral("extraArgs"), QStringLiteral("-i ifaudio"));
    expect("the source's own pick is the item's",
           dsd_qt::session_args_error_owner(SessionArgsError::FixedStreamInput, own, prefs) == QStringLiteral("item"));
    // Review r7: the field that holds the stream the refusal names: the app's, though imported decode options pick
    // another; the source's own extra options come first.
    QVariantMap decode = usb_system();
    decode.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fs -i iqtcp:127.0.0.1:1234:240k:cs16"));
    prefs.extraArgs = QStringLiteral("-i ifaudio");
    expect("the app's stream, named first, is Settings'",
           dsd_qt::session_args_error_owner(SessionArgsError::FixedStreamInput, decode, prefs)
               == QStringLiteral("appExtras"));
    expect("the source's, read first, is the item's",
           dsd_qt::session_args_error_owner(SessionArgsError::FixedStreamInput, own, prefs) == QStringLiteral("item"));
    // A structural refusal is owned by the field its fault lies in.
    prefs.extraArgs = QStringLiteral("--bogus");
    expect("a structural refusal in Settings' arguments is Settings'",
           dsd_qt::session_args_error_owner(SessionArgsError::ExtraStructure, usb_system(), prefs)
               == QStringLiteral("appExtras"));
    QVariantMap sysBogus = usb_system();
    sysBogus.insert(QStringLiteral("extraArgs"), QStringLiteral("--bogus"));
    prefs.extraArgs.clear();
    expect("one in the source's is the item's",
           dsd_qt::session_args_error_owner(SessionArgsError::ExtraStructure, sysBogus, prefs)
               == QStringLiteral("item"));
}

/* A save judges a row as saved: the structure is the start's (with the app's extra options as they are then). */
void
test_saves_leave_it_to_the_start(void) {
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("--bogus");
    expect("a sound row saves whatever the app's arguments",
           dsd_qt::session_args_saved_row_error(usb_system(), prefs).isEmpty());
    prefs.checkStructure = false;
    SessionArgsError error = SessionArgsError::None;
    expect("an unchecked build builds", !dsd_qt::session_args_build(usb_system(), prefs, &error).isEmpty());
}

/* A scan session's argv: the app's extra options are its typed field. */
void
test_scan_build(void) {
    QVariantMap list = usb_system();
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("-J --print-config -F");
    QString error;
    SessionArgsFault fault;
    const QStringList args = dsd_qt::session_args_scan_build_lists(
        list, QStringLiteral("851.375"), QStringList{QStringLiteral("/lists/scan.csv")}, prefs, &error, false, &fault);
    expect("a scan with the app's refused arguments builds nothing", args.isEmpty());
    expect("their field", fault.field == SessionArgsField::AppExtras);
    expect(QStringLiteral("and the sentence the card shows (%1)").arg(error),
           error == dsd_qt::session_args_structure_text(fault, QString(), true)
               && error.startsWith(QLatin1String("The Extra decoder arguments in Settings were refused: -J needs")));
    prefs.extraArgs = QStringLiteral("-F");
    const QStringList held = dsd_qt::session_args_with_scan_hold(
        dsd_qt::session_args_scan_build_lists(list, QStringLiteral("851.375"),
                                              QStringList{QStringLiteral("/lists/scan.csv")}, prefs, &error),
        QStringLiteral("--print-config"));
    expect("a held scan's argv, the hold an option-shaped id, is sound",
           !held.isEmpty() && dsd_qt::session_args_argv_sound(held));
}

/* The QML-facing verdict: the code, who mends it, the field, the card's sentence and the one without its instruction;
   a refused start asks no recording folder and never reaches the host. */
void
test_builder_verdict(void) {
    class Sessions : public dsd_qt::RecordingSessions {
      public:
        int begun = 0;

        QString
        beginSession(const QString&, const QString&, const QString&) override {
            ++begun;
            return QStringLiteral("/recordings/folder");
        }

        void
        endSession() override {}
    } sessions;

    class Host : public dsd_qt::DecoderHost {
      public:
        int started = 0;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList&) override {
            ++started;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::AppPrefs appPrefs;
    dsd_qt::SessionArgsBuilder builder(&appPrefs);
    builder.setRecordingSessions(&sessions);
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("name"), QStringLiteral("County"));
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("--bogus"));
    QVariantMap verdict = builder.build(sys, QStringLiteral("saved"));
    expect("the source's field: the item mends it",
           !verdict.value("ok").toBool() && verdict.value("error") == QStringLiteral("extra-structure")
               && verdict.value("category") == QStringLiteral("item")
               && verdict.value("field") == QStringLiteral("systemExtras")
               && verdict.value("code") == QStringLiteral("extra-structure")
               && verdict.value("detail") == QStringLiteral("Unrecognized option (argument 1)"));
    expect(QStringLiteral("the card's sentence (%1)").arg(verdict.value("errorText").toString()),
           verdict.value("errorText").toString()
               == QStringLiteral("“County” has Extra decoder arguments the decoder refuses: Unrecognized "
                                 "option (argument 1). Edit the source to correct them."));
    expect("the switch's sentence has no instruction",
           verdict.value("shortText").toString()
               == QStringLiteral("“County” has Extra decoder arguments the decoder refuses: Unrecognized "
                                 "option (argument 1)."));
    const QVariantMap started = builder.start(sys, &host, QStringLiteral("saved"));
    expect("a refused start asks no folder and no host",
           !started.value("started").toBool() && sessions.begun == 0 && host.started == 0);
    expect("roaming's check says why", !builder.startRefusalText(sys, QStringLiteral("saved")).isEmpty());

    sys.remove(QStringLiteral("extraArgs"));
    appPrefs.setExtraArgs(QStringLiteral("--frame-log --print-config"));
    verdict = builder.build(sys);
    expect("the app's field: Settings mends it",
           verdict.value("category") == QStringLiteral("appExtras")
               && verdict.value("field") == QStringLiteral("appExtras")
               && verdict.value("errorText").toString().endsWith(QLatin1String("Edit them, then tap Retry.")));
    dsd_qt::use_computer_words();
    expect("a desktop window's button is clicked",
           builder.build(sys).value("errorText").toString().endsWith(QLatin1String("Edit them, then click Retry.")));
    dsd_qt::use_computer_words(false);
    appPrefs.setExtraArgs(QString());
    expect("a sound start builds", builder.build(sys, QStringLiteral("saved")).value("ok").toBool());
    expect("and has no refusal", builder.startRefusalText(sys, QStringLiteral("saved")).isEmpty());
}

/* The in-memory check judges the argv the start will hand the host: a saved system's DMR channels file and the recording
   folder are named in it, and nothing is written for them: no channels file, no recording session. */
void
test_candidate_names_what_the_start_writes(void) {
    class Sessions : public dsd_qt::RecordingSessions {
      public:
        int begun = 0;

        QString
        beginSession(const QString&, const QString&, const QString&) override {
            ++begun;
            return QStringLiteral("/recordings/folder");
        }

        void
        endSession() override {}
    } sessions;

    dsd_qt::SavedSystemsModel systems;
    while (systems.count() > 0 && systems.remove(0)) {}
    QVariantMap saved = usb_system();
    saved.insert(QStringLiteral("name"), QStringLiteral("Tier III"));
    saved.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fs"));
    saved.insert(QStringLiteral("trunking"), true);
    saved.insert(QStringLiteral("dmrChannels"),
                 QVariantList{QVariantMap{{QStringLiteral("lpcn"), 40}, {QStringLiteral("hz"), 451137500}}});
    expect("a saved Tier III system", systems.add(saved));
    const QVariantMap sys = systems.get(0);
    const QString uid = sys.value(QStringLiteral("uid")).toString();
    const QString file = dsd_qt::SavedSystemsModel::dmrChannelsFilePath(uid);
    QFile::remove(file);
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    builder.setRecordingSessions(&sessions);
    const QStringList args = builder.startCandidate(sys, QStringLiteral("saved"));
    expect("the channels file is named", args.value(args.indexOf(QStringLiteral("--dmr-chan-overrides")) + 1) == file);
    expect("and the recording folder and its journal",
           args.contains(QStringLiteral("-7")) && args.contains(QStringLiteral("--wav-journal")));
    expect("nothing is written: no channels file", !QFile::exists(file));
    expect("and no recording session", sessions.begun == 0);
    expect("Explore names no channels file",
           !builder.startCandidate(sys, QStringLiteral("explore")).contains(QStringLiteral("--dmr-chan-overrides")));
    while (systems.count() > 0 && systems.remove(0)) {}
}

} // namespace

int
session_args_structure_tests(void) {
    test_refused_fields();
    test_no_argument_text();
    test_one_tokenization();
    test_stored_paths();
    test_gates_read_what_the_argv_carries();
    test_every_stored_path();
    test_profile_arguments_refused();
    test_recording_option_notes();
    test_decode_preset_read_as_the_start_reads_it();
    test_still_taken();
    test_saves_leave_it_to_the_start();
    test_fixed_stream_owner();
    test_scan_build();
    test_builder_verdict();
    test_candidate_names_what_the_start_writes();
    return g_failures;
}
