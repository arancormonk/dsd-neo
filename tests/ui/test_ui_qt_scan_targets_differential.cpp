// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds the session plan's file of scan targets and its table of protocols to the window's own.
 *
 * Each scan list goes to scan_list_targets() and, read by scan_targets_input(), to build_scan_targets(), and everything
 * the two give is compared. Nothing here says what a result should be: APP_CONTROL_SCAN_TARGETS does. First come the
 * lists a rule is known to turn on, alone and in pairs, then a value of each type in each field, then random ones, which
 * are the same on every run and every platform.
 */

#include <QByteArray>
#include <QChar>
#include <QDebug>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantHash>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>

#include "known_answers.h"
#include "scan_list_targets.h"
#include "scan_protocol_catalog.h"
#include "session_input_qt.h"

namespace {

using dsd_qt::to_qstring;
using dsd_qt::to_text;
using dsd_session::MessageId;

/* The sentences the plan has given. */
QSet<int> g_sentences;
/* How many lists were compared, and how many of them had a file. */
int g_compared = 0;
int g_written = 0;
/* What the window has given since the last test. */
QStringList g_answers;

/* @p text with each character that does not print as its number. */
QByteArray
printable(const QString& text) {
    QString out;
    for (const QChar c : text) {
        out += c.unicode() >= 0x20 && c.unicode() < 0x7F
                   ? QString(c)
                   : QStringLiteral("<%1>").arg(static_cast<int>(c.unicode()), 4, 16, QLatin1Char('0'));
    }
    return out.toLatin1();
}

[[noreturn]] void
fail(int line, const QString& subject) {
    DSD_FPRINTF(stderr, "scan targets differ at line %d: %s\n", line, printable(subject).constData());
    std::abort();
}

void
expect(bool condition, int line, const QString& subject) {
    if (!condition) {
        fail(line, subject);
    }
}

/* ---- One list for both ---- */

struct ScanCase {
    QVariantMap list;
    QVariantList systems;
};

QString
written_out(const ScanCase& scan) {
    QString out;
    QDebug(&out) << scan.list << "/ systems" << scan.systems;
    return out;
}

QString
shown(const dsd_session::ScanNote& note) {
    const MessageId id = note.message.id;
    if (id == MessageId::None) {
        return {};
    }
    g_sentences.insert(static_cast<int>(id));
    const QString text = to_qstring(dsd_session::message_text(dsd_session::message_source(id), note.message.args));
    return note.name.present ? to_qstring(note.name.text) + QStringLiteral(": ") + text : text;
}

/* Whether a target the engine gets is TETRA DMO, as ScanListStarter::hasTetraTargets() asks it. */
bool
live_tetra(const ScanCase& scan) {
    const QVariantList entries = scan.list.value("entries").toList();
    return std::any_of(entries.cbegin(), entries.cend(), [&scan](const QVariant& value) {
        const QVariantMap entry = value.toMap();
        const auto system = std::find_if(scan.systems.cbegin(), scan.systems.cend(), [&entry](const QVariant& row) {
            return row.toMap().value("uid") == entry.value("systemUid");
        });
        const QString flag = system == scan.systems.cend() ? QString() : system->toMap().value("decodeFlag").toString();
        const dsd_qt::ScanProtocol* protocol = dsd_qt::scan_list_entry_protocol(entry, flag);
        return entry.value("enabled", true).toBool() && protocol != nullptr
               && QLatin1String(protocol->id) == QLatin1String("tetra_dmo");
    });
}

/* Everything @p live says on one line, a line feed as "|". */
QString
answer_of(const dsd_qt::ScanListTargets& live) {
    const QString warnings =
        live.warnings.isEmpty() ? QString() : QStringLiteral(" / warns ") + known_answers::line_of(live.warnings);
    if (!live.ok) {
        return live.error + warnings;
    }
    const QString file = QString::fromUtf8(live.csv);
    QString line =
        file.mid(file.indexOf(QLatin1Char('\n')) + 1).replace(QLatin1Char('\n'), QLatin1Char('|')) + warnings;
    line += QStringLiteral(" / files ") + known_answers::line_of(live.paths);
    line += QStringLiteral(" / first ") + live.firstFreqMhz + QStringLiteral(" of");
    for (const quint32 hz : live.targetHz) {
        line += QLatin1Char(' ') + QString::number(hz);
    }
    return line;
}

/* The first thing in which two results that have a file differ; empty for none. */
QString
file_difference(const dsd_qt::ScanListTargets& live, const dsd_session::BuiltScanTargets& next) {
    QStringList paths;
    std::transform(next.paths.begin(), next.paths.end(), std::back_inserter(paths), to_qstring);
    if (live.paths != paths) {
        return QStringLiteral("paths");
    }
    if (live.firstFreqMhz != to_qstring(next.first_freq_mhz)) {
        return QStringLiteral("first frequency");
    }
    return live.targetHz == QList<quint32>(next.target_hz.begin(), next.target_hz.end())
                   && static_cast<std::size_t>(live.targetCount) == next.target_hz.size()
               ? QString()
               : QStringLiteral("frequencies");
}

/* The same for any two. */
QString
difference(const ScanCase& scan) {
    const dsd_qt::ScanListTargets live = dsd_qt::scan_list_targets(scan.list, scan.systems);
    const dsd_session::ScanTargetsInput input = dsd_qt::scan_targets_input(scan.list, scan.systems);
    const dsd_session::BuiltScanTargets next = dsd_session::build_scan_targets(input);
    ++g_compared;
    g_answers << answer_of(live);

    if (dsd_qt::scan_list_settings_error(scan.list)
        != QString::fromUtf8(dsd_session::message_source(dsd_session::scan_list_error(input)))) {
        return QStringLiteral("settings");
    }
    const QString refusal = shown(next.refusal);
    if (live.error != refusal || live.ok != refusal.isEmpty()) {
        return QStringLiteral("refusal \"%1\", \"%2\"").arg(live.error, refusal);
    }
    QStringList warnings;
    std::transform(next.warnings.begin(), next.warnings.end(), std::back_inserter(warnings), shown);
    if (live.warnings != warnings) {
        return QStringLiteral("warnings");
    }
    if (live.csv.toStdString() != next.csv) {
        return QStringLiteral("file ") + QString::fromUtf8(live.csv) + QStringLiteral(" / ")
               + QString::fromStdString(next.csv);
    }
    if (!live.ok) {
        return next.paths.empty() && next.first_freq_mhz.empty() && next.target_hz.empty() && !next.tetra
                   ? QString()
                   : QStringLiteral("something beside a refusal");
    }
    ++g_written;
    if (live_tetra(scan) != next.tetra) {
        return QStringLiteral("TETRA");
    }
    return file_difference(live, next);
}

void
compare(const ScanCase& scan, int line) {
    const QString differs = difference(scan);
    if (!differs.isEmpty()) {
        fail(line, differs + QStringLiteral(" in ") + written_out(scan));
    }
}

#define compare_scan(...) compare(__VA_ARGS__, __LINE__)

/* ---- Known lists ---- */

/* Fields of the list, its one entry and the system the entry names. */
struct Change {
    QVariantMap list;
    QVariantMap entry;
    QVariantMap system;
};

Change
of_system(const QVariantMap& fields) {
    return {{}, {}, fields};
}

Change
of_entry(const QVariantMap& fields) {
    return {{}, fields, {}};
}

void
put(QVariantMap* map, const QVariantMap& fields) {
    for (auto it = fields.cbegin(); it != fields.cend(); ++it) {
        map->insert(it.key(), it.value());
    }
}

Change
with(Change first, const Change& second) {
    put(&first.list, second.list);
    put(&first.entry, second.entry);
    put(&first.system, second.system);
    return first;
}

/* A list with nothing wrong but what @p change puts in, its entry a saved system. */
ScanCase
scan_of(const Change& change) {
    QVariantMap list{{"sourceType", "usb"}};
    QVariantMap entry{{"uid", "a1"}, {"kind", "system"}, {"systemUid", "s1"}};
    QVariantMap system{{"uid", "s1"}, {"name", "Site %1"}, {"decodeFlag", "-ft"}, {"freqMhz", "155.5"}};
    put(&list, change.list);
    put(&entry, change.entry);
    put(&system, change.system);
    if (!list.contains("entries")) {
        list.insert("entries", QVariantList{entry});
    }
    return {list, {system}};
}

/* The same with a frequency entry, which has the system's fields itself. */
ScanCase
frequency_scan_of(const Change& change, const QString& protocol) {
    ScanCase scan = scan_of(change);
    QVariantMap entry = scan.systems.at(0).toMap();
    put(&entry, {{"uid", "f1"}, {"kind", "freq"}, {"protocol", protocol}});
    put(&entry, change.entry);
    scan.list.insert("entries", change.list.value("entries", QVariantList{entry}));
    return scan;
}

/* Made-up keys: 10, 32 and 64 digits. */
const char* const kKey10 = "0A0A0B0B0C";
const char* const kKey32 = "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D";
const char* const kKey64 = "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D";

QVariantMap
key(const char* type, const QString& value) {
    return {{"encKeyType", type}, {"encKeyValue", value}};
}

/* The fields that name a file, "srcCsvPath" last. */
const QStringList&
path_fields() {
    static const QStringList fields{"chanCsvPath",    "groupCsvPath",   "p25BandplanCsvPath", "keyCsvPath",
                                    "keysHexCsvPath", "keysDecCsvPath", "dmrTgKeyCsvPath",    "srcCsvPath"};
    return fields;
}

/* What each rule of the writer turns on, in the order it asks. Each of them alone and every pair of them is compared. */
QList<Change>
rule_changes() {
    return {
        {{{"sourceType", "udp"}}, {}, {}},
        {{{"defaultDwellMs", 249}}, {}, {}},
        {{{"defaultHoldMs", 600001}}, {}, {}},
        {{{"groupCsvPath", "a,b.csv"}}, {}, {}},
        {{{"groupCsvPath", "/lists/g.csv"}, {"srcCsvPath", "/lists/s.csv"}}, {}, {}},
        of_entry({{"enabled", false}}),
        of_entry({{"kind", "group"}}),
        of_entry({{"systemUid", "gone"}}),
        of_system({{"decodeFlag", "-fp"}}),
        of_system({{"decodeFlag", " -mq \t -^ "}}),
        of_system({{"extraArgs", "-v"}}),
        of_system({{"extraArgs", "--nfm-bandwidth-hz 12500"}}),
        of_system({{"extraArgs", " --am-bandwidth-hz=8000 "}}),
        of_system({{"radioSettings", QVariantMap{{"other", 1}}}}),
        of_system({{"radioSettings", QVariantMap{{"modulation", 2}}}}),
        of_system({{"radioSettings", QVariantMap{{"squelch", "-60.4"}}}}),
        of_system({{"radioSettings", QVariantMap{{"squelch", "noise+12"}}}}),
        of_system({{"trunking", true}}),
        of_system({{"freqMhz", "0"}}),
        of_entry({{"uid", "a 1"}}),
        of_system({{"chanCsvPath", "/files/c.csv"}}),
        of_system({{"p25BandplanCsvPath", "/files/b.csv"}}),
        of_system({{"groupCsvPath", "-g h.csv"}}),
        of_system({{"groupCsvPath", "g\"h.csv"}}),
        of_system({{"srcCsvPath", "/files/names.csv"}}),
        of_system({{"decryptionProtocol", "p25"}, {"decryptionProfileRef", "ref-1"}}),
        of_system({{"decryptionSelectionMode", "vendor"}}),
        of_system(key("basic", "7")),
        of_system(key("hex", kKey64)),
        of_system(key("rc4", "0a:0a 0B")),
        of_system(key("scrambler", "17")),
        of_system(key("m17Aes", kKey32)),
        of_system({{"encKeyValue", "77"}}),
        of_system({{"keyCsvPath", "/files/k.csv"}}),
        of_system({{"keysHexCsvPath", "/files/h.csv"}}),
        of_system({{"keysDecCsvPath", "/files/d.csv"}, {"keyCsvHex", true}}),
        of_system({{"dmrTgKeyCsvPath", "/files/m.csv"}}),
        of_system({{"encForceKey", 1}}),
        of_system({{"encForceKey", 2}}),
        of_system({{"encForceKey", 3}}),
        of_system({{"decryptionForce", 0}}),
        of_system({{"decryptionForce", 33}}),
        of_system({{"decryptionClearKeys", true}, {"dmrTgKeyClear", true}}),
        of_entry({{"dwellMs", 100}}),
        of_entry({{"dwellMs", 2500}, {"holdMs", "+900"}}),
        of_entry({{"modulation", "gfsk"}}),
        of_entry({{"modulation", "fm"}}),
        of_entry({{"gainDb", 50}}),
        of_entry({{"gainDb", 0}}),
        of_system({{"gainDb", -2}}),
        of_system({{"gainDb", 49}}),
        of_entry({{"decryptionConfiguration",
                   QVariantMap{
                       {"encKeyType", ""}, {"encKeyValue", ""}, {"keyCsvPath", ""}, {"decryptionClearKeys", true}}}}),
    };
}

QStringList
protocol_ids() {
    QStringList ids;
    for (const dsd_qt::ScanProtocol& protocol : dsd_qt::scan_protocols()) {
        ids << QString::fromLatin1(protocol.id);
    }
    return ids;
}

QStringList
protocol_flags() {
    QStringList flags;
    for (const dsd_qt::ScanProtocol& protocol : dsd_qt::scan_protocols()) {
        flags << QString::fromLatin1(protocol.decodeFlag);
    }
    return flags;
}

/* @p change on a system of every protocol, trunked and not, and on a frequency entry of each. */
void
compare_everywhere(const Change& change, int line) {
    for (const QString& flag : protocol_flags()) {
        for (const bool trunk : {false, true}) {
            compare(scan_of(with(of_system({{"decodeFlag", flag}, {"trunking", trunk}}), change)), line);
        }
    }
    for (const QString& id : protocol_ids()) {
        compare(frequency_scan_of(change, id), line);
    }
}

#define compare_changes(...) compare_everywhere(__VA_ARGS__, __LINE__)

void
test_rules_alone_and_in_pairs() {
    static const char* const kOthers[] = {"-fs", "-fm", "-fz", "-fA"};
    const QList<Change> changes = rule_changes();
    unsigned pair = 0;
    compare_changes({});
    for (const Change& first : changes) {
        compare_changes(first);
        /* Where two set one field, the second counts, and the other order is a pair of its own. */
        for (const Change& second : changes) {
            for (const char* flag : {"-ft", kOthers[pair++ % 4]}) {
                compare_scan(scan_of(with(with(of_system({{"decodeFlag", flag}}), first), second)));
            }
        }
        ++pair; /* So that a change meets every flag. */
    }
}

/* The same on a system of every protocol that takes keys, on M17 and on one that has none. */
void
compare_keyed(const Change& change, int line) {
    for (const char* flag : {"-ft", "-fs", "-fn", "-fm", "-fz", "-fy"}) {
        compare(scan_of(with(of_system({{"decodeFlag", flag}}), change)), line);
    }
}

#define compare_keys(...) compare_keyed(__VA_ARGS__, __LINE__)

/* What each text rule turns on, field by field. */
void
test_texts() {
    const QString half = QStringLiteral("a,b") + QChar(0xD800) + QStringLiteral(".csv");
    const QString marked = QChar(0xFEFF) + QStringLiteral("a.csv");
    const QStringList paths{"-a.csv",
                            "./-a.csv",
                            "a b.csv",
                            "a,b.csv",
                            "a\"b.csv",
                            "a\nb.csv",
                            "a\rb.csv",
                            "a.csv\n",
                            "\"\"",
                            "a%1.csv",
                            half,
                            marked,
                            QStringLiteral("a\0b"),
                            "\u00E9\u4E2D.csv",
                            " "};
    for (const QString& path : paths) {
        for (const QString& field : path_fields()) {
            compare_changes(of_system({{field, path}}));
            compare_changes(of_system({{field, path}, {"trunking", true}, {"keyCsvHex", true}}));
        }
        compare_changes({{{"groupCsvPath", path}}, {}, {}});
        compare_changes({{{"srcCsvPath", path}}, {}, {{"srcCsvPath", path}}});
    }
    const QStringList names{"",
                            "  ",
                            " Site ",
                            "a,b",
                            "\"a\"",
                            "a\r\nb",
                            "\n",
                            QString(QChar(0xFEFF)),
                            "\u3000x\u3000",
                            "Site %1 %2",
                            "caf\u00E9",
                            QString(QChar(0xD800)),
                            QString(QChar(0xFEFF)) + QStringLiteral("Site"),
                            QStringLiteral("a\0b"),
                            "Site: x"};
    for (const QString& name : names) {
        /* With a warning, a refusal and neither. */
        compare_changes(of_system({{"name", name}}));
        compare_changes(of_system({{"name", name}, {"srcCsvPath", "/files/names.csv"}}));
        compare_changes(of_system({{"name", name}, {"encForceKey", 9}}));
    }
    const QString long_id(63, QLatin1Char('x'));
    for (const QString& id :
         {QString(), QStringLiteral("a_-9Z"), long_id, long_id + QStringLiteral("x"), long_id + QStringLiteral("\n"),
          QStringLiteral("a\n"), QStringLiteral("a\n\n"), QStringLiteral("\n"), QStringLiteral("a\r\n"),
          QStringLiteral("a\nb"), QStringLiteral("a,b"), QStringLiteral("\u00E9"), QStringLiteral("a") + QChar(0xD800),
          QChar(0xFEFF) + QStringLiteral("a")}) {
        compare_scan(scan_of(of_entry({{"uid", id}})));
        compare_scan(frequency_scan_of(of_entry({{"uid", id}}), "p25"));
    }
}

void
test_numbers() {
    for (const char* mhz : {"",
                            "0",
                            "155.5",
                            " +155.50 ",
                            "1.555e2",
                            "155,5",
                            "0x10",
                            "-1",
                            "0.0000005",
                            "0.00000049",
                            "0.0000009",
                            "0.000001",
                            "0.0000014",
                            "0.0000015",
                            "4294.967295",
                            "4294.9672954",
                            "4294.9672951",
                            "4294.9672956",
                            "4294.967296",
                            "155.5M",
                            "1e400",
                            "1e-400",
                            "inf",
                            "nan",
                            "851.0124995",
                            "851.0125005",
                            "\u00A0155.5\u3000",
                            "155.8407754999999999",
                            ".5",
                            "5."}) {
        compare_changes(of_system({{"freqMhz", QString::fromUtf8(mhz)}}));
    }
    for (const QVariant& ms : {QVariant(1), QVariant(249), QVariant(250), QVariant(600000), QVariant(600001),
                               QVariant(-250), QVariant(" 300 "), QVariant("3e2"), QVariant(4294967596LL),
                               QVariant(300.0), QVariant(300.5), QVariant(600000.0)}) {
        compare_scan(scan_of(of_entry({{"dwellMs", ms}})));
        compare_scan(scan_of(of_entry({{"holdMs", ms}})));
        compare_scan(scan_of({{{"defaultDwellMs", ms}}, {}, {}}));
        compare_scan(scan_of({{{"defaultHoldMs", ms}}, {}, {}}));
    }
    const QVariantList gains{-2, -1, 0, 1, 49, 50, "7", "-1", "", 5.5, 4294967301LL};
    for (const QVariant& own : gains) {
        for (const QVariant& system : gains) {
            compare_scan(scan_of({{}, {{"gainDb", own}}, {{"gainDb", system}}}));
        }
    }
}

const QStringList&
squelches() {
    static const QStringList known{"",     "off",   "0",        "-0",      "-60",      "-60.4", "-60.5",   "-60.0001",
                                   "-0.2", "-0.6",  "-119.6",   "-120",    "-130",     "0.001", "0.5",     "1",
                                   "2",    "auto",  "auto+3",   "auto+30", "auto+31",  "noise", "noise+3", "noise+30",
                                   "AUTO", "off\n", "auto+9\n", "1e-12",   "noise+10", " off"};
    return known;
}

void
test_modes_and_radio_settings() {
    for (const QString& squelch : squelches()) {
        compare_changes(of_system({{"radioSettings", QVariantMap{{"squelch", squelch}}}}));
    }
    for (const QVariant& modulation :
         {QVariant(0), QVariant("1"), QVariant(2.0), QVariant(3), QVariant(true), QVariant(QUrl("2")), QVariant()}) {
        for (const char* own : {"", "c4fm", "cqpsk", "gfsk", "C4FM"}) {
            compare_changes({{}, {{"modulation", own}}, {{"radioSettings", QVariantMap{{"modulation", modulation}}}}});
        }
    }
    for (const char* flag : {"", "-fa", "-f1", "-f2", "-mq", "-^", "-ft -^", "-mq  -^", "-^ -ft", "-^\t-mq", "-ft -mq",
                             "-ft -ft", "-fT ", "\u00A0-fM", "-FT", "-fs -^", "-fA -v", "-ft\n", "-f1 -^"}) {
        for (const bool trunk : {false, true}) {
            const QVariantMap fields{{"decodeFlag", QString::fromUtf8(flag)}, {"trunking", trunk}};
            compare_scan(scan_of(of_system(fields)));
            compare_scan(scan_of(with(of_system(fields), of_system({{"p25BandplanCsvPath", "b.csv"}}))));
            compare_scan(scan_of(with(of_system(fields), of_system({{"chanCsvPath", "c.csv"}}))));
        }
    }
    for (const char* id : {"", "P25", "tetra-dmo", "nxdn96", "edacs"}) {
        compare_scan(frequency_scan_of({}, id));
    }
}

const QStringList&
width_options() {
    static const QStringList known{"",
                                   " \t",
                                   "--nfm-bandwidth-hz 12500",
                                   "--nfm-bandwidth-hz=12500",
                                   "--am-bandwidth-hz 6000",
                                   "--am-bandwidth-hz=6000",
                                   "--nfm-bandwidth-hz",
                                   "--am-bandwidth-hz",
                                   "--nfm-bandwidth-hz=",
                                   "--nfm-bandwidth-hz 0",
                                   "--nfm-bandwidth-hz 1",
                                   "--am-bandwidth-hz 99999",
                                   "--nfm-bandwidth-hz 012500",
                                   "--nfm-bandwidth-hz 0000012500",
                                   "--nfm-bandwidth-hz +12500",
                                   "--nfm-bandwidth-hz \"12500\"",
                                   "--nfm-bandwidth-hz 12500 -v",
                                   "-v --nfm-bandwidth-hz 12500",
                                   "--nfm-bandwidth-hz 12500 --nfm-bandwidth-hz=25000",
                                   "--nfm-bandwidth-hz=12500 --nfm-bandwidth-hz 25000",
                                   "--nfm-bandwidth-hz --nfm-bandwidth-hz 12500",
                                   "--nfm-bandwidth-hz 12500 --am-bandwidth-hz 6000",
                                   "--nfm-bandwidth-hz\n12500",
                                   "--nfm-bandwidth-hz\u00A012500",
                                   "\u3000--nfm-bandwidth-hz 12500",
                                   "\u3000",
                                   "--nfm-bandwidth-hzz 12500",
                                   "--nfm-bandwidth-hz= 12500",
                                   QStringLiteral("--nfm-bandwidth-hz=12500 ") + QChar(0xD800),
                                   QStringLiteral("--nfm-bandwidth-hz 12500") + QChar(0xDC00)};
    return known;
}

void
compare_width_options(const QString& options) {
    for (const int kind : {static_cast<int>(DSD_ANALOG_DEMOD_FM), static_cast<int>(DSD_ANALOG_DEMOD_AM), -1, 7}) {
        const QString subject = QStringLiteral("width %1 in ").arg(kind) + options;
        qsizetype live_words = -1;
        std::size_t next_words = 0;
        const auto live = dsd_qt::scan_list_width_options(options, kind, &live_words);
        const auto next = dsd_session::analog_width_options(to_text(options), kind, &next_words);
        expect(static_cast<std::size_t>(live_words) == next_words, __LINE__, subject);
        expect(static_cast<std::size_t>(live.size()) == next.size(), __LINE__, subject);
        QString answer = QString::number(live_words) + QLatin1Char(':');
        for (const auto& found : live) {
            answer += QStringLiteral(" %1 in %2").arg(found.hz).arg(found.tokens);
        }
        g_answers << answer + QStringLiteral(" -> %1").arg(dsd_qt::scan_list_saved_system_width_hz(options, kind));
        for (std::size_t i = 0; i < next.size(); ++i) {
            const auto& own = live.at(static_cast<qsizetype>(i));
            expect(own.hz == next[i].hz && static_cast<std::size_t>(own.tokens) == next[i].words, __LINE__, subject);
        }
        expect(dsd_session::analog_width_options(to_text(options), kind, nullptr).size() == next.size(), __LINE__,
               subject);
        expect(dsd_qt::scan_list_saved_system_width_hz(options, kind)
                   == dsd_session::saved_analog_width_hz(to_text(options), kind),
               __LINE__, subject);
    }
}

void
test_analog_widths() {
    for (const QString& options : width_options()) {
        compare_width_options(options);
        compare_changes(of_system({{"extraArgs", options}}));
    }
    for (int hz = 0; hz < 40000; hz += 250) {
        compare_width_options(QStringLiteral("--nfm-bandwidth-hz=%1").arg(hz));
        compare_width_options(QStringLiteral("--am-bandwidth-hz %1").arg(hz));
    }
}

void
test_keys() {
    const QStringList types{"", "basic", "hex", "rc4", "scrambler", "m17Scrambler", "m17Aes", "Hex", "aes"};
    const QStringList values{"",
                             "0",
                             "255",
                             "256",
                             " 7 ",
                             "+7",
                             "32767",
                             "32768",
                             "0001",
                             "0000",
                             kKey10,
                             kKey32,
                             kKey64,
                             "0x0A0A0B0B0C",
                             "0a-0a:0b 0b\u00A00c",
                             "0A0A0B0B0",
                             "0A0A0B0B\uFB00",
                             "0A0A0B0B0\u00DF",
                             QStringLiteral("0A") + QChar(0xD800)};
    for (const QString& type : types) {
        for (const QString& value : values) {
            compare_keys(of_system({{"encKeyType", type}, {"encKeyValue", value}}));
            compare_keys(
                of_entry({{"decryptionConfiguration", QVariantMap{{"encKeyType", type}, {"encKeyValue", value}}}}));
        }
        for (const char* file : {"keyCsvPath", "keysHexCsvPath", "keysDecCsvPath", "dmrTgKeyCsvPath"}) {
            compare_keys(of_system({{"encKeyType", type}, {"encKeyValue", kKey64}, {file, "k.csv"}}));
        }
    }
    const QVariantList forcings{-1, 0, 1, 2, 3, 33, 255, 0x21, 4294967297LL, "1", "x", QVariant()};
    for (const QVariant& own : forcings) {
        for (const QVariant& profile : forcings) {
            compare_keys(of_system({{"encForceKey", own}, {"decryptionForce", profile}}));
        }
        compare_keys(of_system({{"encForceKey", own}}));
        compare_keys(of_system({{"decryptionForce", own}}));
    }
    for (const char* protocol : {"", "p25", "dmr", "nxdn", "dpmr", "m17", "mixed", "dstar"}) {
        for (const bool legacy : {false, true}) {
            for (const char* mode : {"", "direct", "managed", "vendor", "Vendor"}) {
                compare_keys(of_system({{"decryptionProtocol", protocol},
                                        {"decryptionLegacy", legacy},
                                        {"decryptionSelectionMode", mode}}));
            }
        }
    }
    compare_keys(of_system({{"decryptionProfileRef", "ref 1"},
                            {"keysHexCsvPath", "h.csv"},
                            {"keysDecCsvPath", "d.csv"},
                            {"groupCsvPath", "g.csv"},
                            {"dmrTgKeyClear", true},
                            {"decryptionClearKeys", true}}));
}

/* ---- Lists with more than one entry ---- */

/* @p entries over three systems: P25, DMR and one without a name. */
ScanCase
scan_with(const QVariantList& entries, const QVariantMap& changes = {}) {
    QVariantMap list{{"sourceType", "rtltcp"}, {"entries", entries}};
    put(&list, changes);
    return {list,
            {QVariantMap{{"uid", "p"}, {"name", "One"}, {"decodeFlag", "-ft"}, {"freqMhz", "155.5"}, {"gainDb", 9}},
             QVariantMap{{"uid", "d"},
                         {"name", "Two"},
                         {"decodeFlag", "-fs"},
                         {"freqMhz", "155.50"},
                         {"srcCsvPath", "names.csv"},
                         {"groupCsvPath", "g.csv"},
                         {"keysHexCsvPath", "g.csv"},
                         {"encForceKey", 1},
                         {"radioSettings", QVariantMap{{"squelch", "-50.3"}}}},
             QVariantMap{{"uid", 5}, {"decodeFlag", "-fM"}, {"freqMhz", "118.1"}},
             QVariantMap{{"uid", "p"}, {"name", "Second of its id"}, {"decodeFlag", "-fT"}, {"freqMhz", "390"}},
             QVariantMap{{"name", "Without an id"}, {"decodeFlag", "-fz"}, {"freqMhz", "145"}},
             QVariantMap{{"uid", "empty"}}, QVariant(7)}};
}

QVariantMap
entry_of(const char* id, const QVariant& system) {
    return {{"uid", id}, {"kind", "system"}, {"systemUid", system}};
}

QVariantMap
frequency_of(const char* id, const char* protocol, const char* mhz) {
    return {{"uid", id}, {"kind", "freq"}, {"protocol", protocol}, {"freqMhz", mhz}};
}

void
test_several_entries() {
    QVariantMap off = entry_of("a", "p");
    off.insert("enabled", false);
    QVariantMap broken = entry_of("b", "p");
    broken.insert("gainDb", 99);
    const QVariantMap without_id{{"uid", "n"}, {"kind", "system"}};
    const QVariantList all{entry_of("a", "p"),
                           entry_of("b", "d"),
                           entry_of("c", 5),
                           entry_of("c", "5"),
                           entry_of("e", "empty"),
                           entry_of("e", "gone"),
                           without_id,
                           off,
                           broken,
                           frequency_of("a", "p25", "155.500"),
                           frequency_of("a b", "p25", "155.5"),
                           frequency_of("f", "dmr", "155.5000001"),
                           frequency_of("g", "tetra_dmo", "390.1"),
                           frequency_of("h", "tetra_dmo", "x"),
                           frequency_of("i", "", "390.2"),
                           QVariantMap{},
                           QVariant("text"),
                           QVariant()};
    compare_scan(scan_with({}));
    for (const QVariant& first : all) {
        for (const QVariant& second : all) {
            compare_scan(scan_with({first, second}));
            compare_scan(scan_with({first, second}, {{"srcCsvPath", "names.csv"}, {"groupCsvPath", "g.csv"}}));
            compare_scan(scan_with({first, off, entry_of("z", "d"), second}));
        }
    }
    ScanCase none = scan_with(all);
    none.systems.clear();
    compare_scan(none);
}

/* ---- Every field with a value of every type ---- */

QVariantList
typed_values() {
    return {QVariant(),
            QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>()),
            true,
            false,
            0,
            1,
            -1,
            300,
            QVariant::fromValue(static_cast<short>(300)),
            300U,
            4294967596LL,
            std::numeric_limits<qulonglong>::max(),
            0.6, // not 0.4, which one Qt version takes for "no" and another for "yes"
            1.0,
            155.5,
            155.5F,
            std::numeric_limits<double>::infinity(),
            "",
            "0",
            "false",
            " 300 ",
            "+1",
            "155.5",
            "usb",
            "system",
            "freq",
            "s1",
            "-ft",
            "p25",
            "gfsk",
            "vendor",
            "a.csv",
            QString(),
            QString(QChar(0xD800)),
            QByteArray("300"),
            QByteArray("usb"),
            QByteArray("freq"),
            QByteArray("system"),
            QByteArray("s1"),
            QByteArray("-ft"),
            QByteArray("a.csv"),
            QUrl("1"),
            QUrl("a.csv"),
            QStringList{"1"},
            QStringList{"300"},
            QStringList{"999"},
            QStringList{"-ft"},
            QStringList{"a", "b"},
            QVariantList{1, "b"},
            QVariantMap{},
            QVariantMap{{"squelch", 0}},
            QVariantMap{{"decodeFlag", "-fs"}, {"encForceKey", 1}},
            QVariant::fromValue(QVariantHash{{"decodeFlag", "-fs"}, {"modulation", 1}}),
            QVariant::fromValue(QVariantHash{{"squelch", "off"}})};
}

