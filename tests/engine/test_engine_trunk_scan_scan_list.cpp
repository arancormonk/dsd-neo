// SPDX-License-Identifier: GPL-3.0-or-later
// Real generator -> parser -> coordinator -> policy/key installation. Only the
// tuning side effect is replaced; no policy, profile or key stubs are linked.
#include <QByteArray>
#include <QChar>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <stdint.h>
#include <utility>
#include "../test_support/qt_test_paths.h"
#include "scan_list_targets.h"
#include "session_args.h"
extern "C" {
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
}
#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/platform/platform.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <QStringList>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
extern "C" {
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/scan_mode.h>
}
#endif
static int failures;
static int tunes;

static void
expect(bool ok, int line) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "generated scan-list integration assertion failed at line %d\n", line);
    }
}

#define check(ok) expect((ok), __LINE__)

static dsd_trunk_tune_result
tune(dsd_opts*, dsd_state*, long int, int, uint64_t) {
    ++tunes;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
policy(const dsd_state* state, const char* name, const char* mode) {
    dsd_tg_policy_lookup found{};
    check(dsd_tg_policy_lookup_id(state, 123, &found) == 0 && !std::strcmp(found.entry.name, name)
          && !std::strcmp(found.entry.mode, mode));
}

// Compare actual standalone argv parsing with generated scoped options, including
// initialized mute defaults and restoration across two complete rotations.
static void
keyMuteRotation(bool unmuteP25) {
    QTemporaryDir dir;
    QVariantList systems, entries;
    for (const auto& type : {"basic", "hex", "rc4", "scrambler"}) {
        for (int nonzero = 0; nonzero < 2; ++nonzero) {
            const QString uid = QString::number(systems.size());
            const QString value = QString(type) == "hex" ? QString(10, nonzero ? '1' : '0') : QString::number(nonzero);
            systems << QVariantMap{{"uid", uid},
                                   {"trunking", true},
                                   {"decodeFlag", QString(type) == "scrambler" ? "-fi" : "-fs"},
                                   {"freqMhz", QString::number(461 + systems.size())},
                                   {"encKeyType", type},
                                   {"encKeyValue", value}};
            entries << QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", uid}};
        }
    }
    systems << QVariantMap{{"uid", "plain"}, {"trunking", true}, {"decodeFlag", "-fs"}, {"freqMhz", "480"}};
    entries << QVariantMap{{"uid", "plain"}, {"kind", "system"}, {"systemUid", "plain"}};
    auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == systems.size());
    const QString path = dir.path() + "/mute-targets.csv";
    QFile file(path);
    check(file.open(QIODevice::WriteOnly));
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    check(file.write(generated.csv) == generated.csv.size());
    file.close();
    auto* opts = new dsd_opts{};
    auto* state = new dsd_state{};
    initOpts(opts);
    // No sound card: initOpts() picks the PulseAudio output, which a scan opens, and libpulse then makes a runtime
    // folder in TMPDIR wherever XDG_RUNTIME_DIR is unset.
    opts->audio_out_type = 9;
    initState(state);
    opts->unmute_encrypted_p25 = unmuteP25;
    opts->trunk_scan_enabled = 1;
    opts->use_rigctl = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s",
                 path.toUtf8().constData());
    opts->trunk_scan_list_count = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[256]{};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    check(initialized);
    if (initialized) {
        for (int i = 0; i < systems.size() * 2; ++i) {
            auto* standaloneOpts = new dsd_opts{};
            auto* standaloneState = new dsd_state{};
            initOpts(standaloneOpts);
            standaloneOpts->audio_out_type = 9;
            initState(standaloneState);
            standaloneOpts->unmute_encrypted_p25 = unmuteP25;
            auto system = systems[i % systems.size()].toMap();
            system["sourceType"] = "usb";
            auto args = dsd_qt::session_args_build(system, {}, nullptr);
            QList<QByteArray> storage{QByteArray("scan-mute-test")};
            for (const auto& arg : args) {
                storage << arg.toUtf8();
            }
            QList<char*> argv;
            for (auto& arg : storage) {
                argv << arg.data();
            }
            int effective = 0, exitCode = 0;
            check(dsd_parse_args(static_cast<int>(argv.size()), argv.data(), standaloneOpts, standaloneState,
                                 &effective, &exitCode)
                  == 0);
            check(opts->dmr_mute_encL == standaloneOpts->dmr_mute_encL);
            check(opts->dmr_mute_encR == standaloneOpts->dmr_mute_encR);
            check(opts->unmute_encrypted_p25 == standaloneOpts->unmute_encrypted_p25);
            for (auto& arg : storage) {
                DSD_SECURE_ZERO(arg.data(), static_cast<size_t>(arg.size()));
            }
            freeState(standaloneState);
            DSD_SECURE_ZERO(standaloneState, sizeof *standaloneState);
            delete standaloneState;
            delete standaloneOpts;
            check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        }
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    freeState(state);
    DSD_SECURE_ZERO(state, sizeof *state);
    delete state;
    delete opts;
}