void
test_every_field_of_every_type() {
    const QStringList list_fields{"sourceType",   "defaultDwellMs", "defaultHoldMs",
                                  "groupCsvPath", "srcCsvPath",     "entries"};
    const QStringList entry_fields{"uid",     "kind",   "systemUid", "protocol",   "enabled",
                                   "dwellMs", "holdMs", "gainDb",    "modulation", "decryptionConfiguration"};
    const QStringList system_fields{"uid",
                                    "name",
                                    "decodeFlag",
                                    "extraArgs",
                                    "radioSettings",
                                    "trunking",
                                    "freqMhz",
                                    "chanCsvPath",
                                    "groupCsvPath",
                                    "srcCsvPath",
                                    "keyCsvPath",
                                    "p25BandplanCsvPath",
                                    "keyCsvHex",
                                    "encKeyType",
                                    "encKeyValue",
                                    "encForceKey",
                                    "gainDb",
                                    "keysHexCsvPath",
                                    "keysDecCsvPath",
                                    "dmrTgKeyCsvPath",
                                    "dmrTgKeyClear",
                                    "decryptionClearKeys",
                                    "decryptionForce",
                                    "decryptionProfileRef",
                                    "decryptionProtocol",
                                    "decryptionLegacy",
                                    "decryptionSelectionMode"};
    for (const QVariant& value : typed_values()) {
        for (const QString& field : list_fields) {
            compare_scan(scan_of({{{field, value}}, {}, {}}));
        }
        for (const QString& field : entry_fields) {
            compare_scan(scan_of(of_entry({{field, value}})));
            compare_scan(frequency_scan_of(of_entry({{field, value}}), "p25"));
        }
        for (const QString& field : system_fields) {
            for (const char* flag : {"-ft", "-fs", "-fz", "-fA"}) {
                compare_scan(scan_of(with(of_system({{"decodeFlag", flag}}), of_system({{field, value}}))));
            }
            compare_scan(frequency_scan_of(of_system({{field, value}}), "dmr"));
            compare_scan(scan_of(of_entry({{"decryptionConfiguration", QVariantMap{{field, value}}}})));
        }
        for (const char* setting : {"decodeFlag", "modulation", "squelch", "other"}) {
            compare_scan(scan_of(of_system({{"radioSettings", QVariantMap{{setting, value}}}})));
        }
    }
}

/* ---- The table ---- */

/* The same row of the two tables, or none in either. */
void
same_protocol(const dsd_qt::ScanProtocol* live, const dsd_session::ScanProtocol* next, const QString& subject) {
    expect((live == nullptr) == (next == nullptr), __LINE__, subject);
    if (live != nullptr) {
        expect(live - dsd_qt::scan_protocols().data() == next - dsd_session::scan_protocols().data(), __LINE__,
               subject);
    }
}

QString
name_of(const dsd_qt::ScanProtocol* protocol) {
    return protocol == nullptr ? QStringLiteral("-") : QString::fromLatin1(protocol->id);
}

void
compare_questions(const QString& text) {
    const dsd_session::Text asked = to_text(text);
    const QString subject = QStringLiteral("protocol of ") + text;
    same_protocol(dsd_qt::scan_protocol_by_id(text), dsd_session::scan_protocol_by_id(asked), subject);
    same_protocol(dsd_qt::scan_protocol_for_flag(text), dsd_session::scan_protocol_for_flag(asked), subject);
    same_protocol(dsd_qt::scan_protocol_for_type(text), dsd_session::scan_protocol_for_type(asked), subject);
    same_protocol(dsd_qt::scan_protocol_for_mode(text), dsd_session::scan_protocol_for_mode(asked), subject);
    g_answers << QStringList{name_of(dsd_qt::scan_protocol_by_id(text)), name_of(dsd_qt::scan_protocol_for_flag(text)),
                             name_of(dsd_qt::scan_protocol_for_type(text)),
                             name_of(dsd_qt::scan_protocol_for_mode(text))}
                     .join(QLatin1Char(' '));
}