static void
p25CandidateRotation(int configured) {
    QTemporaryDir dir;
    QVariantList systems, entries;
    for (const auto& flag : {"-mq -^", "-ft -^", "-ft"}) {
        const QString uid = QString::number(systems.size());
        systems << QVariantMap{
            {"uid", uid}, {"decodeFlag", flag}, {"trunking", true}, {"freqMhz", QString::number(850 + systems.size())}};
        entries << QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", uid}};
    }
    const auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == 3);
    QFile file(dir.filePath("p25.csv"));
    check(file.open(QIODevice::WriteOnly));
    check(file.write(generated.csv) == generated.csv.size());
    file.close();
    auto* opts = new dsd_opts{};
    auto* state = new dsd_state{};
    initOpts(opts);
    opts->audio_out_type = 9;
    initState(state);
    opts->p25_prefer_candidates = static_cast<uint8_t>(configured);
    opts->trunk_scan_enabled = 1;
    opts->use_rigctl = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s",
                 file.fileName().toUtf8().constData());
    opts->trunk_scan_list_count = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[256]{};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    check(initialized);
    if (initialized) {
        for (int i = 0; i < 6; ++i) {
            check(opts->p25_prefer_candidates == (i % 3 == 2 ? configured : 1));
            dsdneoUserConfig config{};
            dsd_snapshot_opts_to_user_config(opts, state, &config);
            check(config.trunk_p25_prefer_candidates == configured);
            if (i % 3 == 0) {
                check(opts->mod_qpsk == 1 && state->rf_mod == 1);
            }
            check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        }
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    check(opts->p25_prefer_candidates == configured);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    freeState(state);
    delete state;
    delete opts;
}

// Issue #697: two lists generated as the app generates them, started together the way the app starts them: the argv
// of session_args_scan_build_lists() parses into two lists in their order, and the real coordinator runs both,
// numbering and naming them by file, rotating over the union with each target's own keys and talkgroups, and
// leaving list 2 out of the rotation once it is switched off.
static QString
writeGenerated(const QTemporaryDir& dir, const QString& file, const QVariantList& systems, const QStringList& uids) {
    QVariantList entries;
    for (const auto& uid : uids) {
        entries << QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", uid}, {"enabled", true}};
    }
    const auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == uids.size());
    QFile out(dir.filePath(file));
    check(out.open(QIODevice::WriteOnly));
    check(out.write(generated.csv) == generated.csv.size());
    out.close();
    return out.fileName();
}

static void
twoGeneratedLists() {
    QTemporaryDir dir;
    const QString groups = dir.filePath("groups.csv");
    QFile groupFile(groups);
    check(groupFile.open(QIODevice::WriteOnly));
    groupFile.write("id,mode,name\n123,B,Hospital\n");
    groupFile.close();
    const QVariantList systems{
        QVariantMap{{"uid", "gate-a"}, {"decodeFlag", "-fs"}, {"trunking", true}, {"freqMhz", "461"}},
        QVariantMap{{"uid", "gate-b"}, {"decodeFlag", "-fs"}, {"trunking", true}, {"freqMhz", "462"}},
        QVariantMap{{"uid", "er-desk"},
                    {"decodeFlag", "-fs"},
                    {"trunking", true},
                    {"freqMhz", "463"},
                    {"groupCsvPath", groups},
                    {"encKeyType", "basic"},
                    {"encKeyValue", "7"},
                    {"encForceKey", 1}}};
    const QString security = writeGenerated(dir, "security.csv", systems, {"gate-a", "gate-b"});
    const QString hospital = writeGenerated(dir, "hospital.csv", systems, {"er-desk"});

    QString error;
    const QStringList args = dsd_qt::session_args_scan_build_lists({{"sourceType", "usb"}}, "461", {security, hospital},
                                                                   dsd_qt::SessionArgPrefs(), &error);
    check(error.isEmpty() && args.count("--trunk-scan") == 2);
    auto* parsed = new dsd_opts{};
    auto* parsedState = new dsd_state{};
    initOpts(parsed);
    parsed->audio_out_type = 9;
    initState(parsedState);
    QList<QByteArray> storage{QByteArray("scan-lists-test")};
    for (const auto& arg : args) {
        storage << arg.toUtf8();
    }
    QList<char*> argv;
    for (auto& arg : storage) {
        argv << arg.data();
    }
    int effective = 0, exitCode = 0;
    check(dsd_parse_args(static_cast<int>(argv.size()), argv.data(), parsed, parsedState, &effective, &exitCode) == 0);
    check(parsed->trunk_scan_enabled == 1 && parsed->trunk_scan_list_count == 2);
    check(QString::fromUtf8(parsed->trunk_scan_lists[0].path) == security
          && QString::fromUtf8(parsed->trunk_scan_lists[1].path) == hospital);
    check(parsed->trunk_scan_lists[0].start_off == 0 && parsed->trunk_scan_lists[1].start_off == 0);

    auto* opts = new dsd_opts{};
    auto* state = new dsd_state{};
    initOpts(opts);
    opts->audio_out_type = 9;
    initState(state);
    opts->trunk_scan_enabled = 1;
    opts->use_rigctl = 1;
    opts->trunk_scan_list_count = parsed->trunk_scan_list_count;
    for (int i = 0; i < 2; ++i) {
        opts->trunk_scan_lists[i] = parsed->trunk_scan_lists[i];
    }
    freeState(parsedState);
    delete parsedState;
    delete parsed;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char initError[256]{};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, initError, sizeof initError) == 0;
    check(initialized);
    if (initialized) {
        check(dsd_engine_trunk_scan_target_count(state) == 3);
        check(state->trunk_scan_list_count == 2 && !std::strcmp(state->trunk_scan_lists[0].name, "security")
              && !std::strcmp(state->trunk_scan_lists[1].name, "hospital"));
        check(state->trunk_scan_lists[0].targets == 2 && state->trunk_scan_lists[1].targets == 1);
        // The union in list order: gate-a, gate-b, then er-desk with its own key and talkgroups.
        check(!std::strcmp(state->trunk_scan_active_id, "gate-a") && state->trunk_scan_active_list == 1);
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        check(!std::strcmp(state->trunk_scan_active_id, "gate-b"));
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        check(!std::strcmp(state->trunk_scan_active_id, "er-desk") && state->trunk_scan_active_list == 2);
        policy(state, "Hospital", "B");
        check(state->K == 7);
        check(state->trunk_scan_rotation_ordinal == 3 && state->trunk_scan_rotation_count == 3);
        // Hospital off: the receiver leaves it, and the rotation stays in security.
        check(dsd_engine_trunk_scan_list_set(opts, state, state->trunk_scan_session, 2, 0, 1)
              == DSD_TRUNK_SCAN_LIST_SET_OK);
        check(state->trunk_scan_lists[1].enabled == 0 && state->trunk_scan_rotation_count == 2);
        for (int i = 0; i < 4; ++i) {
            check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
            check(state->trunk_scan_active_list == 1 && std::strcmp(state->trunk_scan_active_id, "er-desk") != 0);
        }
        // And the last list on cannot go.
        check(dsd_engine_trunk_scan_list_set(opts, state, state->trunk_scan_session, 1, 0, 2)
              == DSD_TRUNK_SCAN_LIST_SET_REFUSED_LAST);
    } else {
        std::fprintf(stderr, "Initialization: %s\n", initError);
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    freeState(state);
    delete state;
    delete opts;
}