void
same_row(const dsd_qt::ScanProtocol& live, const dsd_session::ScanProtocol& next) {
    const QString subject = QString::fromLatin1(live.id);
    const QList<std::pair<const char*, const char16_t*>> texts{{live.id, next.id},
                                                               {live.label, next.label},
                                                               {live.decodeFlag, next.decode_flag},
                                                               {live.typePrefix, next.type_prefix},
                                                               {live.scanClass, next.scan_class},
                                                               {live.profileProtocol, next.profile_protocol}};
    for (const auto& text : texts) {
        expect(to_qstring(text.second) == QLatin1String(text.first), __LINE__, subject);
    }
    expect(live.widthHz == next.width_hz && live.trunking == next.trunking, __LINE__, subject);
    expect(live.modulation == next.modulation && live.analog == (next.analog_kind >= 0), __LINE__, subject);
    expect(static_cast<int>(live.keys) == static_cast<int>(next.keys), __LINE__, subject);
    expect(live.keySwitches == next.key_switches, __LINE__, subject);
    for (const bool trunk : {false, true}) {
        expect(dsd_qt::scan_protocol_type(live, trunk) == to_qstring(dsd_session::scan_protocol_type(next, trunk)),
               __LINE__, subject);
    }
    const QVariantMap entry{{"kind", "freq"}, {"protocol", subject}};
    const QVariantMap system{{"kind", "system"}};
    const QString flag = QString::fromLatin1(live.decodeFlag);
    expect(dsd_qt::scan_list_entry_takes_keys(entry, {}) == dsd_session::scan_protocol_takes_keys(&next), __LINE__,
           subject);
    expect(dsd_qt::scan_list_entry_analog_kind(entry, {}) == next.analog_kind, __LINE__, subject);
    expect(dsd_qt::scan_list_entry_analog_kind(system, flag) == next.analog_kind, __LINE__, subject);
}