// Issue #890: a list file of @p entries generated from @p systems as the app generates it.
static QString
writeEntries(const QTemporaryDir& dir, const QString& file, const QVariantList& systems, const QVariantList& entries) {
    const auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == entries.size());
    if (!generated.ok) {
        std::fprintf(stderr, "%s: %s\n", file.toUtf8().constData(), generated.error.toUtf8().constData());
    }
    QFile out(dir.filePath(file));
    check(out.open(QIODevice::WriteOnly));
    check(out.write(generated.csv) == generated.csv.size());
    out.close();
    return out.fileName();
}

static QVariantMap
systemEntry(const char* uid, const char* systemUid) {
    return QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", systemUid}, {"enabled", true}};
}

static QVariantMap
freqEntry(const char* uid, const char* protocol, const char* freqMhz) {
    return QVariantMap{{"uid", uid}, {"kind", "freq"}, {"protocol", protocol}, {"freqMhz", freqMhz}, {"enabled", true}};
}

// The two lists started as the app starts them (session_args_scan_build_lists(), TETRA DMO targets among them, so App
// default runs the 72 kHz TETRA rate), parsed as the CLI parses them and initialized by the real coordinator, which
// merges them (issue #697): the targets it holds, 0 when it refused, with its reason in @p error.
static size_t
startTwoLists(const QString& first, const QString& second, QString* error) {
    QString argsError;
    const QStringList args = dsd_qt::session_args_scan_build_lists({{"sourceType", "usb"}}, "433", {first, second},
                                                                   dsd_qt::SessionArgPrefs(), &argsError, true);
    check(argsError.isEmpty() && args.count("--trunk-scan") == 2);
    auto* opts = new dsd_opts{};
    auto* state = new dsd_state{};
    initOpts(opts);
    initState(state);
    QList<QByteArray> storage{QByteArray("scan-lists-test")};
    for (const auto& arg : args) {
        storage << arg.toUtf8();
    }
    QList<char*> argv;
    for (auto& arg : storage) {
        argv << arg.data();
    }
    int effective = 0, exitCode = 0;
    check(dsd_parse_args(static_cast<int>(argv.size()), argv.data(), opts, state, &effective, &exitCode) == 0);
    check(opts->trunk_scan_enabled == 1 && opts->trunk_scan_list_count == 2);
    // The receiver runs at the TETRA rate: the -i spec's DSP bandwidth (rtl:dev:freq:gain:ppm:bw:...) is 72 kHz.
    const qsizetype input = args.indexOf(QStringLiteral("-i"));
    check(input >= 0 && args.value(input + 1).split(QLatin1Char(':')).value(5) == QStringLiteral("72"));
    opts->use_rigctl = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    // As the engine's own start: a refusal names both lists' paths, which a build's test folder makes long.
    char initError[DSD_TRUNK_SCAN_ERROR_MAX]{};
    size_t targets = 0;
    if (dsd_engine_trunk_scan_init(opts, state, initError, sizeof initError) == 0) {
        targets = dsd_engine_trunk_scan_target_count(state);
    }
    *error = QString::fromUtf8(initError);
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    freeState(state);
    delete state;
    delete opts;
    return targets;
}