/* Every question about each of @p names as it is, in capitals, in small letters and with blanks around it. */
void
compare_names(const QStringList& names) {
    for (const QString& name : names) {
        compare_questions(name);
        compare_questions(name.toUpper());
        compare_questions(name.toLower());
        for (const char* space : {" ", "\t", "\u00A0", "\n"}) {
            compare_questions(QString::fromUtf8(space) + name);
            compare_questions(name + QString::fromUtf8(space));
            compare_questions(QString(name).replace(QLatin1Char(' '), QString::fromUtf8(space)));
        }
    }
}

void
test_table() {
    const auto& live = dsd_qt::scan_protocols();
    const auto& next = dsd_session::scan_protocols();
    expect(live.size() == next.size(), __LINE__, QStringLiteral("size"));
    QStringList names{"d-star", "tetra", "p25-", "-trunk", "", "edacs", "tetra-dmo-trunk", "nfm-trunk"};
    for (const char* flag : {"-f1", "-f2", "-mq", "-^", "-ft -^", "-mq -^", "-^ -ft", "-^ -mq", "-^ -^", "-ft -mq"}) {
        names << QString::fromLatin1(flag);
    }
    const std::size_t rows = std::min<std::size_t>(live.size(), next.size());
    for (std::size_t i = 0; i < rows; ++i) {
        same_row(live[i], next[i]);
        for (const char* text :
             {live[i].id, live[i].label, live[i].decodeFlag, live[i].typePrefix, live[i].scanClass}) {
            names << QString::fromLatin1(text);
        }
        names << dsd_qt::scan_protocol_type(live[i], false) << dsd_qt::scan_protocol_type(live[i], true);
    }
    expect(dsd_qt::scan_list_entry_takes_keys({}, {}) == dsd_session::scan_protocol_takes_keys(nullptr), __LINE__,
           QStringLiteral("no protocol"));
    expect(static_cast<unsigned>(dsd_qt::ScanKeyBasic) == dsd_session::ScanKeyBasic
               && static_cast<unsigned>(dsd_qt::ScanKeyGroup) == dsd_session::ScanKeyGroup
               && dsd_qt::kScanKeyAllSwitches == (dsd_session::ScanKeyGroup << 1U) - 1U,
           __LINE__, QStringLiteral("switches"));
    names.removeDuplicates();
    compare_names(names);
}

void
test_units_of_names() {
    /* In the place of each letter those code units that Qt takes for one of ASCII in another case, and all blanks. */
    QString units = QStringLiteral("\u0130\u00E9") + QChar(0xD800) + QChar(0xFEFF) + QChar(u'\0');
    for (unsigned unit = 0; unit <= 0xFFFFU; ++unit) {
        const QChar c(static_cast<char16_t>(unit));
        const bool folds = unit >= 0x80 && c.toCaseFolded().unicode() < 0x80;
        units += folds || c.isSpace() ? QString(c) : QString();
    }
    expect(units.contains(QChar(0x212A)), __LINE__, units);
    for (const char* text : {"-ft -^", "TETRA-DMO-conventional", "nxdn48-trunk", "d-star"}) {
        for (const QChar unit : units) {
            for (qsizetype at = 0; at < static_cast<qsizetype>(qstrlen(text)); ++at) {
                QString changed = QString::fromLatin1(text);
                changed[at] = unit;
                compare_questions(changed);
            }
        }
    }
}

/* ---- Random lists ---- */

/* The splitmix64 sequence. One draw a statement: compilers do not agree on the order of arguments. */
unsigned
draw(unsigned count) {
    static std::uint64_t state = 890;
    state += 0x9E3779B97F4A7C15U;
    std::uint64_t mixed = state;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9U;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBU;
    return static_cast<unsigned>(((mixed ^ (mixed >> 31)) >> 32) % count);
}