// Issue #890: two lists of the simplex digital types, built through the Qt catalog from saved systems (YSF -fy, D-STAR
// -fd, dPMR -fm with a scrambler key, M17 -fz, TETRA DMO -fT) and frequency entries, merge as every target does (issue
// #697): an id in both lists with the same settings is one target; the same id with another family, another option
// (the talkgroup file) or another key is refused, naming both files, both rows and the first setting that differs;
// two ids on one frequency are two targets, whatever their families.
static void
simplexMergedLists() {
    QTemporaryDir dir;
    for (const char* name : {"groups-a.csv", "groups-b.csv"}) {
        QFile groups(dir.filePath(name));
        check(groups.open(QIODevice::WriteOnly));
        groups.write("id,mode,name\n6060,A,Simplex\n");
        groups.close();
    }
    const auto simplex = [](const char* uid, const char* flag, const char* mhz) {
        return QVariantMap{{"uid", uid}, {"decodeFlag", flag}, {"trunking", false}, {"freqMhz", mhz}};
    };
    QVariantMap dpmr17 = simplex("dpmr-17", "-fm", "446.1");
    dpmr17["encKeyType"] = "scrambler";
    dpmr17["encKeyValue"] = "17";
    QVariantMap dpmr18 = dpmr17;
    dpmr18["uid"] = "dpmr-18";
    dpmr18["encKeyValue"] = "18";
    QVariantMap ysfGroupA = simplex("ysf-ga", "-fy", "433.1");
    ysfGroupA["groupCsvPath"] = dir.filePath("groups-a.csv");
    QVariantMap ysfGroupB = ysfGroupA;
    ysfGroupB["uid"] = "ysf-gb";
    ysfGroupB["groupCsvPath"] = dir.filePath("groups-b.csv");
    const QVariantList systems{simplex("ysf", "-fy", "433"),
                               simplex("m17", "-fz", "433"),
                               simplex("dstar", "-fd", "434"),
                               simplex("tetra", "-fT", "435"),
                               dpmr17,
                               dpmr18,
                               ysfGroupA,
                               ysfGroupB};
    const QVariantList base{systemEntry("y", "ysf"), systemEntry("d", "dstar"), systemEntry("t", "tetra"),
                            systemEntry("p", "dpmr-17"), systemEntry("g", "ysf-ga")};
    const QString first = writeEntries(dir, "first.csv", systems, base);
    QFile written(first);
    check(written.open(QIODevice::ReadOnly));
    const QByteArray csv = written.readAll();
    check(csv.contains("\ny,ysf-conventional,433000000,") && csv.contains("\nd,dstar-conventional,434000000,")
          && csv.contains("\nt,tetra-dmo-conventional,435000000,") && csv.contains("\np,dpmr-conventional,446100000,")
          && csv.contains("-R 17"));

    QString error;
    // The same ids with the same settings: one target each, however many lists hold them.
    check(startTwoLists(first, writeEntries(dir, "same.csv", systems, base), &error) == 5 && error.isEmpty());

    // The same id with another family, another talkgroup file or another key: refused, naming the second list's file
    // and row, the first's, and the first setting that differs.
    const struct {
        const char* file;
        QVariantMap entry;
        int firstRow;
        const char* id;
        const char* differs;
    } conflicts[] = {
        {"family.csv", systemEntry("y", "m17"), 2, "y", "with another type"},
        {"family-tetra.csv", freqEntry("t", "dpmr", "435"), 4, "t", "with another type"},
        {"groups.csv", systemEntry("g", "ysf-gb"), 6, "g", "with another -G"},
        {"key.csv", systemEntry("p", "dpmr-18"), 5, "p", "but the key columns differ"},
    };

    for (const auto& conflict : conflicts) {
        const QString second = writeEntries(dir, conflict.file, systems, {conflict.entry});
        check(startTwoLists(first, second, &error) == 0);
        const QString want = QStringLiteral("%1 row 2: target id '%2' is also %3 row %4")
                                 .arg(second, QLatin1String(conflict.id), first)
                                 .arg(conflict.firstRow);
        const bool named = error.startsWith(want) && error.contains(QLatin1String(conflict.differs));
        check(named);
        if (!named) {
            std::fprintf(stderr, "%s: '%s', want '%s' and '%s'\n", conflict.file, error.toUtf8().constData(),
                         want.toUtf8().constData(), conflict.differs);
        }
    }

    // Other ids on the first list's frequencies, of other families and of the same: targets of their own.
    const QVariantList others{systemEntry("m", "m17"), freqEntry("y2", "ysf", "433"), freqEntry("dp", "dpmr", "435"),
                              freqEntry("t2", "tetra_dmo", "434")};
    check(startTwoLists(first, writeEntries(dir, "others.csv", systems, others), &error) == 9 && error.isEmpty());
    if (!error.isEmpty()) {
        std::fprintf(stderr, "others: %s\n", error.toUtf8().constData());
    }
}

#if !DSD_PLATFORM_WIN_NATIVE
namespace {

// A rigctl peer on a loopback socket (issue #526), modelled on SDR++'s rigctl server: it knows the modes FM (narrow
// FM) and AM and refuses the NFM token, as SDR++ and GQRX do; it keeps one passband per mode, which an "M" with a
// passband of 0 leaves unchanged and a selected mode brings back, as SDR++ does (it also saves them across restarts);
// and it answers "m" with the mode it runs and that mode's passband. It records each command line, and refuses "M AM"
// while refuseAm is set, as an FM-only rig does. stop() ends the worker whether or not a client ever connected.
class FakeRigctlPeer {
  public:
    std::atomic<bool> refuseAm{false};

    bool
    start() {
        listener = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
        if (listener == DSD_INVALID_SOCKET) {
            return false;
        }
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof addr;
        if (dsd_socket_bind(listener, reinterpret_cast<const struct sockaddr*>(&addr), sizeof addr) != 0
            || dsd_socket_listen(listener, 1) != 0
            || getsockname(listener, reinterpret_cast<struct sockaddr*>(&addr), &length) != 0) {
            (void)dsd_socket_close(listener);
            listener = DSD_INVALID_SOCKET;
            return false;
        }
        port = ntohs(addr.sin_port);
        worker = std::thread([this] { serve(); });
        return true;
    }

    void
    stop() {
        stopping = true;
        if (worker.joinable()) {
            worker.join();
        }
    }

    QStringList
    commands() {
        const std::lock_guard<std::mutex> lock(mutex);
        return seen;
    }

    // The mode the peer runs, and the passband it keeps for @p mode.
    QString
    mode() {
        const std::lock_guard<std::mutex> lock(mutex);
        return current;
    }

    int
    passband(const QString& forMode) {
        const std::lock_guard<std::mutex> lock(mutex);
        return passbands.value(forMode);
    }

    int port = 0;

  private:
    // Wait for the one client, looking at stopping every 100 ms; false when stop() came first.
    bool
    waitForClient() {
        struct pollfd ready{};
        ready.fd = listener;
        ready.events = POLLIN;
        while (!stopping) {
            if (poll(&ready, 1, 100) > 0) {
                return true;
            }
        }
        return false;
    }