template <typename List>
auto
one_of(const List& list) {
    return list.at(static_cast<qsizetype>(draw(static_cast<unsigned>(list.size()))));
}

/* A value for a field of @p texts: seldom one of another type or with a character put in. */
QVariant
random_value(const QStringList& texts) {
    static const QVariantList kTyped = typed_values();
    static const QString kSpecial = QStringLiteral("\n\r,\" \u00A0%\u017F\u00E9\uFEFF\u3000-");
    if (draw(60) == 0) {
        return one_of(kTyped);
    }
    QString text = one_of(texts);
    if (draw(40) == 0) {
        const auto at = static_cast<qsizetype>(draw(static_cast<unsigned>(text.size()) + 1));
        const QChar unit = draw(4) == 0 ? QChar(static_cast<char16_t>(draw(0x10000))) : one_of(kSpecial);
        text.insert(at, unit);
    }
    return text;
}

struct RandomField {
    const char* name;
    /* One in so many records has it. */
    unsigned rarity;
    QStringList texts;
};

QVariantMap
random_record(const QList<RandomField>& fields) {
    QVariantMap out;
    for (const RandomField& field : fields) {
        if (draw(field.rarity) == 0) {
            out.insert(field.name, random_value(field.texts));
        }
    }
    return out;
}

const QList<RandomField>&
key_fields() {
    static const QStringList kFiles{"k.csv", "h.csv", "-d.csv", "/files/a b.csv"};
    static const QList<RandomField> fields{{"encKeyType", 6, {"", "basic", "hex", "hex", "rc4", "scrambler", "m17Aes"}},
                                           {"encKeyValue", 6, {"", "7", "17", kKey10, kKey32, kKey64}},
                                           {"encForceKey", 8, {"0", "1", "2"}},
                                           {"keyCsvPath", 14, kFiles},
                                           {"keyCsvHex", 3, {"true", ""}},
                                           {"keysHexCsvPath", 12, kFiles},
                                           {"keysDecCsvPath", 12, kFiles},
                                           {"dmrTgKeyCsvPath", 20, kFiles},
                                           {"dmrTgKeyClear", 10, {"true", "false"}},
                                           {"decryptionClearKeys", 10, {"true", "false"}},
                                           {"decryptionForce", 12, {"0", "1", "33"}},
                                           {"decryptionProfileRef", 6, {"ref-1", "ref-2"}},
                                           {"decryptionProtocol", 8, {"p25", "dmr", "nxdn", "mixed"}},
                                           {"decryptionLegacy", 12, {"true"}},
                                           {"decryptionSelectionMode", 16, {"direct", "managed", "vendor"}}};
    return fields;
}

QVariantMap
random_system() {
    static const QList<RandomField> kFields{
        {"name", 1, {"", "One", "Two", "Three", "Site \"4\""}},
        {"decodeFlag", 1, protocol_flags() + QStringList{"-mq", "-^", "-f1", "-ft", "-fs", "-fs", "-fn"}},
        {"freqMhz", 1, {"155.5", "155.50", "851.0125", "118.1", "390.15", "460", "145.7", "4294.967295"}},
        {"extraArgs", 14, {"", "--nfm-bandwidth-hz 12500", "--am-bandwidth-hz=8000", "-v"}},
        {"gainDb", 3, {"-1", "0", "30"}},
        {"groupCsvPath", 3, {"g.csv", "/files/g h.csv", "-g.csv"}},
        {"srcCsvPath", 4, {"names.csv", "other.csv"}}};
    QVariantMap system = random_record(kFields);
    if (draw(3) != 0) {
        put(&system, random_record(key_fields()));
    }
    const unsigned trunked = draw(4);
    if (trunked == 0) {
        put(&system, {{"trunking", true}, {"chanCsvPath", random_value({"", "c.csv"})}});
        if (draw(3) == 0) {
            system.insert("p25BandplanCsvPath", random_value({"b.csv"}));
        }
    }
    if (draw(4) == 0) {
        static const QList<RandomField> kSettings{
            {"decodeFlag", 4, {"", "-ft", "-fs"}}, {"modulation", 4, {"0", "1", "2"}}, {"squelch", 1, squelches()}};
        system.insert("radioSettings", random_record(kSettings));
    }
    return system;
}

QVariantMap
random_entry(int number) {
    static const QList<RandomField> kFields{{"dwellMs", 3, {"0", "250", "3000"}},
                                            {"holdMs", 3, {"0", "1200", "600000"}},
                                            {"gainDb", 3, {"-1", "0", "49"}},
                                            {"modulation", 4, {"", "c4fm", "cqpsk", "gfsk"}}};
    QVariantMap entry;
    if (draw(3) == 0) {
        entry = random_system();
        entry.remove("decodeFlag");
        const QString protocol = one_of(protocol_ids());
        put(&entry, {{"kind", "freq"}, {"protocol", protocol}});
    } else {
        entry = {{"kind", "system"}, {"systemUid", draw(6)}};
    }
    put(&entry, random_record(kFields));
    const unsigned same_id = draw(40);
    entry.insert("uid", QStringLiteral("e%1").arg(same_id == 0 ? 0 : number));
    if (draw(8) == 0) {
        entry.insert("enabled", false);
    }
    if (draw(4) == 0) {
        entry.insert("decryptionConfiguration", random_record(key_fields()));
    }
    return entry;
}

ScanCase
random_scan() {
    static const QList<RandomField> kFields{{"defaultDwellMs", 3, {"0", "250", "3000"}},
                                            {"defaultHoldMs", 3, {"0", "1200"}},
                                            {"groupCsvPath", 3, {"g.csv", "all.csv"}},
                                            {"srcCsvPath", 3, {"names.csv", "all.csv"}}};
    ScanCase scan;
    scan.list = random_record(kFields);
    const QString source = one_of(QStringList{"usb", "airspy", "rtltcp"});
    scan.list.insert("sourceType", source);
    for (int uid = 0; uid < 6; ++uid) {
        QVariantMap system = random_system();
        system.insert("uid", uid);
        scan.systems << system;
    }
    QVariantList entries;
    const int count = 1 + static_cast<int>(draw(3));
    for (int number = 0; number < count; ++number) {
        entries << random_entry(number);
    }
    scan.list.insert("entries", entries);
    return scan;
}