    QByteArray
    answer(const QString& line) {
        const QStringList parts = line.split(QLatin1Char(' '));
        const std::lock_guard<std::mutex> lock(mutex);
        seen << line;
        if (parts.value(0) == QStringLiteral("m")) {
            return QStringLiteral("%1\n%2\n").arg(current).arg(passbands.value(current)).toUtf8();
        }
        if (parts.value(0) != QStringLiteral("M")) {
            return "RPRT 0\n";
        }
        const QString requested = parts.value(1);
        if (parts.size() != 3 || !passbands.contains(requested)) {
            return "RPRT 1\n";
        }
        if (refuseAm && requested == QStringLiteral("AM")) {
            return "RPRT -11\n";
        }
        current = requested;
        const int hz = parts.value(2).toInt();
        if (hz > 0) {
            passbands[requested] = hz;
        }
        return "RPRT 0\n";
    }

    void
    serve() {
        const dsd_socket_t client =
            waitForClient() ? dsd_socket_accept(listener, nullptr, nullptr) : DSD_INVALID_SOCKET;
        (void)dsd_socket_close(listener);
        if (client == DSD_INVALID_SOCKET) {
            return;
        }
        (void)dsd_socket_set_recv_timeout(client, 100U);
        QByteArray pending;
        char chunk[256];
        while (!stopping) {
            const int n = dsd_socket_recv(client, chunk, sizeof chunk, 0);
            if (n == 0) {
                break;
            }
            if (n < 0) {
                const int error = dsd_socket_get_error();
                if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) {
                    continue; // the receive timeout: look at stopping again
                }
                break;
            }
            pending.append(chunk, n);
            qsizetype end = 0;
            while ((end = pending.indexOf('\n')) >= 0) {
                const QByteArray reply = answer(QString::fromUtf8(pending.left(end)));
                pending.remove(0, end + 1);
                (void)dsd_socket_send(client, reply.constData(), static_cast<size_t>(reply.size()), 0);
            }
        }
        (void)dsd_socket_close(client);
    }

    dsd_socket_t listener = DSD_INVALID_SOCKET;
    std::atomic<bool> stopping{false};
    std::thread worker;
    std::mutex mutex;
    QStringList seen;
    QString current = QStringLiteral("FM");
    QMap<QString, int> passbands{{QStringLiteral("FM"), 11000}, {QStringLiteral("AM"), 9000}};
};

} // namespace

// Issue #526: a generated list mixing a keyed DMR system, a saved AM system (-fM) that still carries keys and a
// talkgroup file, and nfm and am frequency entries, plus a target with its own NFM passband and a DMR conventional
// target, through the real parser and coordinator with a rigctl peer that demodulates audio input. The analog targets
// install no keys and no talkgroup policy (the baseline stays in force on them), run their own demodulator, and ask
// the peer for it: "M AM 6000" for an am target, the target's own --nfm-bandwidth-hz for the nfm one that sets it
// (read through the scan scope's options, dsd_engine_scan_tuning_row_options()). The peer, like SDR++, keeps each
// passband it is sent and takes a passband of 0 as "unchanged", so the client reads its own passbands first ("m") and
// undoes a row's with them: the nfm target without a width and the DMR target after the one with its own run the peer's
// own 11 kHz again. A peer that refuses AM fails that target's tune, and the advance moves on past it. Shutdown puts
// the baseline back and returns the peer to FM at its own passband, with its own AM passband put back too.
static void
mixedAnalogRotation() {
    QTemporaryDir dir;
    const QString groups = dir.path() + "/groups.csv";
    QFile groupFile(groups);
    check(groupFile.open(QIODevice::WriteOnly));
    groupFile.write("id,mode,name\n123,B,Keyed\n");
    groupFile.close();
    const QVariantList systems{QVariantMap{{"uid", "keyed"},
                                           {"decodeFlag", "-fs"},
                                           {"trunking", true},
                                           {"freqMhz", "461"},
                                           {"groupCsvPath", groups},
                                           {"encKeyType", "basic"},
                                           {"encKeyValue", "7"},
                                           {"encForceKey", 1}},
                               QVariantMap{{"uid", "tower"},
                                           {"decodeFlag", "-fM"},
                                           {"trunking", false},
                                           {"freqMhz", "118.3"},
                                           {"groupCsvPath", groups},
                                           {"encKeyType", "basic"},
                                           {"encKeyValue", "9"},
                                           {"encForceKey", 1}}};
    const QVariantList entries{
        QVariantMap{{"uid", "keyed"}, {"kind", "system"}, {"systemUid", "keyed"}},
        QVariantMap{{"uid", "tower"}, {"kind", "system"}, {"systemUid", "tower"}},
        QVariantMap{{"uid", "ops"}, {"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "154.43"}},
        QVariantMap{{"uid", "guard"}, {"kind", "freq"}, {"protocol", "am"}, {"freqMhz", "121.5"}}};
    auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == 4);
    check(generated.csv.contains("tower,am-conventional,118300000,")
          && generated.csv.contains("ops,nfm-conventional,154430000,")
          && generated.csv.contains("guard,am-conventional,121500000,"));
    QFile file(dir.path() + "/mixed.csv");
    check(file.open(QIODevice::WriteOnly));
    check(file.write(generated.csv) == generated.csv.size());
    // Rows in the generated header's order: an empty label, then the options.
    file.write("fire,nfm-conventional,155475000,,,,,,,,,,,--nfm-bandwidth-hz 12500\n");
    file.write("plant,dmr-conventional,461112500,,,,,,,,,,,\n");
    file.close();

    FakeRigctlPeer peer;
    check(dsd_socket_init() == 0 && peer.start());
    char host[] = "127.0.0.1";
    auto* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    auto* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    const dsd_socket_t rigctl = opts && state ? Connect(host, peer.port) : DSD_INVALID_SOCKET;
    if (!opts || !state || rigctl == DSD_INVALID_SOCKET) {
        ++failures;
        std::fprintf(stderr, "mixed analog rotation: no session or rigctl connection\n");
        if (rigctl != DSD_INVALID_SOCKET) {
            (void)dsd_socket_close(rigctl);
        }
        std::free(opts);
        std::free(state);
        peer.stop();
        return;
    }
    opts->trunk_scan_enabled = 1;
    opts->trunk_scan_idle_dwell_ms = 250;
    opts->trunk_scan_activity_hold_ms = 250;
    opts->audio_in_type = AUDIO_IN_UDP;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = rigctl;
    state->K = 5;
    dsd_tg_policy_entry baseline{};
    check(dsd_tg_policy_make_exact_entry(123, "A", "Global", DSD_TG_POLICY_SOURCE_IMPORTED, &baseline) == 0);
    check(dsd_tg_policy_append_exact(state, &baseline) == 0);
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s",
                 file.fileName().toUtf8().constData());
    opts->trunk_scan_list_count = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[256]{};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    check(initialized);
    if (!initialized) {
        std::fprintf(stderr, "mixed analog initialization: %s\n", error);
    }
    if (initialized) {
        check(dsd_engine_trunk_scan_target_count(state) == 6);
        policy(state, "Keyed", "B");
        check(state->K == 7);
        check(peer.commands().isEmpty());

        // keyed -> tower (am) -> ops (nfm) -> guard (am) -> fire (nfm with its own passband) -> plant (DMR). The first
        // am target reads the peer's FM passband, switches it to AM at its own to read that, then asks for 6 kHz.
        const struct {
            dsd_scan_mode mode;
            int demod;
            QStringList sent;
            const char* peerMode;
            int peerPassband;
        } rows[] = {
            {DSD_SCAN_MODE_AM, DSD_ANALOG_DEMOD_AM, {"m", "M AM 0", "m", "M AM 6000", "F 118300000"}, "AM", 6000},
            {DSD_SCAN_MODE_NFM, DSD_ANALOG_DEMOD_FM, {"M NFM 11000", "M FM 11000", "F 154430000"}, "FM", 11000},
            {DSD_SCAN_MODE_AM, DSD_ANALOG_DEMOD_AM, {"M AM 6000", "F 121500000"}, "AM", 6000},
            {DSD_SCAN_MODE_NFM, DSD_ANALOG_DEMOD_FM, {"M NFM 12500", "M FM 12500", "F 155475000"}, "FM", 12500},
        };

        for (const auto& expected : rows) {
            const qsizetype before = peer.commands().size();
            check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
            check(peer.commands().mid(before) == expected.sent);
            check(peer.mode() == QString::fromUtf8(expected.peerMode)
                  && peer.passband(peer.mode()) == expected.peerPassband);
            check(dsd_scan_mode_active(state) == expected.mode && opts->analog_only == 1
                  && opts->analog_demod == expected.demod);
            policy(state, "Global", "A");
            check(state->K == 5 && opts->frame_dmr == 0);
        }
        // The DMR target after the row with its own passband: the peer's own 11 kHz, which a passband of 0 would not
        // have put back.
        qsizetype before = peer.commands().size();
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        check(peer.commands().mid(before) == QStringList({"M NFM 11000", "M FM 11000", "F 461112500"}));
        check(peer.mode() == "FM" && peer.passband("FM") == 11000 && opts->analog_only == 0);
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        policy(state, "Keyed", "B");
        check(state->K == 7 && opts->analog_only == 0);

        // A peer that cannot demodulate AM: the am target's tune fails before the frequency moves, and the advance
        // lands on the nfm target after it, whose passband the peer already runs.
        peer.refuseAm = true;
        before = peer.commands().size();
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        check(peer.commands().mid(before) == QStringList({"M AM 6000", "F 154430000"}));
        check(dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM && opts->analog_demod == DSD_ANALOG_DEMOD_FM);
        peer.refuseAm = false;
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        check(dsd_scan_mode_active(state) == DSD_SCAN_MODE_AM && peer.commands().contains("F 121500000"));
        check(peer.mode() == "AM" && peer.passband("AM") == 6000);
    }
    // Shutdown on the am target: the baseline comes back, and the peer's own AM passband goes back before it returns to
    // FM at its own passband.
    const qsizetype beforeShutdown = peer.commands().size();
    dsd_engine_trunk_scan_shutdown(opts, state);
    policy(state, "Global", "A");
    check(state->K == 5 && opts->analog_only == 0);
    check(peer.commands().mid(beforeShutdown) == QStringList({"M AM 9000", "M NFM 11000", "M FM 11000"}));
    check(peer.mode() == "FM" && peer.passband("FM") == 11000 && peer.passband("AM") == 9000);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    (void)dsd_socket_close(opts->rigctl_sockfd);
    peer.stop();
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    std::free(state);
    std::free(opts);
}
#endif

#if !DSD_PLATFORM_WIN_NATIVE
// Issue #899 (B13 + D1): a list generated from saved systems whose squelch its rows did not take (noise on an AM row,
// auto on a P25 row, a fractional level) and plain analog and digital frequency rows, started as the app starts it:
// the argv of session_args_scan_build_lists() parses, the real coordinator loads every row, and each row runs the
// squelch it should on air, the receiver told the same, round once and back to the first row. Plain rows carry no
// squelch: they inherit, and on a radio input the decoder runs the app's default (--squelch-analog-default) on the
// plain analog ones (noise, which an AM row runs as auto) while the digital ones run the session's own. With an
// Advanced session level (--squelch -1, explicit) plain rows inherit the level, but the P25 row with a saved dynamic
// squelch runs off, as it ran on its own. On audio input (a rigctl peer tunes) the default never runs.
namespace {
struct RowSquelch {
    int mode;
    int margin;
    int db;                 // the LEVEL's whole dB; 0 is off
    bool byDefault = false; // the analog default runs it (issue #899)
};
} // namespace