void
test_random_lists() {
    const int compared = g_compared;
    const int written = g_written;
    for (int i = 0; i < 6000; ++i) {
        compare_scan(random_scan());
        compare_width_options(random_value(width_options()).toString());
    }
    /* Enough of them have a file for the comparison to mean something, and enough do not. */
    const QString share = QStringLiteral("%1 of %2").arg(g_written - written).arg(g_compared - compared);
    expect(g_written - written > 1200 && g_written - written < 4800, __LINE__, share);
}

/* ---- In full ---- */

/* What each of rule_changes() gives on a P25 system alone, in the same order. */
const char* const kAlone[] = {
    "Choose RTL USB, Airspy or RTL-TCP for the scan list.",
    "Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "CSV paths cannot contain comma, quote, CR or LF.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",| / files /lists/g.csv /lists/s.csv / first 155.5 of 155500000",
    "Enable at least one scan-list entry.",
    "Choose a saved system or a frequency entry.",
    "A saved system in this list no longer exists.",
    "Site %1: This decode mode cannot be used in a scan list.",
    "a1,p25-conventional,155500000,,,,,,,,cqpsk,,\"Site %1\",-^| / files  / first 155.5 of 155500000",
    "Site %1: This saved system has standalone Extra arguments. Remove them to use it in a manual list, or import a "
    "target CSV with supported switches in its options column.",
    "Site %1: This saved system has standalone Extra arguments. Remove them to use it in a manual list, or import a "
    "target CSV with supported switches in its options column.",
    "Site %1: This saved system has standalone Extra arguments. Remove them to use it in a manual list, or import a "
    "target CSV with supported switches in its options column.",
    "Site %1: This saved system has invalid Radio settings.",
    "a1,p25-conventional,155500000,,,,,,,,gfsk,,\"Site %1\",| / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--squelch -60| / warns \"Site %1: the saved squelch level runs "
    "as -60 dB in the scan list.\" / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--squelch off| / files  / first 155.5 of 155500000",
    "a1,p25-trunk,155500000,,,,,,,,,,\"Site %1\",| / files  / first 155.5 of 155500000",
    "Site %1: Enter a valid frequency in MHz.",
    "Site %1: Entry IDs must be unique letters, digits, underscores or hyphens (1..63).",
    "Site %1: remove the channel map or use a trunked type",
    "Site %1: A P25 band plan requires a P25 trunked type.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",-G \"-g h.csv\"| / files \"-g h.csv\" / first 155.5 of "
    "155500000",
    "Site %1: CSV paths cannot contain comma, quote, CR or LF.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",| / warns \"Site %1: the list's source aliases replace this "
    "system's source aliases.\" / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--key-profile-ref ref-1| / files  / first 155.5 of 155500000",
    "Site %1: Vendor keystream profiles require a standalone session; scan restoration is unavailable.",
    "Site %1: P25 entries take no Motorola Basic Privacy key, only a Hytera / AES or RC4 / DES key. Choose another key "
    "type for this saved system or its decryption profile.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",-H "
    "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D| / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",-1 0A0A0B| / files  / first 155.5 of 155500000",
    "Site %1: P25 entries take no scrambler key, only a Hytera / AES or RC4 / DES key. Choose another key type for "
    "this saved system or its decryption profile.",
    "Site %1: This key type cannot be scoped in a scan list.",
    "Site %1: Invalid direct key shape for the selected type.",
    "a1,p25-conventional,155500000,,,,,,/files/k.csv,,,,\"Site %1\",| / files /files/k.csv / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",-K \"/files/h.csv\"| / files /files/h.csv / first 155.5 of "
    "155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",-k \"/files/d.csv\"| / files /files/d.csv / first 155.5 of "
    "155500000",
    "Site %1: P25 entries take no DMR talkgroup key map. Remove it from this saved system's decryption profile.",
    "Site %1: P25 entries take no forcing. Change the Force key setting of this saved system or its decryption "
    "profile.",
    "Site %1: P25 entries take no forcing. Change the Force key setting of this saved system or its decryption "
    "profile.",
    "Site %1: Choose force key mode 0, 1, or 2.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--no-force-key| / files  / first 155.5 of 155500000",
    "Site %1: P25 entries take no forcing. Change the Force key setting of this saved system or its decryption "
    "profile.",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--no-decryption-keys| / files  / first 155.5 of 155500000",
    "Site %1: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "a1,p25-conventional,155500000,,2500,900,,,,,,,\"Site %1\",| / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,gfsk,,\"Site %1\",| / files  / first 155.5 of 155500000",
    "Site %1: Choose c4fm, cqpsk or gfsk modulation.",
    "Site %1: Gain must be 0..49 dB, or -1 to inherit.",
    "a1,p25-conventional,155500000,,,,,,,,,0,\"Site %1\",| / files  / first 155.5 of 155500000",
    "Site %1: Gain must be 0..49 dB, or -1 to inherit.",
    "a1,p25-conventional,155500000,,,,,,,,,49,\"Site %1\",| / files  / first 155.5 of 155500000",
    "a1,p25-conventional,155500000,,,,,,,,,,\"Site %1\",--no-decryption-keys| / files  / first 155.5 of 155500000"};

void
test_known_rules() {
    QStringList answers;
    for (const Change& change : rule_changes()) {
        const ScanCase scan = scan_of(change);
        answers << answer_of(dsd_qt::scan_list_targets(scan.list, scan.systems));
    }
    known_answers::expect_table("a rule alone", answers, kAlone);
}

/* Runs @p test, whose answers have the checksum @p checksum. */
void
run(const char* name, void (*test)(), const char* checksum) {
    g_answers.clear();
    test();
    known_answers::expect_answers(name, g_answers, checksum);
}

} // namespace

int
main() {
    test_known_rules();
    run("the table", test_table, "ab04213e7b7c639c");
    run("units of names", test_units_of_names, "605e72eacbaba535");
    run("rules in pairs", test_rules_alone_and_in_pairs, "790c2a8cfb4f773a");
    run("texts", test_texts, "9a53deabf8974bfb");
    run("numbers", test_numbers, "98ab853523b05799");
    run("modes and radio settings", test_modes_and_radio_settings, "2fed46ea3f11f969");
    run("analog widths", test_analog_widths, "c1f6d4384d08a9d6");
    run("keys", test_keys, "9ea219ed6c4c6712");
    run("several entries", test_several_entries, "5a76ab7f205d25bb");
    run("types", test_every_field_of_every_type, "5a13b130ca7b07d7");
    for (int id = static_cast<int>(MessageId::TargetSystemMissing); id <= static_cast<int>(MessageId::ScanListEmpty);
         ++id) {
        expect(g_sentences.contains(id), __LINE__, QStringLiteral("sentence %1 was never given").arg(id));
    }
    run("random lists", test_random_lists, "80d79213068eb048");
    (void)std::printf("%d scan lists compared, %d of them written\n", g_compared, g_written);
    return known_answers::failures() == 0 ? 0 : 1;
}