static bool
squelchIs(const dsd_opts* opts, const RowSquelch& want) {
    if (opts->rtl_squelch_mode != want.mode) {
        return false;
    }
    if (want.mode != DSD_SQUELCH_MODE_LEVEL) {
        return opts->rtl_squelch_margin_db == want.margin;
    }
    const double level = dsd_squelch_level_from_sql(static_cast<double>(want.db));
    return want.db == 0 ? !(opts->rtl_squelch_level > 0.0) : std::fabs(opts->rtl_squelch_level - level) <= level * 1e-9;
}

/* What the rotation hands the receiver, on a radio input. */
static int g_rowPushes;
static dsd_squelch_setting g_rowPushed;

static void
recordRowPush(const dsd_squelch_setting* setting) {
    ++g_rowPushes;
    g_rowPushed = *setting;
}

/* Whether the receiver last heard what @p opts holds. */
static bool
receiverHolds(const dsd_opts* opts) {
    const dsd_squelch_setting held = dsd_squelch_setting_of_opts(opts);
    return g_rowPushes > 0 && dsd_squelch_setting_equal(&g_rowPushed, &held);
}

static void
generatedRowSquelch(const QString& extraArgs, bool radio, const QList<RowSquelch>& rows) {
    QTemporaryDir dir;
    const QVariantList systems{QVariantMap{{"uid", "nfmlevel"},
                                           {"decodeFlag", "-fA"},
                                           {"freqMhz", "155.1"},
                                           {"radioSettings", QVariantMap{{"squelch", "-110"}}}},
                               QVariantMap{{"uid", "amnoise"},
                                           {"decodeFlag", "-fM"},
                                           {"freqMhz", "118.3"},
                                           {"radioSettings", QVariantMap{{"squelch", "noise+17"}}}},
                               QVariantMap{{"uid", "p25auto"},
                                           {"decodeFlag", "-ft"},
                                           {"freqMhz", "851.5"},
                                           {"radioSettings", QVariantMap{{"squelch", "auto+12"}}}},
                               QVariantMap{{"uid", "nfmfrac"},
                                           {"decodeFlag", "-fA"},
                                           {"freqMhz", "155.2"},
                                           {"radioSettings", QVariantMap{{"squelch", "-65.5"}}}}};
    QVariantList entries;
    for (const char* uid : {"nfmlevel", "amnoise", "p25auto", "nfmfrac"}) {
        entries << QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", uid}};
    }
    entries << QVariantMap{{"uid", "ops"}, {"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "154.43"}}
            << QVariantMap{{"uid", "guard"}, {"kind", "freq"}, {"protocol", "am"}, {"freqMhz", "121.5"}}
            << QVariantMap{{"uid", "plant"}, {"kind", "freq"}, {"protocol", "dmr"}, {"freqMhz", "461.1125"}};
    const QVariantMap list{{"sourceType", "usb"}, {"entries", entries}};
    const auto generated = dsd_qt::scan_list_targets(list, systems);
    check(generated.ok && generated.targetHz.size() == rows.size());
    const QString path = dir.filePath("squelch.csv");
    QFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(generated.csv) == generated.csv.size());
    file.close();
    dsd_qt::SessionArgPrefs prefs;
    prefs.extraArgs = extraArgs;
    QString why;
    const QStringList args =
        dsd_qt::session_args_scan_build_lists(list, generated.firstFreqMhz, QStringList{path}, prefs, &why);
    check(!args.isEmpty() && why.isEmpty());
    QList<QByteArray> storage{QByteArray("scan-squelch-test")};
    for (const auto& arg : args) {
        storage << arg.toUtf8();
    }
    QList<char*> argv;
    for (auto& arg : storage) {
        argv << arg.data();
    }
    auto* opts = new dsd_opts{};
    auto* state = new dsd_state{};
    initOpts(opts);
    opts->audio_out_type = 9; // no sound card (keyMuteRotation())
    initState(state);
    int effective = 0, exitCode = 0;
    check(dsd_parse_args(static_cast<int>(argv.size()), argv.data(), opts, state, &effective, &exitCode) == 0);
    // The spec's tuning fields, its squelch among them, as the engine reads them when the input opens.
    check(dsd_rtl_input_spec_apply(opts) == 1);
    // The rows retune through a rigctl peer, as mixedAnalogRotation() runs them, over audio input or over a test
    // radio: an RTL input whose stream is not running (the peer tunes, the receiver's squelch is recorded).
    FakeRigctlPeer peer;
    char host[] = "127.0.0.1";
    opts->audio_out_type = 9;
    dsd_rtl_stream_metrics_hooks metrics{};
    metrics.set_channel_squelch_setting = recordRowPush;
    g_rowPushes = 0;
    check(dsd_socket_init() == 0 && peer.start());
    opts->audio_in_type = radio ? AUDIO_IN_RTL : AUDIO_IN_UDP;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = Connect(host, peer.port);
    if (radio) {
        dsd_rtl_stream_metrics_hooks_set(&metrics);
        (void)dsd_squelch_analog_default_sync(opts, state); // as the engine's setup does
    }
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[256]{};
    const bool initialized =
        opts->rigctl_sockfd != DSD_INVALID_SOCKET && dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    check(initialized);
    if (!initialized) {
        DSD_FPRINTF(stderr, "generated row squelch initialization: %s\n", error);
    }
    if (initialized) {
        check(dsd_engine_trunk_scan_target_count(state) == static_cast<unsigned>(rows.size()));
        for (qsizetype i = 0; i <= rows.size(); ++i) {
            // Round once and back to the first row: each visit puts its own setting in force, never the last row's.
            const RowSquelch& want = rows.at(i % rows.size());
            if (!squelchIs(opts, want)) {
                ++failures;
                DSD_FPRINTF(stderr, "row %d squelch (%s): mode %d margin %d level %g, want mode %d margin %d %d dB\n",
                            static_cast<int>(i), radio ? "radio" : "audio", opts->rtl_squelch_mode,
                            opts->rtl_squelch_margin_db, opts->rtl_squelch_level, want.mode, want.margin, want.db);
            }
            if (radio) {
                // The receiver runs the row's squelch, and the readout's badge says whose it is.
                check(receiverHolds(opts));
                dsd_app_squelch_view view;
                check(dsd_app_squelch_view_get(opts, state, &view) == 0);
                check(view.analog_default == (want.byDefault ? 1U : 0U));
            }
            check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        }
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_rtl_stream_metrics_hooks_set(nullptr);
    if (opts->rigctl_sockfd != DSD_INVALID_SOCKET) {
        (void)dsd_socket_close(opts->rigctl_sockfd);
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    }
    peer.stop();
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    freeState(state);
    delete state;
    delete opts;
}

static void
generatedRowSquelchCases() {
    const int level = DSD_SQUELCH_MODE_LEVEL;
    const int automatic = DSD_SQUELCH_MODE_AUTO;
    const int noise = DSD_SQUELCH_MODE_NOISE;
    for (const bool radio : {false, true}) {
        generatedRowSquelch(QStringLiteral("--squelch -1"), radio,
                            {{level, 0, -110},
                             {automatic, 17, 0},
                             {level, 0, 0},
                             {level, 0, -66},
                             {level, 0, -1},
                             {level, 0, -1},
                             {level, 0, -1}});
    }
    generatedRowSquelch(QString(), false,
                        {{level, 0, -110},
                         {automatic, 17, 0},
                         {level, 0, 0},
                         {level, 0, -66},
                         {level, 0, 0},
                         {level, 0, 0},
                         {level, 0, 0}});
    generatedRowSquelch(QString(), true,
                        {{level, 0, -110},
                         {automatic, 17, 0},
                         {level, 0, 0},
                         {level, 0, -66},
                         {noise, 10, 0, true},
                         {noise, 10, 0, true},
                         {level, 0, 0}});
}
#endif

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    dsd_test_qt_isolate_sound_server();
    QTemporaryDir dir;
    QVariantList systems, entries;
    for (int i = 0; i < 3; ++i) {
        QString uid = QString::number(i);
        QVariantMap system{{"uid", uid},
                           {"name", "Target " + uid},
                           {"decodeFlag", "-fs"},
                           {"trunking", true},
                           {"freqMhz", QString::number(461 + i)}};
        if (i < 2) {
            QString path = dir.path() + "/group " + uid + ".csv";
            QFile file(path);
            check(file.open(QIODevice::WriteOnly));
            file.write(i == 0 ? "id,mode,name\n123,B,First\n" : "id,mode,name\n123,A,Second\n");
            file.close();
            system["groupCsvPath"] = path;
            system["encKeyType"] = i == 0 ? "rc4" : "basic";
            system["encKeyValue"] = i == 0 ? "0123456789" : "7";
            system["encForceKey"] = i == 0 ? 2 : 1;
        }
        systems << system;
        entries << QVariantMap{{"uid", uid}, {"kind", "system"}, {"systemUid", uid}, {"enabled", true}};
    }
    auto generated = dsd_qt::scan_list_targets({{"sourceType", "usb"}, {"entries", entries}}, systems);
    check(generated.ok && generated.targetHz.size() == 3);
    QString path = dir.path() + "/targets.csv";
    QFile file(path);
    check(file.open(QIODevice::WriteOnly));
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    check(file.write(generated.csv) == generated.csv.size());
    file.close();
    auto* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    auto* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    if (!opts || !state) {
        std::free(opts);
        std::free(state);
        return 1;
    }
    opts->trunk_scan_enabled = 1;
    opts->trunk_scan_idle_dwell_ms = 250;
    opts->trunk_scan_activity_hold_ms = 250;
    opts->use_rigctl = 1;
    opts->rtl_dsp_bw_khz = 48;
    state->R = 99;
    state->M = 1;
    dsd_tg_policy_entry baseline{};
    check(dsd_tg_policy_make_exact_entry(123, "A", "Global", DSD_TG_POLICY_SOURCE_IMPORTED, &baseline) == 0);
    check(dsd_tg_policy_append_exact(state, &baseline) == 0);
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s",
                 path.toUtf8().constData());
    opts->trunk_scan_list_count = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = tune;
    hooks.tune_to_cc_request = tune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[256]{};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    check(initialized);
    if (!initialized) {
        std::fprintf(stderr, "Initialization: %s\n", error);
    }
    if (initialized) {
        check(dsd_engine_trunk_scan_target_count(state) == 3 && tunes == 1);
        policy(state, "First", "B");
        check(state->R == 0x123456789ULL && state->RR == state->R && state->M == 0x21);
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        policy(state, "Second", "A");
        check(state->R == 0 && state->K == 7 && state->M == 1);
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        policy(state, "Global", "A");
        check(state->R == 99 && state->K == 0 && state->M == 1);
        check(dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        policy(state, "First", "B");
        check(state->R == 0x123456789ULL && state->K == 0 && tunes == 4);
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    policy(state, "Global", "A");
    check(state->R == 99 && state->M == 1);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    DSD_SECURE_ZERO(state, sizeof *state);
    std::free(state);
    std::free(opts);
    p25CandidateRotation(0);
    p25CandidateRotation(1);
    keyMuteRotation(false);
    keyMuteRotation(true);
    twoGeneratedLists();
    simplexMergedLists();
#if !DSD_PLATFORM_WIN_NATIVE
    mixedAnalogRotation();
    generatedRowSquelchCases();
#endif
    return failures ? 1 : 0;
}
