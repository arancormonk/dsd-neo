// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QPair>
#include <utility>
#include "app_receiver.h"
#include "decoder_host.h"
#include "decryption_profile_provider.h"
#include "freq_mhz.h"
#include "iq_capture_name.h"
#include "json_store.h"
#include "radio_settings.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "site_groups.h"
#include "stored_int.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <vector>

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QRegularExpression>
#include <QVariant>
#include <QVariantList>
#include <Qt>
#include <QtGlobal>

#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/tetra_rate.h>

#include "app_prefs.h"
#include "ui_words.h"

namespace dsd_qt {

namespace {

/* Whether the short option @p letter takes a value, by the parser's own option string. */
bool
short_takes_value(QChar letter) {
    return letter.unicode() < 0x80 && dsd_cli_short_option_takes_value(static_cast<char>(letter.unicode())) != 0;
}

bool
short_option_grouped(const QString& token) {
    if (token.size() <= 2 || !token.startsWith(QLatin1Char('-')) || token.startsWith(QLatin1String("--"))) {
        return false;
    }
    // For one of the argument-taking letters, all remaining characters are its
    // argument (e.g. -ft or -GFT.csv), not more options. Otherwise refuse the
    // group outright, including unknown letters, in both frontend start paths.
    return !short_takes_value(token.at(1));
}

/* Whether getopt knows the short option @p letter, by the parser's own option string (its ':'s are no option). */
bool
short_known(QChar letter) {
    return letter != QLatin1Char(':') && QLatin1String(dsd_cli_short_options()).contains(letter);
}

/* Issue #1044: where each typed field's tokens sit in a built argv, as [begin, end) indexes into the list (the program
   name the decoder sees first is not counted). Empty runs are 0, 0. */
struct TypedRuns {
    struct Run {
        qsizetype begin = 0;
        qsizetype end = 0;
    };

    Run system;
    Run app;
    Run decode;
    /* Issue #1037 B4: the arguments a decryption profile generated, kept through every later insertion, so a refusal of
       one is told from the same option typed in a field or named by the source itself: its key files and key-set
       switches (append_profile_args()), then its vendor options and --key-profile-ref. A direct key in between
       (append_key_args()) may be the source's own legacy key, so the two runs are apart. */
    Run profileFiles;
    Run profile;

    /* @p count elements went in at @p at: the runs at or after it move on, one it splits grows. */
    void
    shift(qsizetype at, qsizetype count) {
        shift_run(system, at, count);
        shift_run(app, at, count);
        shift_run(decode, at, count);
        shift_run(profileFiles, at, count);
        shift_run(profile, at, count);
    }

    /* Whether list index @p at is an argument the decryption profile generated. */
    bool
    from_profile(qsizetype at) const {
        return (at >= profileFiles.begin && at < profileFiles.end) || (at >= profile.begin && at < profile.end);
    }

    static void
    shift_run(Run& run, qsizetype at, qsizetype count) {
        if (run.begin >= at) {
            run.begin += count;
            run.end += count;
        } else if (run.end > at) {
            run.end += count;
        }
    }
};

/* Issue #1044 (B9): a typed field's text as the decoder receives it. A lone UTF-16 surrogate becomes U+FFFD, as the
   Android service's conversion makes it (dsd_utf16_to_utf8()); left in, it stops the whitespace split from matching at
   all, and the whole text would go to the decoder as one argument. */
QString
typed_text(const QString& text) {
    if (text.isValidUtf16()) {
        return text;
    }
    QString out;
    out.reserve(text.size());
    qsizetype i = 0;
    while (i < text.size()) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            out.append(ch);
            out.append(text.at(i + 1));
            i += 2;
        } else {
            out.append(ch.isSurrogate() ? QChar(QChar::ReplacementCharacter) : ch);
            ++i;
        }
    }
    return out;
}

/* The ASCII whitespace the argv's typed fields have always been split on (no Unicode properties: a no-break space is
   part of a word). */
const QRegularExpression&
ascii_whitespace() {
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    return whitespace;
}

/* Issue #1044 (B7): a decode flag, or an extra-options field read alone, as the argv carries it: trimmed, then split on
   ASCII whitespace. The field gates and the argv read these same tokens. */
QStringList
typed_tokens(const QString& text) {
    return typed_text(text).trimmed().split(ascii_whitespace(), Qt::SkipEmptyParts);
}

/* typed_tokens() joined by one space: the field as every gate reads it. */
QString
typed_field(const QString& text) {
    return typed_tokens(text).join(QLatin1Char(' '));
}

/* Issue #1044 (B7): the app's extra options as a scan's argv carries them, split on ASCII whitespace and not trimmed, as
   the scan argv always has. */
QStringList
scan_extra_tokens(const QString& text) {
    return typed_text(text).split(ascii_whitespace(), Qt::SkipEmptyParts);
}

/* Issue #1044 (B7): the source's (@p systemText) and the app's (@p appText) extra options as a start's argv carries
   them, as it always has: the two joined by one space, the whole trimmed, then split on ASCII whitespace. Each token
   is the field's it starts in, so a field's own tokens are exactly what the argv gets of it. */
void
joined_extra_tokens(const QString& systemText, const QString& appText, QStringList* system, QStringList* app) {
    const QString systemPart = typed_text(systemText);
    const QString joined = systemPart + QLatin1Char(' ') + typed_text(appText);
    qsizetype begin = 0;
    qsizetype end = joined.size();
    while (begin < end && joined.at(begin).isSpace()) {
        ++begin;
    }
    while (end > begin && joined.at(end - 1).isSpace()) {
        --end;
    }
    static const QRegularExpression word(QStringLiteral("\\S+"));
    QRegularExpressionMatchIterator words = word.globalMatch(joined.left(end), begin);
    while (words.hasNext()) {
        const QRegularExpressionMatch match = words.next();
        (match.capturedStart() < systemPart.size() ? system : app)->append(match.captured());
    }
}

/* Issue #1044 (B10): a stored file path as the value of the option the app passes it with. One that starts with '-'
   (a relative name such as "--" or "--print-config", from an import or a restored backup) would read as an option or
   as the end of the options, and change how everything after it reads; "./" names the same file (docs/cli.md). */
QString
stored_path_arg(const QString& path) {
    return path.startsWith(QLatin1Char('-')) ? QStringLiteral("./") + path : path;
}

/* The decryption profile's vendor options: the Vertex keystream CSV passed as a stored path (B10); a key's value as it
   is. */
void
append_vendor_args(QStringList& args, const QStringList& vendor) {
    for (qsizetype i = 0; i < vendor.size(); ++i) {
        const bool path = i > 0 && vendor.at(i - 1) == QLatin1String("--dmr-vertex-ks-csv");
        args << (path ? stored_path_arg(vendor.at(i)) : vendor.at(i));
    }
}

enum class TypedRunKind { System, App, Decode, ProfileFiles, Profile };

/* Records in @p runs (may be null) that the field @p kind's @p count tokens start at list index @p at. */
void note_typed_run(TypedRuns* runs, TypedRunKind kind, qsizetype at, qsizetype count);
/* TypedRuns::shift() on @p runs, which may be null. */
void shift_typed_runs(TypedRuns* runs, qsizetype at, qsizetype count);

/* Issue #1044: a start's typed fields (the source's and the app's extra options, the decode flag) as its argv carries
   them, so every gate reads the tokens the argv gets; defined with the build. */
struct TypedInputs {
    QVariantMap system;
    SessionArgPrefs prefs;
};

TypedInputs typed_inputs(const QVariantMap& system, const SessionArgPrefs& prefs);
/* @p prefs with the app's extra options as a scan's argv carries them (scan_extra_tokens()). */
SessionArgPrefs typed_scan_prefs(const SessionArgPrefs& prefs);
/* The build's structural check (argv_structure_error()) on @p args; defined with the build. */
QStringList structure_checked(QStringList args, const QVariantMap& system, const TypedRuns& runs,
                              const SessionArgPrefs& prefs, SessionArgsError* error, SessionArgsFault* fault);

/* option_tokens()' first pass: the long options in @p split go to @p options, each with the value it takes stepped
 * over; @return what is left, from the first "--" on, for getopt. */
QStringList
long_option_tokens(const QStringList& split, QStringList* options) {
    QStringList rest;
    qsizetype next = 0;
    for (qsizetype i = 0; i < split.size(); i = next) {
        next = i + 1;
        const QString& token = split.at(i);
        if (token == QLatin1String("--")) {
            rest.append(split.mid(i));
            break;
        }
        const dsd_cli_long_arity arity = dsd_cli_long_option_arity(token.toUtf8().constData());
        if (arity == DSD_CLI_LONG_UNKNOWN) {
            rest.append(token);
            continue;
        }
        options->append(token);
        const bool hasNext = next < split.size();
        const bool takesNext =
            arity == DSD_CLI_LONG_NEXT
            || (arity == DSD_CLI_LONG_NEXT_NON_OPTION && hasNext && !split.at(next).startsWith(QLatin1Char('-')));
        if (takesNext && hasNext) {
            ++next;
        }
    }
    return rest;
}

/* option_tokens()' second pass: getopt's reading of @p rest, its options appended to @p options, and with @p values the
   values getopt hands option @p wanted, in order. */
void
short_option_tokens(const QStringList& rest, QStringList* options, QChar wanted = QChar(),
                    QStringList* values = nullptr) {
    qsizetype next = 0;
    for (qsizetype i = 0; i < rest.size(); i = next) {
        next = i + 1;
        const QString& token = rest.at(i);
        if (token == QLatin1String("--")) {
            break;
        }
        if (token.size() < 2 || !token.startsWith(QLatin1Char('-'))) {
            continue;
        }
        if (token.startsWith(QLatin1String("--"))) {
            options->append(token);
            break;
        }
        for (qsizetype at = 1; at < token.size(); ++at) {
            const QChar letter = token.at(at);
            if (!short_known(letter)) {
                return;
            }
            options->append(QLatin1Char('-') + letter);
            if (short_takes_value(letter)) {
                const bool separate = at + 1 == token.size();
                if (values != nullptr && letter == wanted && (!separate || next < rest.size())) {
                    values->append(separate ? rest.at(next) : token.mid(at + 1));
                }
                if (separate) {
                    ++next;
                }
                break;
            }
        }
    }
}

/**
 * @brief The options the parser reads in @p tokens, found as the decoder finds them, in its two passes.
 *
 * First its long options come out of the whole list wherever they stand, a short option's value position included,
 * each with the value its arity takes (dsd_cli_long_option_arity()), up to the first "--" that is no long option's
 * value, as dsd_parse_args()' pre-scan and dsd_cli_compact_args() take them; that "--" and everything after it stay, as
 * the compaction keeps them. Then getopt reads what is left, by its own rules: an element starting with '-' is a group
 * of short options, and the first of them that takes a value takes the rest of the element, or the next element
 * whatever it is ("--" included); a "--" that is no value ends the options; an operand is stepped over (glibc's getopt
 * permutes past it; one that stops there reads fewer options, never more); an unknown option ends the parse with an
 * error, and nothing after it is read. A long option the first pass does not know reaches getopt as option '-', which
 * is unknown: it is returned as typed, so its name can still be refused, and ends the parse.
 *
 * Long options are returned as typed, short ones as "-" and the letter.
 */
QStringList
option_tokens(const QString& tokens) {
    const QStringList split = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QStringList options;
    const QStringList rest = long_option_tokens(split, &options);
    short_option_tokens(rest, &options);
    return options;
}

/* The fixed live stream @p input names as -i reads it (dsd_opts_audio_in_dev_fixed_stream_kind()), its scheme
   lower-cased first when it names a known input in another case, or is `ifaudio` alone in any case
   (dsd_input_spec_normalize_scheme()): the decoder opens "IQTCP:..." as the stream "iqtcp:..." is, and "IFAUDIO" as
   the IF audio input. "./ifaudio" stays a file name. */
dsd_fixed_stream_kind
input_fixed_stream_kind(const QString& input) {
    QByteArray spec = input.toUtf8();
    dsd_input_spec_normalize_scheme(spec.data());
    return dsd_opts_audio_in_dev_fixed_stream_kind(spec.constData());
}

/* The fixed live stream input the extra options @p tokens pick (issues #743, #947), DSD_FIXED_STREAM_NONE for none:
   the first -i the decoder reads whose value names one (an iqtcp:, iqudp: or ifaudio spec, input_fixed_stream_kind()),
   read as option_tokens() reads the options. */
dsd_fixed_stream_kind
extra_fixed_stream_kind(const QString& tokens) {
    const QStringList split = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QStringList options;
    QStringList inputs;
    short_option_tokens(long_option_tokens(split, &options), &options, QLatin1Char('i'), &inputs);
    for (const QString& input : inputs) {
        const dsd_fixed_stream_kind kind = input_fixed_stream_kind(input);
        if (kind != DSD_FIXED_STREAM_NONE) {
            return kind;
        }
    }
    return DSD_FIXED_STREAM_NONE;
}

/** @brief Whether @p token is the long option @p name, alone or in its "=value" form. */
bool
long_option_is(const QString& token, QLatin1String name) {
    return token == name
           || (token.startsWith(name) && token.size() > name.size() && token.at(name.size()) == QLatin1Char('='));
}

/**
 * @brief Whether the extra options the user typed name the CRC policy themselves.
 *
 * -F or --strict-crc there wins over the app's Relaxed CRC preference: the app adds no -F of its own beside it.
 */
bool
extra_sets_crc(const QString& tokens) {
    const QStringList split = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    return split.contains(QStringLiteral("-F")) || split.contains(QStringLiteral("--strict-crc"));
}

/**
 * @brief Effective bias-tee setting from the per-system tri-state.
 *
 * -1 follows the app-wide preference, 0 is explicitly off, 1 explicitly on. An
 * explicit off must win over a global on: the wizard's switch is the operator
 * saying this dongle or antenna must not be fed the tee's 4.5 V. A legacy bool
 * (stores written before the tri-state) reads true as explicit-on and false as
 * follow — false was the untouched default, which always followed the pref.
 */
bool
bias_tee_effective(const QVariant& stored, bool prefDefault) {
    if (stored.typeId() == QMetaType::Bool) {
        return stored.toBool() || prefDefault;
    }
    const int mode = stored_int_or(stored, -1);
    if (mode == 0) {
        return false;
    }
    if (mode == 1) {
        return true;
    }
    return prefDefault;
}

/** @brief The system's PPM override, or the app-wide default, '+' sign stripped. */
QString
normalized_ppm(const QVariantMap& system, const SessionArgPrefs& prefs) {
    QString ppm = system.value(QStringLiteral("ppm")).toString().trimmed();
    if (ppm.isEmpty()) {
        ppm = QString::number(prefs.ppm);
    }
    // An explicit '+' sign (an older wizard's IntValidator took one, and the
    // system and scan list editors still accept it) means the same thing, but
    // the shape check would refuse it: drop it rather than make "+5" a saved
    // system that can never start.
    if (ppm.startsWith(QLatin1Char('+'))) {
        ppm.remove(0, 1);
    }
    return ppm;
}

/** Resolve the optional system override before any argv is emitted. */
bool
resolve_hangtime(const QVariantMap& system, const SessionArgPrefs& prefs, double& seconds) {
    const QString overrideText = system.value(QStringLiteral("hangtime")).toString().trimmed();
    bool ok = true;
    seconds = overrideText.isEmpty() ? prefs.hangtimeSec : overrideText.toDouble(&ok);
    return ok && std::isfinite(seconds) && seconds >= 0.0 && seconds <= 30.0;
}

/**
 * @brief Snap a requested bandwidth to the DSP bandwidths an Airspy takes: the nearest one (the narrower of two as
 * near), or the 48 kHz default for none (0 or less) and for one wider than the widest, as a USB radio runs a value it
 * does not take (issue #806: never a silent jump to 72 kHz for a mistyped 100).
 */
int
airspy_bandwidth(int requested) {
    if (requested <= 0 || requested > DSD_ANALOG_AIRSPY_DSP_BW_MAX_KHZ) {
        return DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ;
    }
    return dsd_analog_rtl_dsp_bw_nearest(requested, DSD_ANALOG_AIRSPY_DSP_BW_MAX_KHZ);
}

/* The app's default squelch (issue #899): the decoder runs it on each analog channel of a radio input while nothing
   sets a squelch, and nowhere else (digital channels, audio input), so every start carries it whatever the saved
   source: the input the decoder opens decides, and an Advanced -i or --iq-replay can make it a radio. A default of Off
   passes nothing (the decoder takes only auto[+N] or noise[+N]). Before the extra options and the saved squelch
   (radio_settings_append()), which win as any --squelch does. */
void
append_squelch_default_args(QStringList& args, const SessionArgPrefs& prefs) {
    if (prefs.squelchDefault == QLatin1String("off")) {
        return;
    }
    const QString setting = app_squelch_default_valid(prefs.squelchDefault) ? prefs.squelchDefault
                                                                            : QString::fromLatin1(kAppSquelchDefault);
    args << QStringLiteral("--squelch-analog-default") << setting;
}

/* "-i airspy:..." and an --airspy-* option for each of the system's Airspy settings. On a start the app receiver
   replaced (issue #924, @p everyKey) every setting is written, the engine's default for one the receiver leaves out
   (the bias tee off among them), and the serial always: "--airspy-serial=" for any Airspy, which the engine reads as
   the first device. Written last, they are the settings the session runs whatever an extra option or a config file
   says. */
void
append_airspy_args(QStringList& args, const QVariantMap& system, const QString& tail, bool everyKey) {
    const QStringList fields = tail.split(QLatin1Char(':'));
    args << QStringLiteral("-i")
         << QStringLiteral("airspy:%1:%2:%3:%4")
                .arg(fields.value(1), QString::number(airspy_bandwidth(fields.value(4).toInt())), fields.value(5),
                     fields.value(6));
    const QVariantMap native = system.value(QStringLiteral("airspy")).toMap();
    const QVariantMap defaults = app_receiver_airspy_defaults();
    for (const auto& key : app_receiver_airspy_keys()) {
        QString value;
        if (native.contains(key)) {
            value = everyKey && key != QLatin1String("serial") ? app_receiver_airspy_value(key, native.value(key))
                                                               : native.value(key).toString();
        } else if (everyKey) {
            value = defaults.value(key).toString();
        } else {
            continue;
        }
        QString flag = QStringLiteral("--airspy-") + key;
        flag.replace(QLatin1Char('_'), QLatin1Char('-'));
        if (value.isEmpty() && everyKey) {
            // An empty value as its own argument is easy to lose on the way to the decoder: the attached form.
            args << flag + QLatin1Char('=');
        } else {
            args << flag << value;
        }
    }
}

/** @brief Append "-i <spec>" for the system's source type; @p appReceiver: append_airspy_args()' every key. */
void
append_input_args(QStringList& args, const QVariantMap& system, const QString& sourceType, const QString& tail,
                  bool bias, bool appReceiver) {
    if (sourceType == QLatin1String("airspy")) {
        append_airspy_args(args, system, tail, appReceiver);
    } else if (sourceType == QLatin1String("usb")) {
        // A serial goes in the explicit form, so one such as "1090" is never read as an index; the build refused one
        // no spec can carry (SessionArgsError::RtlSerial) before this.
        const QString serial = system.value(QStringLiteral("rtlSerial")).toString();
        QString spec = (serial.isEmpty() ? QStringLiteral("rtl:0") : QStringLiteral("rtl:serial=") + serial) + tail;
        if (bias) {
            spec += QLatin1String(":bias");
        }
        args << QStringLiteral("-i") << spec;
    } else if (sourceType == QLatin1String("rtltcp")) {
        // The engine parses a trailing bias token on rtltcp specs exactly as it
        // does on rtl ones; a remote dongle feeding an LNA needs it just as much.
        // The host is spliced into the ':'-delimited spec verbatim, so stray
        // whitespace from the soft keyboard or a paste must be trimmed here —
        // "10.0.2.2 " resolves to nothing and the start fails opaquely.
        QString spec = QStringLiteral("rtltcp:%1:%2")
                           .arg(system.value(QStringLiteral("host")).toString().trimmed(),
                                QString::number(stored_int_or(system.value(QStringLiteral("port")), 0)))
                       + tail;
        if (bias) {
            spec += QLatin1String(":bias");
        }
        args << QStringLiteral("-i") << spec;
    } else if (sourceType == QLatin1String("udp")) {
        args << QStringLiteral("-i")
             << QStringLiteral("udp:0.0.0.0:%1").arg(stored_int_or(system.value(QStringLiteral("port")), 0));
    } else if (sourceType == QLatin1String("tcp")) {
        args << QStringLiteral("-i")
             << QStringLiteral("tcp:%1:%2")
                    .arg(system.value(QStringLiteral("host")).toString().trimmed(),
                         QString::number(stored_int_or(system.value(QStringLiteral("port")), 0)));
    } else if (!system.value(QStringLiteral("filePath")).toString().isEmpty()) {
        /* No file named: the extra options choose the input (session_args_source_error() refuses one that does not),
           so no empty -i is passed ahead of theirs (issue #1037 refuses an empty value). */
        args << QStringLiteral("-i") << stored_path_arg(system.value(QStringLiteral("filePath")).toString());
    }
}

/**
 * @brief Append the per-system CSV paths as discrete argv elements.
 *
 * Discrete, not folded into extraArgs: the extras field is whitespace-split
 * with no quoting, so an imported file whose display name carries a space
 * ("chan map.csv") only survives as its own element.
 */
void
append_csv_args(QStringList& args, const QVariantMap& system) {
    const QString chan = system.value(QStringLiteral("chanCsvPath")).toString();
    if (!chan.isEmpty()) {
        args << QStringLiteral("-C") << stored_path_arg(chan);
    }
    const QString group = system.value(QStringLiteral("groupCsvPath")).toString();
    if (!group.isEmpty()) {
        args << QStringLiteral("-G") << stored_path_arg(group);
    }
    const QString key = system.value(QStringLiteral("keyCsvPath")).toString();
    if (!key.isEmpty()) {
        args << (system.value(QStringLiteral("keyCsvHex")).toBool() ? QStringLiteral("-K") : QStringLiteral("-k"))
             << stored_path_arg(key);
    }
    const QString bandplan = system.value(QStringLiteral("p25BandplanCsvPath")).toString();
    if (!bandplan.isEmpty()) {
        args << QStringLiteral("--p25-bandplan") << stored_path_arg(bandplan);
    }
    const QString src = system.value(QStringLiteral("srcCsvPath")).toString();
    if (!src.isEmpty()) {
        args << QStringLiteral("--src-csv") << stored_path_arg(src);
    }
}

/* Where the decoder's long-option scan of @p args stops: the index of the first "--" that is no long option's value
   (long_option_tokens() hands it on with everything after it), or the size. */
qsizetype
long_options_end(const QStringList& args) {
    QStringList options;
    const QStringList rest = long_option_tokens(args, &options);
    const qsizetype terminator = rest.indexOf(QStringLiteral("--"));
    return terminator < 0 ? args.size() : args.size() - (rest.size() - terminator);
}

/* Discussion #900 F3: the file the start wrote from the saved system's DMR Tier III channels, after every option the
   user typed: the decoder keeps the last --dmr-chan-overrides, so the saved channels win over one in the extra options.
   Before a "--" among them, which ends the options the decoder reads. */
void
append_dmr_channels_args(QStringList& args, const QVariantMap& system, TypedRuns* runs) {
    const QString overrides = system.value(QStringLiteral("dmrChanOverridesPath")).toString();
    if (!overrides.isEmpty()) {
        const qsizetype at = long_options_end(args);
        args.insert(at, stored_path_arg(overrides));
        args.insert(at, QStringLiteral("--dmr-chan-overrides"));
        shift_typed_runs(runs, at, 2);
    }
}

/**
 * @brief Append the call recording the app owns (issue #708), before the extra options: the store's folder and its
 * journal always, so a -P among the extra options records into a folder the app manages, then -P,
 * --record-unknown-only, the analog pause hold (--analog-record-max-gap-ms, issue #756) and the NFM pre-roll
 * (--analog-record-preroll-ms, issue #668) as the preferences say.
 * Nothing without a folder.
 */
void
append_recording_args(QStringList& args, const SessionArgPrefs& prefs) {
    if (prefs.recordingFolder.isEmpty()) {
        return;
    }
    args << QStringLiteral("-7") << stored_path_arg(prefs.recordingFolder) << QStringLiteral("--wav-journal")
         << stored_path_arg(prefs.recordingFolder + QLatin1Char('/') + QLatin1String(kRecordingJournalFileName));
    // Unknown-only travels with -P: with Record calls off, the switch Settings shows disabled must not filter a
    // recording the user's own extra options make (-w, an extra -P, MBE capture).
    if (prefs.recordCalls) {
        args << QStringLiteral("-P");
        if (prefs.recordUnknownOnly) {
            args << QStringLiteral("--record-unknown-only");
        }
        // Always, off included, so the session holds what Settings shows. An extra option comes later and wins;
        // Settings then shuts the row, with a note that says so.
        args << QStringLiteral("--analog-record-max-gap-ms") << QString::number(prefs.analogMaxGapMs);
        args << QStringLiteral("--analog-record-preroll-ms") << QString::number(prefs.analogPrerollMs);
    }
}

/**
 * @brief Append a Record start's one-shot I/Q capture (issue #940): six elements, the path whole, in the backend's
 * native format and under the app's limit. Nothing without a path.
 */
void
append_capture_args(QStringList& args, const SessionArgPrefs& prefs) {
    if (prefs.iqCapturePath.isEmpty()) {
        return;
    }
    args << QStringLiteral("--iq-capture") << stored_path_arg(prefs.iqCapturePath)
         << QStringLiteral("--iq-capture-format") << QStringLiteral("auto") << QStringLiteral("--iq-capture-max-mb")
         << QString::number(prefs.iqCaptureMaxMb);
}

/** @brief Append the decode chip, trunking, policy flags, call recording, and extra CLI args; @p runs gets where the
 *         decode flag's and the two extra-option fields' tokens went (issue #1044). */
void
append_flag_args(QStringList& args, const QVariantMap& system, const SessionArgPrefs& prefs, double hangtime,
                 TypedRuns* runs) {
    // A chip may carry several flags, so split rather than push whole.
    const QStringList decodeFlag = typed_tokens(system.value(QStringLiteral("decodeFlag")).toString());
    note_typed_run(runs, TypedRunKind::Decode, args.size(), decodeFlag.size());
    args << decodeFlag;
    if (system.value(QStringLiteral("trunking")).toBool()) {
        args << QStringLiteral("-T");
    }
    args << (prefs.persistTgLockouts ? QStringLiteral("--tg-lockout-persist") : QStringLiteral("--tg-lockout-session"));
    if (prefs.skipEncrypted) {
        args << QStringLiteral("--enc-lockout");
    }
    if (prefs.autoPpm && system.value(QStringLiteral("sourceType")).toString() != QLatin1String("airspy")) {
        args << QStringLiteral("--auto-ppm");
    }
    args << QStringLiteral("-t") << QString::number(hangtime, 'f', 1);
    // Issue #1044 (B7): each field's tokens as its gates read them (typed_tokens()), the source's then the app's.
    QStringList systemExtra;
    QStringList appExtra;
    joined_extra_tokens(system.value(QStringLiteral("extraArgs")).toString(), prefs.extraArgs, &systemExtra, &appExtra);
    if (prefs.relaxedCrc && !extra_sets_crc((systemExtra + appExtra).join(QLatin1Char(' ')))) {
        args << QStringLiteral("-F");
    }
    append_recording_args(args, prefs);
    append_capture_args(args, prefs);
    note_typed_run(runs, TypedRunKind::System, args.size(), systemExtra.size());
    args << systemExtra;
    note_typed_run(runs, TypedRunKind::App, args.size(), appExtra.size());
    args << appExtra;
}

void
append_key_args(QStringList& args, int keyIndex, const QString& keyType, const QString& keyValue, int force) {
    if (keyIndex >= 0) {
        const QStringList flags{QStringLiteral("-b"),
                                QStringLiteral("-H"),
                                QStringLiteral("-1"),
                                QStringLiteral("-R"),
                                QStringLiteral("--m17-scrambler-key"),
                                QStringLiteral("--m17-aes-key")};
        args << flags[keyIndex] << session_args_key_value_normalize(keyType, keyValue);
    }
    if (force != 0) {
        args << (force == 1 ? QStringLiteral("-4") : QStringLiteral("-0"));
    }
}

SessionArgsError
validate_key_args(const QVariantMap& system, const QString& keyType, const QString& keyValue, int keyIndex) {
    if ((!keyType.isEmpty() || !keyValue.isEmpty())
        && !system.value(QStringLiteral("keyCsvPath")).toString().isEmpty()) {
        return SessionArgsError::KeyConflict;
    }
    if (!session_args_key_valid(keyType, keyValue)) {
        const SessionArgsError reasons[] = {SessionArgsError::KeyBasic,        SessionArgsError::KeyHex,
                                            SessionArgsError::KeyRc4,          SessionArgsError::KeyScrambler,
                                            SessionArgsError::KeyM17Scrambler, SessionArgsError::KeyM17Aes};
        return keyIndex < 0 ? SessionArgsError::KeyType : reasons[keyIndex];
    }
    int force = 0;
    const bool forceOk = stored_int(system.value(QStringLiteral("encForceKey"), 0), &force);
    if (!forceOk || force < 0 || force > 2) {
        return SessionArgsError::ForceKey;
    }

    return SessionArgsError::None;
}

} // namespace

bool
session_args_extra_safe(const QString& tokens) {
    const auto split = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    /* A start hold (issue #644) is for one start, which session_args_with_scan_hold() gives it; extra options are
       saved, and would hold every start after it. */
    return std::none_of(split.cbegin(), split.cend(), [](const QString& token) {
        return short_option_grouped(token) || token == QLatin1String("--show-keys")
               || token.startsWith(QLatin1String("--show-keys="))
               || long_option_is(token, QLatin1String("--trunk-scan-hold"));
    });
}

bool
session_args_scan_extra_safe(const QString& tokens) {
    if (!session_args_extra_safe(tokens)) {
        return false;
    }
    const auto parts = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    const QStringList prefixes{"-C",
                               "-Y",
                               "-T",
                               "-i",
                               "-f",
                               "-m",
                               "--trunk-scan",
                               "--p25-bandplan",
                               "--iq-replay",
                               "--scan-voice-only",
                               "--no-scan-voice-only",
                               "--scan-skip-silent",
                               "--no-scan-skip-silent"};
    /* The Skip silent channels box owns the switch, not how long the check reads (issue #834): the extra options may
       set that length for the session, its value checked where the decoder parses it. */
    return std::none_of(parts.cbegin(), parts.cend(), [&prefixes](const QString& token) {
        return !long_option_is(token, QLatin1String("--scan-skip-silent-ms"))
               && std::any_of(prefixes.cbegin(), prefixes.cend(),
                              [&token](const QString& prefix) { return token.startsWith(prefix); });
    });
}

SessionArgsError
session_args_recording_extra_error(const QString& tokens, bool recordCalls, bool noStorage) {
    const QStringList options = option_tokens(tokens);
    const bool owned = std::any_of(options.cbegin(), options.cend(), [](const QString& token) {
        return token == QLatin1String("-7") || long_option_is(token, QLatin1String("--wav-journal"))
               || long_option_is(token, QLatin1String("--rdio-api-delete-after-upload"));
    });
    if (owned) {
        return SessionArgsError::CallRecordingOption;
    }
    if (recordCalls && options.contains(QStringLiteral("-w"))) {
        return SessionArgsError::CallRecordingStaticWav;
    }
    return noStorage && options.contains(QStringLiteral("-P")) ? SessionArgsError::CallRecordingNoStorage
                                                               : SessionArgsError::None;
}

SessionArgsError
session_args_window_extra_error(const QString& tokens) {
    static constexpr std::array names{QLatin1String("--frontend"),
                                      QLatin1String("--config"),
                                      QLatin1String("--no-config"),
                                      QLatin1String("--profile"),
                                      QLatin1String("--strict-config"),
                                      QLatin1String("--print-config"),
                                      QLatin1String("--validate-config"),
                                      QLatin1String("--dump-config-template"),
                                      QLatin1String("--list-profiles"),
                                      QLatin1String("--interactive-setup"),
                                      QLatin1String("--iq-info"),
                                      QLatin1String("--rtl-list"),
                                      QLatin1String("--airspy-list"),
                                      QLatin1String("--calc-lcn"),
                                      QLatin1String("--api"),
                                      QLatin1String("--api-bind"),
                                      QLatin1String("--api-token"),
                                      QLatin1String("--api-token-file")};
    const QStringList options = option_tokens(tokens);
    const bool owned = std::any_of(options.cbegin(), options.cend(), [](const QString& token) {
        return token == QLatin1String("-N") || token == QLatin1String("-o") || token == QLatin1String("-h")
               || token == QLatin1String("-O")
               || std::any_of(names.cbegin(), names.cend(),
                              [&token](QLatin1String name) { return long_option_is(token, name); });
    });
    return owned ? SessionArgsError::WindowOption : SessionArgsError::None;
}

SessionArgsError
session_args_capture_extra_error(const QString& tokens) {
    const QStringList options = option_tokens(tokens);
    const bool owned = std::any_of(options.cbegin(), options.cend(), [](const QString& token) {
        return long_option_is(token, QLatin1String("--iq-capture"))
               || long_option_is(token, QLatin1String("--iq-capture-format"))
               || long_option_is(token, QLatin1String("--iq-capture-max-mb"));
    });
    return owned ? SessionArgsError::IqCaptureOption : SessionArgsError::None;
}

/* Whether the extra options @p tokens set the long option @p name, in either of its forms. */
namespace {
bool
extra_sets_long_option(const QString& tokens, QLatin1String name) {
    const QStringList options = option_tokens(tokens);
    return std::any_of(options.cbegin(), options.cend(),
                       [name](const QString& token) { return long_option_is(token, name); });
}
} // namespace

bool
session_args_extra_sets_pause_hold(const QString& tokens) {
    // As the app's field is read on its own today: split, not trimmed (a word that starts with a no-break space is no
    // option, whatever field precedes it).
    return extra_sets_long_option(scan_extra_tokens(tokens).join(QLatin1Char(' ')),
                                  QLatin1String("--analog-record-max-gap-ms"));
}

bool
session_args_extra_sets_preroll(const QString& tokens) {
    return extra_sets_long_option(scan_extra_tokens(tokens).join(QLatin1Char(' ')),
                                  QLatin1String("--analog-record-preroll-ms"));
}

namespace {

/* Whether the long option @p token, which takes the next argument unless that starts with '-'
   (DSD_CLI_LONG_NEXT_NON_OPTION), finds no value it can take there: the field ends, or an option follows. The CLI's
   tables say which such options do without one (dsd_cli_long_option_value_optional(): --config, --validate-config). */
bool
long_option_misses_value(const QString& token, const QStringList& split, qsizetype i) {
    const bool hasNext = i + 1 < split.size();
    if (hasNext && !split.at(i + 1).startsWith(QLatin1Char('-'))) {
        return false;
    }
    return !dsd_cli_long_option_value_optional(token.toUtf8().constData());
}

/* session_args_extra_incomplete()'s long-option pass, as long_option_tokens() takes the long options out: true for a
   "--" that is no long option's value, or a long option that needs a value without one; @p rest gets what getopt
   reads. */
bool
long_pass_incomplete(const QStringList& split, QStringList* rest) {
    qsizetype next = 0;
    for (qsizetype i = 0; i < split.size(); i = next) {
        next = i + 1;
        const QString& token = split.at(i);
        if (token == QLatin1String("--")) {
            return true;
        }
        const dsd_cli_long_arity arity = dsd_cli_long_option_arity(token.toUtf8().constData());
        const bool hasNext = next < split.size();
        if (arity == DSD_CLI_LONG_UNKNOWN) {
            rest->append(token);
        } else if (arity == DSD_CLI_LONG_NEXT) {
            if (!hasNext) {
                return true;
            }
            ++next;
        } else if (arity == DSD_CLI_LONG_NEXT_NON_OPTION) {
            if (long_option_misses_value(token, split, i)) {
                return true;
            }
            if (hasNext && !split.at(next).startsWith(QLatin1Char('-'))) {
                ++next;
            }
        }
    }
    return false;
}

/* session_args_extra_incomplete()'s getopt pass over @p rest, as short_option_tokens() reads it: true when the last
   option getopt reads takes a value it would find only after the field. */
bool
short_pass_incomplete(const QStringList& rest) {
    qsizetype next = 0;
    for (qsizetype i = 0; i < rest.size(); i = next) {
        next = i + 1;
        const QString& token = rest.at(i);
        if (token.size() < 2 || !token.startsWith(QLatin1Char('-')) || token.startsWith(QLatin1String("--"))) {
            continue;
        }
        for (qsizetype at = 1; at < token.size(); ++at) {
            const QChar letter = token.at(at);
            if (!short_known(letter)) {
                return false;
            }
            if (short_takes_value(letter)) {
                if (at + 1 == token.size()) {
                    if (next >= rest.size()) {
                        return true;
                    }
                    ++next;
                }
                break;
            }
        }
    }
    return false;
}

} // namespace

bool
session_args_extra_incomplete(const QString& tokens) {
    const QStringList split = tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QStringList rest;
    return long_pass_incomplete(split, &rest) || short_pass_incomplete(rest);
}

/* The scan list's own wording of the endpoint rule (session_args_endpoint_error()). */
static QString
validateScanEndpoint(const QVariantMap& list) {
    if (list.value("sourceType") == "rtltcp"
        && !session_args_endpoint_error(list.value("host").toString(), list.value("port")).isEmpty()) {
        return QStringLiteral("Enter an RTL-TCP host and port from 1 to 65535.");
    }
    return {};
}

static QString
validateScanTuner(const QVariantMap& list) {
    for (const auto& field : {"gainDb", "bandwidthKhz", "biasTee"}) {
        const QVariant stored = list.value(field, -1);
        if (QString(field) == "biasTee" && stored.typeId() == QMetaType::Bool) {
            continue;
        }
        bool ok = false;
        const int value = stored.toString().toInt(&ok);
        if (!ok || value < -1 || (QString(field) == "gainDb" && value > 49)
            || (QString(field) == "biasTee" && value > 1)) {
            return QStringLiteral(
                "Enter whole-number tuner settings: gain -1..49, bandwidth -1 or nonnegative, bias tee -1..1.");
        }
    }
    return {};
}

/* One --trunk-scan per list (issue #697): the list numbers the engine gives them are their order here. */
static void
appendScanOptions(QStringList& args, const QVariantMap& list, const QStringList& csvPaths, const SessionArgPrefs& prefs,
                  TypedRuns* runs) {
    for (const auto& csvPath : csvPaths) {
        args << QStringLiteral("--trunk-scan") << stored_path_arg(csvPath);
    }
    for (const auto& field : {"groupCsvPath", "srcCsvPath"}) {
        if (!list.value(field).toString().isEmpty()) {
            args << (QString(field) == "groupCsvPath" ? QStringLiteral("-G") : QStringLiteral("--src-csv"))
                 << stored_path_arg(list.value(field).toString());
        }
    }
    if (stored_int_or(list.value("defaultDwellMs"), 0) != 0) {
        args << QStringLiteral("--trunk-scan-dwell-ms") << list.value("defaultDwellMs").toString();
    }
    if (stored_int_or(list.value("defaultHoldMs"), 0) != 0) {
        args << QStringLiteral("--trunk-scan-activity-hold-ms") << list.value("defaultHoldMs").toString();
    }
    /* The list's boxes own voice-only and skip-silent (issue #834): off, or a list saved before the setting existed,
       says so over a config file the extra options may load with --config, which the decoder reads before the command
       line. */
    args << (list.value("voiceOnly").toBool() ? QStringLiteral("--scan-voice-only")
                                              : QStringLiteral("--no-scan-voice-only"));
    args << (list.value("skipSilent").toBool() ? QStringLiteral("--scan-skip-silent")
                                               : QStringLiteral("--no-scan-skip-silent"));
    if (prefs.skipEncrypted) {
        args << QStringLiteral("--enc-lockout");
    }
    if (prefs.autoPpm && list.value(QStringLiteral("sourceType")).toString() != QLatin1String("airspy")) {
        args << QStringLiteral("--auto-ppm");
    }
    /* The configured Relaxed CRC a row's own -F or --strict-crc runs over while it is on air. */
    if (prefs.relaxedCrc && !extra_sets_crc(prefs.extraArgs)) {
        args << QStringLiteral("-F");
    }
    const QStringList extra = scan_extra_tokens(prefs.extraArgs);
    note_typed_run(runs, TypedRunKind::App, args.size(), extra.size());
    args << extra;
}

QStringList
session_args_scan_build(const QVariantMap& list, const QString& firstFreqMhz, const QString& csvPath,
                        const SessionArgPrefs& prefs, QString* error) {
    return session_args_scan_build_lists(list, firstFreqMhz, QStringList{csvPath}, prefs, error);
}

QString
session_args_scan_extras_error(const SessionArgPrefs& prefs) {
    const SessionArgPrefs typed = typed_scan_prefs(prefs);
    if (!session_args_scan_extra_safe(typed.extraArgs)) {
        return session_args_error_text(SessionArgsError::UnsafeOption);
    }
    if (session_args_extra_incomplete(typed.extraArgs)) {
        return session_args_error_text(SessionArgsError::ExtraIncomplete);
    }
    if (session_args_capture_extra_error(typed.extraArgs) != SessionArgsError::None) {
        return session_args_error_text(SessionArgsError::IqCaptureOption);
    }
    const SessionArgsError recording =
        session_args_recording_extra_error(typed.extraArgs, typed.recordCalls, typed.recordingUnavailable);
    return session_args_error_text(recording == SessionArgsError::None && typed.desktopWindow
                                       ? session_args_window_extra_error(typed.extraArgs)
                                       : recording);
}

/* Why a scan session over @p csvPaths cannot be built from @p list and @p prefs, or empty: the extra options, the
   call recording they would take over, the endpoint and the tuner fields, and 1 to DSD_TRUNK_SCAN_MAX_LISTS lists. */
static QString
scanBuildRefusal(const QVariantMap& list, const QStringList& csvPaths, const SessionArgPrefs& prefs) {
    QString extras = session_args_scan_extras_error(prefs);
    if (!extras.isEmpty()) {
        return extras;
    }
    if (csvPaths.isEmpty() || csvPaths.size() > DSD_TRUNK_SCAN_MAX_LISTS) {
        return QStringLiteral("Scan from 1 to %1 lists at once.").arg(DSD_TRUNK_SCAN_MAX_LISTS);
    }
    const QString validation = validateScanEndpoint(list);
    return validation.isEmpty() ? validateScanTuner(list) : validation;
}

namespace {
QStringList build_session_args(const QVariantMap& input, const SessionArgPrefs& prefs, SessionArgsError* error,
                               QString* message, QStringList* receiverTail, TypedRuns* runs);
SessionArgsError argv_structure_error(const QStringList& args, const QVariantMap& system, const TypedRuns& runs,
                                      SessionArgsFault* fault);
} // namespace

QStringList
session_args_scan_build_lists(const QVariantMap& list, const QString& firstFreqMhz, const QStringList& csvPaths,
                              const SessionArgPrefs& prefs, QString* error, bool tetraTargets,
                              SessionArgsFault* fault) {
    if (error) {
        error->clear();
    }
    const SessionArgPrefs typed = typed_scan_prefs(prefs);
    // Issue #924: the list's tuner is the app receiver while one is set; a resolved list stays as it is.
    const QVariantMap resolved = session_args_apply_app_receiver(list, typed.appReceiver);
    QString refusal = session_args_error_text(session_args_scan_preflight_error(resolved, typed));
    if (refusal.isEmpty()) {
        refusal = scanBuildRefusal(resolved, csvPaths, typed);
    }
    if (refusal.isEmpty()) {
        refusal = session_args_scan_list_rate_error(resolved, tetraTargets, typed.bandwidthKhz);
    }
    if (!refusal.isEmpty()) {
        if (error) {
            *error = std::move(refusal);
        }
        return {};
    }
    QVariantMap tuner;
    for (const auto& field : {"sourceType", "host", "port", "rtlSerial", "gainDb", "ppm", "bandwidthKhz", "biasTee",
                              "airspy", "appReceiver"}) {
        if (resolved.contains(field)) {
            tuner[field] = resolved.value(field);
        }
    }
    tuner["freqMhz"] = firstFreqMhz;
    /* Issue #890 (D3): App default runs a session with TETRA DMO targets at the rate TETRA decodes at. */
    if (tetraTargets && stored_int_or(resolved.value("bandwidthKhz"), -1) <= 0) {
        tuner["bandwidthKhz"] = QVariant(DSD_TETRA_DSP_BW_KHZ);
    }
    SessionArgsError reason;
    SessionArgPrefs tunerPrefs = typed;
    tunerPrefs.skipEncrypted = false;
    tunerPrefs.autoPpm = false;
    tunerPrefs.relaxedCrc = false;
    tunerPrefs.extraArgs.clear();
    // The tuner's build names the call recording (the list's folder), before the scan options and the extra options.
    // The app receiver's options come after them all (issue #924), so the app's extra options cannot replace them.
    QStringList receiverTail;
    QStringList args = build_session_args(tuner, tunerPrefs, &reason, nullptr, &receiverTail, nullptr);
    if (reason != SessionArgsError::None) {
        if (error) {
            *error = session_args_error_text(reason);
        }
        return {};
    }
    TypedRuns runs;
    appendScanOptions(args, resolved, csvPaths, typed, &runs);
    args << receiverTail;
    SessionArgsFault found;
    args = structure_checked(args, tuner, runs, typed, &reason, &found);
    if (reason != SessionArgsError::None) {
        if (error) {
            *error = session_args_structure_text(found, QString(), true);
        }
        if (fault != nullptr) {
            *fault = std::move(found);
        }
    }
    return args;
}

bool
session_args_scan_hold_id_valid(const QString& targetId) {
    const QByteArray id = targetId.toUtf8();
    const bool control =
        std::any_of(targetId.cbegin(), targetId.cend(), [](QChar ch) { return ch.category() == QChar::Other_Control; });
    return !id.isEmpty() && id.size() < static_cast<qsizetype>(sizeof(dsd_opts::trunk_scan_hold_id)) && !control;
}

QStringList
session_args_with_scan_hold(const QStringList& args, const QString& targetId) {
    const qsizetype list = args.lastIndexOf(QStringLiteral("--trunk-scan"));
    if (!session_args_scan_hold_id_valid(targetId) || list < 0 || list + 1 >= args.size()) {
        return {};
    }
    QStringList held = args;
    held.insert(list + 2, targetId);
    held.insert(list + 2, QStringLiteral("--trunk-scan-hold"));
    return held;
}

namespace {

/* The last -i value getopt reads in @p argv, normalized as -i normalizes its scheme (dsd_input_spec_normalize_scheme());
   empty for none. @p replay: whether the long-option pass reads an --iq-replay (either form) there, which the decoder
   opens in place of any -i (dsd_parse_args(); Android's UsbReceiverKind.inputOfArgs() reads it so too). */
QString
last_input_spec(const QStringList& argv, bool* replay) {
    QStringList options;
    QStringList inputs;
    short_option_tokens(long_option_tokens(argv, &options), &options, QLatin1Char('i'), &inputs);
    *replay = std::any_of(options.cbegin(), options.cend(),
                          [](const QString& token) { return long_option_is(token, QLatin1String("--iq-replay")); });
    if (inputs.isEmpty()) {
        return {};
    }
    QByteArray spec = inputs.constLast().toUtf8();
    dsd_input_spec_normalize_scheme(spec.data());
    return QString::fromUtf8(spec);
}

} // namespace

QVariantMap
session_args_receiver_of_map(const QVariantMap& map) {
    // Gate r4 R22: the receiver the app builds, read from the map; nothing is read back from an argv.
    const QString kind = map.value(QStringLiteral("sourceType")).toString();
    const bool endpoint = kind == QLatin1String("rtltcp") || kind == QLatin1String("tcp");
    QVariantMap receiver{
        {QStringLiteral("kind"), kind},
        {QStringLiteral("rtlSerial"),
         kind == QLatin1String("usb") ? map.value(QStringLiteral("rtlSerial")).toString() : QString()},
        {QStringLiteral("host"), endpoint ? map.value(QStringLiteral("host")).toString().trimmed() : QString()},
        {QStringLiteral("port"),
         endpoint || kind == QLatin1String("udp") ? stored_int_or(map.value(QStringLiteral("port")), 0) : 0},
        {QStringLiteral("airspy"),
         kind == QLatin1String("airspy") ? map.value(QStringLiteral("airspy")).toMap() : QVariantMap()}};
    if (kind == QLatin1String("file")) {
        receiver.insert(QStringLiteral("filePath"), map.value(QStringLiteral("filePath")).toString());
    }
    return receiver;
}

QVariantMap
session_args_start_receiver(const QVariantMap& target, const SessionArgPrefs& prefs) {
    const QVariantMap receiver =
        session_args_receiver_of_map(session_args_apply_app_receiver(target, prefs.appReceiver));
    const QString kind = receiver.value(QStringLiteral("kind")).toString();
    const QString serial =
        kind == QLatin1String("usb")
            ? receiver.value(QStringLiteral("rtlSerial")).toString()
            : receiver.value(QStringLiteral("airspy")).toMap().value(QStringLiteral("serial")).toString();
    QVariantMap start{{QStringLiteral("kind"), kind}, {QStringLiteral("serial"), serial}};
    if (kind == QLatin1String("file")) {
        start.insert(QStringLiteral("filePath"), receiver.value(QStringLiteral("filePath")));
    }
    return start;
}

quint32
session_args_freq_hz(const QString& freqMhz) {
    /* The start path splices "<text>M" into the rtl spec; freq_mhz_hz() reads it so, shared with the saved systems. */
    return freq_mhz_hz(freqMhz);
}

bool
session_args_freq_valid(const QString& freqMhz) {
    return session_args_freq_hz(freqMhz) != 0U;
}

bool
session_args_rtl_serial_valid(const QString& serial) {
    return app_receiver_rtl_serial_valid(serial);
}

QString
session_args_endpoint_error(const QString& host, const QVariant& port) {
    return app_receiver_endpoint_error(host, port);
}

/* The -i spec type a radio source's session opens, which the engine's rate policy classifies; nullptr for a source
   with no DSP rate. */
static const char*
radio_spec_type(const QString& source) {
    if (source == QLatin1String("usb")) {
        return "rtl";
    }
    if (source == QLatin1String("rtltcp")) {
        return "rtltcp";
    }
    return source == QLatin1String("airspy") ? "airspy" : nullptr;
}

/* The DSP rate a radio of @p sourceType asked for @p requestedKhz runs at: the engine's rate policy at the bandwidth
   its spec carries (session_args_dsp_bandwidth_khz()). Every live radio runs at its DSP bandwidth, an Airspy's capture
   rate stepped to it (issue #806); rate 0 for a source with no DSP rate. */
static dsd_input_dsp_rate
radio_dsp_rate(const QString& sourceType, int requestedKhz) {
    const char* spec = radio_spec_type(sourceType);
    if (spec == nullptr) {
        return dsd_input_dsp_rate{DSD_ANALOG_RATE_RTL_BW, 0};
    }
    return dsd_input_dsp_rate_for(spec, AUDIO_IN_RTL, 0, session_args_dsp_bandwidth_khz(sourceType, requestedKhz));
}

int
session_args_dsp_bandwidth_khz(const QString& sourceType, int requestedKhz) {
    if (sourceType == QLatin1String("airspy")) {
        return airspy_bandwidth(requestedKhz);
    }
    /* The engine reads the spec's bandwidth field this way: a value it does not run is the 48 kHz default. */
    return radio_spec_type(sourceType) != nullptr ? dsd_analog_rtl_dsp_bw_or_default(requestedKhz) : requestedKhz;
}

bool
session_args_analog_width_fits(const QString& sourceType, int requestedKhz, int kind, int widthHz, QString* why) {
    const dsd_input_dsp_rate rate = radio_dsp_rate(sourceType, requestedKhz);
    if (rate.rate_hz <= 0) {
        return true;
    }
    char text[DSD_ANALOG_ERROR_TEXT_MAX] = {};
    if (dsd_analog_width_check_at(kind, widthHz, rate.rate_hz, rate.source, text, sizeof text) == 0) {
        return true;
    }
    if (why != nullptr) {
        *why = QString::fromUtf8(text);
    }
    return false;
}

bool
session_args_am_fits_bandwidth(const QString& sourceType, int bandwidthKhz) {
    return session_args_analog_width_fits(sourceType, bandwidthKhz, DSD_ANALOG_DEMOD_AM,
                                          dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM), nullptr);
}

QString
session_args_am_bandwidth_choices() {
    char fits[64];
    (void)dsd_analog_width_fitting_rtl_bandwidths(dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM), fits, sizeof fits);
    return QString::fromUtf8(fits);
}

QString
session_args_key_hex_normalize(const QString& value) {
    QString normalized;
    normalized.reserve(value.size());
    for (const QChar c : value) {
        if (!c.isSpace() && c != QLatin1Char('-') && c != QLatin1Char(':')) {
            normalized.append(c);
        }
    }
    if (normalized.startsWith(QLatin1String("0x"), Qt::CaseInsensitive)) {
        normalized.remove(0, 2);
    }
    return normalized.toUpper();
}

bool
session_args_key_type_hex(const QString& type) {
    return type == QLatin1String("hex") || type == QLatin1String("rc4") || type == QLatin1String("m17Scrambler")
           || type == QLatin1String("m17Aes");
}

QString
session_args_key_value_normalize(const QString& type, const QString& value) {
    return session_args_key_type_hex(type) ? session_args_key_hex_normalize(value) : value.trimmed();
}

QString
session_args_key_protocol_error(const QString& protocol, const QString& type, const QString& value) {
    if (type != QLatin1String("hex")) {
        return {};
    }
    const auto width = session_args_key_hex_normalize(value).size();
    if (protocol == QLatin1String("p25") && width == 10) {
        return QObject::tr("P25 AES needs 32 or 64 hex digits.");
    }
    if (protocol == QLatin1String("nxdn") && width > 0 && width != 64) {
        return QObject::tr("NXDN AES needs 64 hex digits.");
    }
    return {};
}

static bool
decimal_key_valid(const QString& type, const QString& value) {
    const QString decimal = value.trimmed();
    if (!QRegularExpression(QStringLiteral("^[0-9]+$")).match(decimal).hasMatch()) {
        return false;
    }
    bool ok = false;
    const auto number = decimal.toUInt(&ok);
    return ok && number <= (type == QLatin1String("basic") ? 255U : 32767U);
}

static bool
hex_key_width_valid(const QString& type, const QString& hex) {
    const auto size = hex.size();
    if (type == QLatin1String("m17Scrambler")) {
        return (size == 2 || size == 4 || size == 6) && hex.count(QLatin1Char('0')) != size;
    }
    if (type == QLatin1String("m17Aes")) {
        return (size == 32 || size == 48 || size == 64) && hex.count(QLatin1Char('0')) != size;
    }
    return type == QLatin1String("rc4") ? size >= 1 && size <= 16 : size == 10 || size == 32 || size == 64;
}

bool
session_args_key_valid(const QString& type, const QString& value) {
    if (type.isEmpty()) {
        return value.isEmpty();
    }
    if (type == QLatin1String("basic") || type == QLatin1String("scrambler")) {
        return decimal_key_valid(type, value);
    }
    if (!session_args_key_type_hex(type)) {
        return false;
    }
    const QString hex = session_args_key_hex_normalize(value);
    if (!QRegularExpression(QStringLiteral("^[0-9A-F]+$")).match(hex).hasMatch()) {
        return false;
    }
    return hex_key_width_valid(type, hex);
}

namespace {

struct SessionArgsErrorText {
    SessionArgsError error;
    const char* text = nullptr;
};

/* One row per SessionArgsError value, in the enum's order (None has no text), so a value is its row's index. */
constexpr SessionArgsErrorText k_error_texts[] = {
    {SessionArgsError::None, ""},
    {SessionArgsError::Frequency, "Enter a frequency from 0.000001 to 4294.967295 MHz"},
    {SessionArgsError::Ppm, "Enter a whole number for PPM."},
    {SessionArgsError::Hangtime, "Enter hang time in seconds from 0 to 30."},
    {SessionArgsError::KeyType, "Choose one encryption key type."},
    {SessionArgsError::KeyBasic, "Enter a basic key from 0 to 255."},
    {SessionArgsError::KeyHex, "Enter 10, 32, or 64 hexadecimal digits."},
    {SessionArgsError::KeyRc4, "Enter 1 to 16 hexadecimal digits."},
    {SessionArgsError::KeyScrambler, "Enter a scrambler key from 0 to 32767."},
    {SessionArgsError::KeyM17Scrambler, "Enter a nonzero M17 seed with 2, 4, or 6 hex digits."},
    {SessionArgsError::KeyM17Aes,
     "Enter an M17 AES key with 32, 48, or 64 hex digits; an all-zero key is unavailable to the decoder."},
    {SessionArgsError::KeyConflict, "Choose either a direct key or a key CSV file."},
    {SessionArgsError::ForceKey, "Choose force key mode 0, 1, or 2."},
    {SessionArgsError::UnsafeOption, "Extra options contain a prohibited option or grouped short options. "
                                     "Remove prohibited options and write each short option separately."},
    {SessionArgsError::AmNeedsRadio,
     "AM needs a radio source (USB dongle, Airspy or RTL-TCP): network and file audio arrives already demodulated. "
     "Choose a radio source, or another decode mode."},
    /* %1: session_args_am_bandwidth_choices(). */
    {SessionArgsError::AmBandwidth, "AM needs a bandwidth of 8 kHz or more: its 6 kHz channel does not fit a "
                                    "narrower one. Set the bandwidth to %1 kHz, or choose another decode mode."},
    {SessionArgsError::TetraNeedsIq, "TETRA needs a radio source (USB dongle, Airspy or RTL-TCP), or a symbol "
                                     "capture (.bin) file: network audio and audio files arrive already demodulated. "
                                     "Choose a radio source, or another decode mode."},
    {SessionArgsError::RecordingMissing,
     "This system's recording is missing. Edit the system and choose its recording again."},
    {SessionArgsError::CallRecordingOption,
     "The app decides where call recordings are saved and when they are deleted. Remove -7, --wav-journal and "
     "--rdio-api-delete-after-upload from the extra decoder arguments."},
    {SessionArgsError::WindowOption,
     "On a desktop the app sets the display (-N, --frontend), the sound output (-o) and the settings file (--config, "
     "--profile) itself, serves no control API (--api), and can't run options that only print or ask something (such "
     "as "
     "-h, -O, --rtl-list or --interactive-setup). Remove them from the extra decoder arguments."},
    {SessionArgsError::CallRecordingStaticWav,
     "The -w option records to one file and can't run while Record calls is on. Remove it from the extra decoder "
     "arguments, or turn off Record calls in Settings."},
    {SessionArgsError::CallRecordingNoStorage,
     "There's no storage for call recordings right now, so -P can't record. Remove it from the extra decoder "
     "arguments to listen without recording."},
    {SessionArgsError::TetraRate, "TETRA needs a bandwidth of 72 kHz: no other bandwidth decodes it. Set the bandwidth "
                                  "to 72 kHz, or choose another decode mode."},
    {SessionArgsError::FixedStreamInput,
     "A saved system can't start an I/Q stream or IF audio input. Run dsd-neo from the command line, or remove that "
     "input from the system."},
    {SessionArgsError::ExtraIncomplete,
     "The extra decoder arguments contain \"--\" or end with an option that needs a value. Remove the \"--\", or give "
     "the option its value."},
    {SessionArgsError::RtlSerial, kAppReceiverRtlSerialText},
    {SessionArgsError::Source, "This system's source is not one the app knows. Edit it."},
    {SessionArgsError::Endpoint, "Enter a host name or IPv4 address, and a port from 1 to 65535."},
    {SessionArgsError::AirspySerial, kAppReceiverAirspySerialText},
    {SessionArgsError::AirspySettings,
     "This system's Airspy settings are outside what an Airspy takes (a sample rate from 225000 to 10000000, or auto). "
     "Edit its source to correct them."},
    {SessionArgsError::ReceiverDamaged,
     "The receiver chosen in Settings can't be read. Choose it again in Settings, or "
     "set Receiver to As saved."},
    {SessionArgsError::ReceiverOptionDecode,
     "This system's decode mode chooses another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the app "
     "receiver. Choose another decode mode, or set Receiver to As saved in Settings."},
    {SessionArgsError::ReceiverOptionExtras,
     "This system's Advanced arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the "
     "app receiver. Remove it, or set Receiver to As saved in Settings."},
    {SessionArgsError::ReceiverOptionAppExtras,
     "The app's Extra decoder arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on "
     "the app receiver. Remove it in Settings, or set Receiver to As saved."},
    {SessionArgsError::ReceiverArgsDecode,
     "This system's decode mode contains \"--\", a word that is no option, or an option without its value, so the app "
     "receiver can't apply. Choose another decode mode, or set Receiver to As saved in Settings."},
    {SessionArgsError::ReceiverArgsExtras,
     "This system's Advanced arguments contain \"--\", a word that is no option, or an option without its value, so "
     "the app receiver can't apply. Fix them, or set Receiver to As saved in Settings."},
    {SessionArgsError::ReceiverArgsAppExtras,
     "The app's Extra decoder arguments contain \"--\", a word that is no option, or an option without its value, so "
     "the app receiver can't apply. Fix them in Settings, or set Receiver to As saved."},
    {SessionArgsError::AirspyFrequency, "An Airspy tunes 24 to 1700 MHz. Choose another receiver, or a frequency in "
                                        "that range."},
    {SessionArgsError::ProfileProtocol,
     "The decryption profile is for another protocol. Choose a profile for this system's protocol."},
    {SessionArgsError::ExtraStructure,
     "The decoder refuses these arguments as written: an option where a value belongs, an unknown option, or a word "
     "that is no option. Correct the extra decoder arguments."},
    {SessionArgsError::ProfileArguments, kDecryptionProfileResaveText},
    {SessionArgsError::IqCaptureOption,
     "The app decides where I/Q captures are saved and how large they get. Remove --iq-capture, --iq-capture-format "
     "and --iq-capture-max-mb from the extra decoder arguments, and use Start and record I/Q in the system's More menu "
     "on Listen instead."},
    {SessionArgsError::IqCaptureFile,
     "This system's input is an I/Q capture, which a File source can't play: it would be read as audio. Edit the "
     "system and choose an audio or symbol recording (.wav, .bin), or replay the capture with --iq-replay."},
    {SessionArgsError::IqCaptureRequest, "The I/Q capture could not be set up. Try Start and record I/Q again."},
};

constexpr std::size_t k_error_text_count = sizeof k_error_texts / sizeof k_error_texts[0];

constexpr bool
error_texts_in_enum_order() {
    for (std::size_t i = 0; i < k_error_text_count; i++) {
        if (static_cast<std::size_t>(k_error_texts[i].error) != i) {
            return false;
        }
    }
    return true;
}

/* A value added to SessionArgsError needs its row: the last value (SessionArgsErrorLast) closes the table. */
static_assert(k_error_text_count == static_cast<std::size_t>(SessionArgsErrorLast) + 1U,
              "every SessionArgsError value needs a row in k_error_texts");
static_assert(error_texts_in_enum_order(), "k_error_texts rows must follow the SessionArgsError order");

} // namespace

QString
session_args_error_text(SessionArgsError error) {
    const auto index = static_cast<std::size_t>(error);
    if (error == SessionArgsError::None || index >= k_error_text_count) {
        return QString();
    }
    const QString text = QString::fromUtf8(k_error_texts[index].text);
    return error == SessionArgsError::AmBandwidth ? text.arg(session_args_am_bandwidth_choices()) : text;
}

QString
session_args_field_name(SessionArgsField field) {
    switch (field) {
        case SessionArgsField::SystemExtras: return QStringLiteral("systemExtras");
        case SessionArgsField::AppExtras: return QStringLiteral("appExtras");
        case SessionArgsField::DecodeFlag: return QStringLiteral("decodeFlag");
        case SessionArgsField::Item: return QStringLiteral("item");
        case SessionArgsField::None:
        default: return QString();
    }
}

QString
session_args_structure_text(const SessionArgsFault& fault, const QString& name, bool instruction) {
    const QString who = name.isEmpty() ? QStringLiteral("This source") : QStringLiteral("\u201c%1\u201d").arg(name);
    const QString edit = QStringLiteral(" Edit the source to correct them.");
    const QString why = fault.detail.isEmpty() ? QString() : QStringLiteral(": ") + fault.detail;
    QString text;
    QString then = edit;
    switch (fault.field) {
        case SessionArgsField::AppExtras:
            text = QStringLiteral("The Extra decoder arguments in Settings were refused%1.").arg(why);
            then = ui_words(QStringLiteral(" Edit them, then tap Retry."),
                            QStringLiteral(" Edit them, then click Retry."));
            break;
        case SessionArgsField::SystemExtras:
            text = QStringLiteral("%1 has Extra decoder arguments the decoder refuses%2.").arg(who, why);
            break;
        case SessionArgsField::DecodeFlag:
            if (fault.detail.isEmpty()) {
                text = QStringLiteral("%1 has decode options the decoder cannot read as written.").arg(who);
                then = QStringLiteral(" Choose its decode mode again in the source's editor.");
            } else {
                text = QStringLiteral("%1 has decode options the decoder refuses%2.").arg(who, why);
            }
            break;
        case SessionArgsField::Item:
        case SessionArgsField::None:
        default: text = QStringLiteral("%1 has settings the decoder refuses%2.").arg(who, why); break;
    }
    return instruction ? text + then : text;
}

bool
session_args_profile_compatible(const QVariantMap& system) {
    const QString protocol = system.value("decryptionProtocol").toString();
    if (protocol.isEmpty() || protocol == "mixed" || system.value("decryptionLegacy").toBool()) {
        return true;
    }
    const QString flags = system.value("decodeFlag").toString();
    // ProVoice (-fp) has no profile protocol of its own, and dPMR (-fm) also takes an NXDN profile's scrambler, so
    // both expect mixed: any profile.
    QString expected = "mixed";
    // -mq is the P25 Simulcast preset (Util.decryptionProtocol() reads it as P25 too).
    if (flags.contains("-ft") || flags.contains("-f1") || flags.contains("-f2") || flags.contains("-mq")) {
        expected = "p25";
    } else if (flags.contains("-fs")) {
        expected = "dmr";
    } else if (flags.contains("-fi") || flags.contains("-fn")) {
        expected = "nxdn";
    } else if (flags.contains("-fz")) {
        expected = "m17";
    } else if (flags.contains("-fd")) {
        expected = "dstar";
    } else if (flags.contains("-fy")) {
        expected = "ysf";
    }
    return expected == "mixed" || expected == protocol;
}

static void
append_profile_args(QStringList& args, const QVariantMap& system) {
    for (const auto& file : {qMakePair(QStringLiteral("keysHexCsvPath"), QStringLiteral("-K")),
                             qMakePair(QStringLiteral("keysDecCsvPath"), QStringLiteral("-k")),
                             qMakePair(QStringLiteral("dmrTgKeyCsvPath"), QStringLiteral("--dmr-tg-key-csv"))}) {
        if (!system.value(file.first).toString().isEmpty()) {
            args << file.second << stored_path_arg(system.value(file.first).toString());
        }
    }
    if (system.value("dmrTgKeyClear").toBool()) {
        args << QStringLiteral("--dmr-tg-key-clear");
    }
    if (system.value("decryptionClearKeys").toBool()) {
        args << QStringLiteral("--no-decryption-keys");
    }
    int profileForce = 0;
    if (stored_int(system.value("decryptionForce"), &profileForce)) {
        if (profileForce == 0) {
            args << QStringLiteral("--no-force-key");
        } else if (profileForce == 1) {
            args << QStringLiteral("-4");
        } else if (profileForce > 1) {
            args << QStringLiteral("--dmr-force-algid") << QString::number(profileForce, 16);
        }
    }
}

/* Whether a saved decode flag selects the preset @p flag names (-fM for AM, issue #524; -fT for TETRA), alone or among
   other tokens: the last -f the decoder reads there, by the short-option rules (gate r4 K5: "-f T" is "-fT"), selects
   by its value's first letter, as the CLI reads optarg[0]. The flag is read as the argv carries it (typed_tokens(),
   issue #1044), so the editor's bandwidth checks and the start name the same preset. */
static bool
decode_flag_names(const QString& decodeFlag, const QString& flag) {
    QStringList options;
    QStringList modes;
    short_option_tokens(long_option_tokens(typed_tokens(decodeFlag), &options), &options, QLatin1Char('f'), &modes);
    return !modes.isEmpty() && !modes.constLast().isEmpty() && flag.size() == 3
           && modes.constLast().at(0) == flag.at(2);
}

static bool
is_radio_source(const QString& source) {
    return source == QLatin1String("usb") || source == QLatin1String("airspy") || source == QLatin1String("rtltcp");
}

/* The sources whose spec carries the RTL gain, PPM correction and bias tee (append_input_args()). */
static bool
is_rtl_source(const QString& source) {
    return source == QLatin1String("usb") || source == QLatin1String("rtltcp");
}

/* The DSP bandwidth, in kHz, a system asks for, and its radio spec carries as it is: its own override (@p systemKhz
   above 0), else 72 kHz for TETRA, which runs only at a multiple of 18 kHz (as -fT takes it on the command line), else
   the app-wide default. */
static int
requested_bandwidth_khz(const QString& decodeFlag, int systemKhz, int prefsKhz) {
    if (systemKhz > 0) {
        return systemKhz;
    }
    return decode_flag_names(decodeFlag, QStringLiteral("-fT")) ? DSD_TETRA_DSP_BW_KHZ : prefsKhz;
}

int
session_args_effective_bandwidth_khz(const QString& decodeFlag, const QString& sourceType, int systemKhz,
                                     int prefsKhz) {
    return session_args_dsp_bandwidth_khz(sourceType, requested_bandwidth_khz(decodeFlag, systemKhz, prefsKhz));
}

namespace {

/* Every Airspy setting the session runs with but the serial (the device, which the radio source compares), as
   "key=value" in key order: the engine's default for each one the argv leaves out (dsd_airspy_config_defaults()),
   so a key left unset and the same key set to its default are one setting; nothing for any other source. */
QStringList
scan_join_airspy(const QVariantMap& list) {
    QStringList settings;
    if (list.value(QStringLiteral("sourceType")).toString() != QLatin1String("airspy")) {
        return settings;
    }
    QVariantMap effective = session_args_effective_airspy(list.value(QStringLiteral("airspy")).toMap());
    effective.remove(QStringLiteral("serial"));
    for (auto it = effective.cbegin(); it != effective.cend(); ++it) {
        settings << it.key() + QLatin1Char('=') + it.value().toString();
    }
    return settings;
}

/* A side file as the session opens it: resolved against the working folder and cleaned, so "a/../b.csv" and "b.csv"
   are one file; empty for none. */
QString
scan_join_path(const QVariantMap& list, const char* field) {
    const QString path = list.value(QLatin1String(field)).toString();
    return path.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

/* A list's own dwell or hold, or the engine's default for 0 or less (what the argv leaves out). */
int
scan_join_ms(const QVariantMap& list, const char* field, int engineDefault) {
    const int ms = stored_int_or(list.value(QLatin1String(field)), 0);
    return ms > 0 ? ms : engineDefault;
}

/* The PPM correction the tuner spec carries, as a number where it parses ("+5" and "5" are one), else as written. */
QVariant
scan_join_ppm(const QVariantMap& list, const SessionArgPrefs& prefs) {
    const QString ppm = normalized_ppm(list, prefs);
    bool ok = false;
    const int value = ppm.toInt(&ok);
    return ok ? QVariant(value) : QVariant(ppm);
}

/* Each session setting a list takes into its argv, after the app-wide defaults, in the order a conflict is named. A
   setting the list's source leaves out of its argv (append_input_args()) is no setting: gain, PPM and bias tee go
   only into an RTL spec, the bandwidth only into an RTL or Airspy one, so an Airspy list's stored RTL gain, or a
   network or file list's bandwidth, never keeps it out. */
QList<QPair<QString, QVariant>>
scan_join_settings(const QVariantMap& list, const SessionArgPrefs& prefs, bool tetraTargets) {
    const QString source = list.value(QStringLiteral("sourceType")).toString();
    const int gain = stored_int_or(list.value(QStringLiteral("gainDb")), -1);
    const bool rtl = is_rtl_source(source);
    const bool tuned = rtl || source == QLatin1String("airspy");
    return {
        {QStringLiteral("Different radio source"), receiver_identity(list)},
        {QStringLiteral("Different gain"), rtl ? QVariant(gain >= 0 ? gain : prefs.gainDb) : QVariant()},
        {QStringLiteral("Different PPM correction"), rtl ? scan_join_ppm(list, prefs) : QVariant()},
        {QStringLiteral("Different bandwidth"),
         tuned ? QVariant(session_args_scan_list_bandwidth_khz(list, tetraTargets, prefs.bandwidthKhz)) : QVariant()},
        {QStringLiteral("Different bias tee"),
         rtl && bias_tee_effective(list.value(QStringLiteral("biasTee"), -1), prefs.biasTee)},
        {QStringLiteral("Different Airspy settings"), scan_join_airspy(list)},
        {QStringLiteral("Different voice-only setting"), list.value(QStringLiteral("voiceOnly")).toBool()},
        {QStringLiteral("Different skip-silent setting"), list.value(QStringLiteral("skipSilent")).toBool()},
        {QStringLiteral("Different default dwell"),
         scan_join_ms(list, "defaultDwellMs", SessionArgsScanDwellDefaultMs)},
        {QStringLiteral("Different default hold"), scan_join_ms(list, "defaultHoldMs", SessionArgsScanHoldDefaultMs)},
        {QStringLiteral("Different fallback talkgroups"), scan_join_path(list, "groupCsvPath")},
        {QStringLiteral("Different source aliases"), scan_join_path(list, "srcCsvPath")},
    };
}

} // namespace

QString
session_args_scan_join_conflict(const QVariantMap& primary, const QVariantMap& other, const SessionArgPrefs& prefs,
                                bool tetraTargets) {
    const auto mine = scan_join_settings(primary, prefs, tetraTargets);
    const auto theirs = scan_join_settings(other, prefs, tetraTargets);
    for (qsizetype i = 0; i < mine.size(); ++i) {
        if (mine.at(i).second != theirs.at(i).second) {
            return mine.at(i).first;
        }
    }
    return {};
}

int
session_args_scan_list_bandwidth_khz(const QVariantMap& list, bool tetraTargets, int prefsKhz) {
    return session_args_effective_bandwidth_khz(
        tetraTargets ? QStringLiteral("-fT") : QString(), list.value(QStringLiteral("sourceType")).toString(),
        stored_int_or(list.value(QStringLiteral("bandwidthKhz")), -1), prefsKhz);
}

QString
session_args_scan_list_rate_error(const QVariantMap& list, bool tetraTargets, int prefsKhz) {
    if (!tetraTargets
        || session_args_tetra_runs_on(list.value(QStringLiteral("sourceType")).toString(),
                                      session_args_scan_list_bandwidth_khz(list, true, prefsKhz))) {
        return {};
    }
    return QStringLiteral("This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. Set this "
                          "list's bandwidth to 72 kHz or App default, or remove the TETRA DMO targets.");
}

bool
session_args_tetra_runs_on(const QString& sourceType, int bandwidthKhz) {
    /* Normalized again (radio_dsp_rate()), so any request is safe to scale: a DSP bandwidth is at most 72 kHz. */
    return !is_radio_source(sourceType)
           || dsd_tetra_dsp_rate_runs(radio_dsp_rate(sourceType, bandwidthKhz).rate_hz) != 0;
}

QString
session_args_tetra_rate_error(const QString& sourceType, int bandwidthKhz) {
    return session_args_tetra_runs_on(sourceType, bandwidthKhz) ? QString()
                                                                : session_args_error_text(SessionArgsError::TetraRate);
}

/* Whether @p source is one a start can open: a radio, UDP or TCP audio, or a file. */
static bool
is_known_source(const QString& source) {
    return is_radio_source(source) || source == QLatin1String("udp") || source == QLatin1String("tcp")
           || source == QLatin1String("file");
}

/* Why an Airspy @p system's settings cannot start, or None: its serial no Airspy matches (A-B4, judged only when the
   start builds the input, not under a typed one, R19), then settings the engine's configuration refuses outright, such
   as a sample rate above 10000000 (AirspySettings, always: its --airspy-* options carry them whatever chooses the
   input). A rate the device itself cannot run stays the open's to refuse. */
static SessionArgsError
airspy_field_error(const QVariantMap& system, bool typedInput) {
    QVariantMap airspy = system.value(QStringLiteral("airspy")).toMap();
    if (typedInput) {
        airspy.remove(QStringLiteral("serial"));
    } else if (!app_receiver_airspy_map_serial_valid(airspy)) {
        return SessionArgsError::AirspySerial;
    }
    return app_receiver_airspy_error(airspy).isEmpty() ? SessionArgsError::None : SessionArgsError::AirspySettings;
}

/* Why @p system's receiver fields cannot open @p sourceType, or None (issue #924): a source the app does not know
   (A-B3); an rtl_tcp or TCP audio endpoint no spec can carry (A-B1, session_args_endpoint_error()), or a UDP input's
   port that is none (gate r5y); a USB dongle's serial no `rtl:serial=` spec can carry (none, the first device, always
   is); an Airspy's serial or settings (airspy_field_error()). Imported and restored rows never pass the editors'
   checks, so the start makes them. @p typedInput: the extra options choose the input (typed_input_chosen()); then
   only the source is judged (R19), and an Airspy's settings. */
static SessionArgsError
receiver_field_error(const QVariantMap& system, const QString& sourceType, bool typedInput) {
    if (!is_known_source(sourceType)) {
        return SessionArgsError::Source;
    }
    if (sourceType == QLatin1String("airspy")) {
        return airspy_field_error(system, typedInput);
    }
    if (typedInput) {
        return SessionArgsError::None;
    }
    if ((sourceType == QLatin1String("rtltcp") || sourceType == QLatin1String("tcp"))
        && !session_args_endpoint_error(system.value(QStringLiteral("host")).toString(),
                                        system.value(QStringLiteral("port")))
                .isEmpty()) {
        return SessionArgsError::Endpoint;
    }
    // Gate r5y: a UDP input's port too: a restored row's malformed one loads as 0, which the engine would read as its
    // default port, listening where the user never said.
    if (sourceType == QLatin1String("udp") && !app_receiver_port_valid(system.value(QStringLiteral("port")))) {
        return SessionArgsError::Endpoint;
    }
    const QString rtlSerial = system.value(QStringLiteral("rtlSerial")).toString();
    return sourceType == QLatin1String("usb") && !rtlSerial.isEmpty() && !session_args_rtl_serial_valid(rtlSerial)
               ? SessionArgsError::RtlSerial
               : SessionArgsError::None;
}

/* What the source allows. A radio source needs a frequency it can tune. Issue #524: -fM demodulates AM from the radio's
   I/Q, and the engine refuses it on audio that arrives already demodulated; the wizard keeps the pair from being saved,
   and a system saved before that fails here with a reason rather than at engine startup. The same holds for an AM
   channel the radio's DSP bandwidth cannot filter (session_args_am_fits_bandwidth()), and for -fT, whose symbols the
   engine reads from a radio's I/Q or a symbol capture file only (dsd_opts_audio_in_dev_is_symbol_capture()), and
   decodes only on a radio whose DSP rate TETRA runs at (issue #803: a 72 kHz DSP bandwidth, an Airspy's included
   since issue #806). @p bandwidthKhz is the DSP bandwidth the radio runs at (session_args_effective_bandwidth_khz()). A
   file source needs its recording first (issue #580: a restored backup leaves every replay system without one), so the
   reason it cannot start names that, not what the decode mode would need of the file. @p typedInput: the extra options
   choose the input (typed_input_chosen()), so the AM and TETRA widths are the decoder's to judge on it (R19);
   @p amWidthTyped: they set the AM width themselves (--am-bandwidth-hz), which the decoder judges too. @p decodeFlag:
   the decode flag the checks read, empty when the extra options choose the preset (judged_decode_flag()). */
/* session_args_source_error() on audio that arrives demodulated (@p sourceType no radio): AM needs a radio, a file
   source its recording, and TETRA a symbol capture file. */
static SessionArgsError
audio_source_error(const QVariantMap& system, const QString& decodeFlag, const QString& sourceType) {
    if (decode_flag_names(decodeFlag, QStringLiteral("-fM"))) {
        return SessionArgsError::AmNeedsRadio;
    }
    if (sourceType == QLatin1String("file")
        && system.value(QStringLiteral("filePath")).toString().trimmed().isEmpty()) {
        return SessionArgsError::RecordingMissing;
    }
    const QByteArray path = system.value(QStringLiteral("filePath")).toString().toUtf8();
    const bool symbols =
        sourceType == QLatin1String("file") && dsd_opts_audio_in_dev_is_symbol_capture(path.constData());
    return decode_flag_names(decodeFlag, QStringLiteral("-fT")) && !symbols ? SessionArgsError::TetraNeedsIq
                                                                            : SessionArgsError::None;
}

static SessionArgsError
session_args_source_error(const QVariantMap& system, const QString& decodeFlag, const QString& sourceType,
                          int bandwidthKhz, const QString& freqMhz, bool typedInput, bool amWidthTyped) {
    if (!is_radio_source(sourceType)) {
        // Gate r5m: an input the extra options choose is the decoder's to judge, AM and TETRA on it included (R19).
        return typedInput ? SessionArgsError::None : audio_source_error(system, decodeFlag, sourceType);
    }
    const bool am = decode_flag_names(decodeFlag, QStringLiteral("-fM"));
    if (!session_args_freq_valid(freqMhz)) {
        return SessionArgsError::Frequency;
    }
    if (typedInput) {
        return SessionArgsError::None;
    }
    // Gate r4 K4: an AM width the decode flag or extra options set themselves is the decoder's to judge (R19).
    if (am && !amWidthTyped && !session_args_am_fits_bandwidth(sourceType, bandwidthKhz)) {
        return SessionArgsError::AmBandwidth;
    }
    return decode_flag_names(decodeFlag, QStringLiteral("-fT")) && !session_args_tetra_runs_on(sourceType, bandwidthKhz)
               ? SessionArgsError::TetraRate
               : SessionArgsError::None;
}

/* What the extra options refuse: one that could reveal keys (WP-F5), a field that would hide what follows it (issue
   #899, B17: each of the system's and the app's on its own, since the system's is followed by the app's and both by
   what the app appends), a fixed live stream input (an I/Q stream or IF audio), which every check before the extras
   would judge as the saved source (issues #743 D4, #947), then a call recording option (issue #708). @p tokens is every
   field together. */
static SessionArgsError
session_args_extra_error(const QVariantMap& system, const QString& tokens, const SessionArgPrefs& prefs) {
    if (!session_args_extra_safe(tokens)) {
        return SessionArgsError::UnsafeOption;
    }
    if (session_args_extra_incomplete(system.value(QStringLiteral("extraArgs")).toString())
        || session_args_extra_incomplete(prefs.extraArgs)) {
        return SessionArgsError::ExtraIncomplete;
    }
    if (extra_fixed_stream_kind(tokens) != DSD_FIXED_STREAM_NONE) {
        return SessionArgsError::FixedStreamInput;
    }
    const SessionArgsError capture = session_args_capture_extra_error(tokens);
    if (capture != SessionArgsError::None) {
        return capture;
    }
    const SessionArgsError recording =
        session_args_recording_extra_error(tokens, prefs.recordCalls, prefs.recordingUnavailable);
    return recording == SessionArgsError::None && prefs.desktopWindow ? session_args_window_extra_error(tokens)
                                                                      : recording;
}

bool
session_args_app_receiver_overridden(const QVariantMap& map) {
    return map.value(QStringLiteral("appReceiver")).toBool();
}

bool
session_args_app_receiver_applies(const QVariantMap& map, const AppReceiver& receiver) {
    return receiver.isSet() && is_radio_source(map.value(QStringLiteral("sourceType")).toString());
}

QVariantMap
session_args_apply_app_receiver(const QVariantMap& map, const AppReceiver& receiver) {
    if (receiver.damaged || session_args_app_receiver_overridden(map)
        || !session_args_app_receiver_applies(map, receiver)) {
        return map;
    }
    const bool rtltcp = receiver.kind == QLatin1String("rtltcp");
    QVariantMap out = map;
    out.insert(QStringLiteral("sourceType"), receiver.kind);
    out.insert(QStringLiteral("rtlSerial"), receiver.kind == QLatin1String("usb") ? receiver.rtlSerial : QString());
    out.insert(QStringLiteral("host"), rtltcp ? receiver.host : QString());
    out.insert(QStringLiteral("port"), rtltcp ? receiver.port : 0);
    out.insert(QStringLiteral("airspy"), receiver.kind == QLatin1String("airspy") ? receiver.airspy : QVariantMap());
    // The receiver owns its correction and antenna power: the app's PPM and bias tee on an RTL kind, the Airspy's own
    // bias_tee on an Airspy.
    out.insert(QStringLiteral("ppm"), QString());
    out.insert(QStringLiteral("biasTee"), -1);
    out.insert(QStringLiteral("appReceiver"), true);
    return out;
}

namespace {

/* Whether a "--", an operand getopt might stop at, or an option without its value would keep the receiver options
   that follow @p tokens from being read (issue #924, R4#1): session_args_extra_incomplete()'s "--" and missing values,
   and a word that is no option and that no option takes as its value, walked as option_tokens() walks them (a lone
   "-" is an operand too). An unknown option ends the walk: the decoder refuses it. */
bool
hides_what_follows(const QString& tokens) {
    if (session_args_extra_incomplete(tokens)) {
        return true;
    }
    QStringList options;
    const QStringList rest =
        long_option_tokens(tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts), &options);
    qsizetype next = 0;
    for (qsizetype i = 0; i < rest.size(); i = next) {
        next = i + 1;
        const QString& token = rest.at(i);
        if (token.size() < 2 || !token.startsWith(QLatin1Char('-'))) {
            return true;
        }
        if (token.startsWith(QLatin1String("--"))) {
            return false;
        }
        for (qsizetype at = 1; at < token.size(); ++at) {
            if (!short_known(token.at(at))) {
                return false;
            }
            if (short_takes_value(token.at(at))) {
                next += at + 1 == token.size() ? 1 : 0;
                break;
            }
        }
    }
    return false;
}

/* Whether @p tokens choose an input the app receiver cannot replace by order (issue #924, R4#4): -r (MBE files),
   --iq-replay, and the -f modes that are no radio decode, -fU (M17 over UDP), -fB and -fP (the generators), in either
   form ("-fU", "-f U"). */
bool
chooses_other_input(const QString& tokens) {
    QStringList options;
    QStringList modes;
    short_option_tokens(
        long_option_tokens(tokens.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts), &options),
        &options, QLatin1Char('f'), &modes);
    const bool replay = std::any_of(options.cbegin(), options.cend(), [](const QString& token) {
        return token == QLatin1String("-r") || long_option_is(token, QLatin1String("--iq-replay"));
    });
    return replay || std::any_of(modes.cbegin(), modes.cend(), [](const QString& mode) {
               return mode.startsWith(QLatin1Char('U')) || mode.startsWith(QLatin1Char('B'))
                      || mode.startsWith(QLatin1Char('P'));
           });
}

/* On a start the app receiver replaced, why one of the fields the user typed would keep its options from being the
   session's (issue #924), or None: the decode flag, the system's extra options and the app's, each refused by name. */
SessionArgsError
override_field_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    const struct {
        QString tokens;
        SessionArgsError hides = SessionArgsError::None;
        SessionArgsError input = SessionArgsError::None;
    } fields[] = {
        {system.value(QStringLiteral("decodeFlag")).toString(), SessionArgsError::ReceiverArgsDecode,
         SessionArgsError::ReceiverOptionDecode},
        {system.value(QStringLiteral("extraArgs")).toString(), SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverOptionExtras},
        {prefs.extraArgs, SessionArgsError::ReceiverArgsAppExtras, SessionArgsError::ReceiverOptionAppExtras},
    };

    // The input first (gate r5 L3): "-r capture.mbe" chooses MBE files; its file is no stray operand to report.
    for (const auto& field : fields) {
        if (chooses_other_input(field.tokens)) {
            return field.input;
        }
        if (hides_what_follows(field.tokens)) {
            return field.hides;
        }
    }
    return SessionArgsError::None;
}

/* The app receiver's refusal of @p system, as session_args_apply_app_receiver() left it: a damaged choice refuses
   every radio start it would replace; on a replaced one, override_field_error(). */
SessionArgsError
app_receiver_refusal(const QVariantMap& system, const SessionArgPrefs& prefs) {
    if (session_args_app_receiver_overridden(system)) {
        return override_field_error(system, prefs);
    }
    return prefs.appReceiver.damaged && session_args_app_receiver_applies(system, prefs.appReceiver)
               ? SessionArgsError::ReceiverDamaged
               : SessionArgsError::None;
}

} // namespace

SessionArgsError
session_args_scan_preflight_error(const QVariantMap& list, const SessionArgPrefs& prefs) {
    const SessionArgPrefs typed = typed_scan_prefs(prefs); // issue #1044 (B7): as the argv carries them
    QVariantMap system = session_args_apply_app_receiver(list, typed.appReceiver);
    // A list's tuner has no decode flag or extra options of its own: only the app's reach its argv.
    system.remove(QStringLiteral("decodeFlag"));
    system.remove(QStringLiteral("extraArgs"));
    return app_receiver_refusal(system, typed);
}

QByteArray
session_args_dmr_channels_csv(const QVariantMap& system) {
    const QVariantList rows = SavedSystemsModel::validDmrChannels(system.value(QStringLiteral("dmrChannels")));
    if (rows.isEmpty()) {
        return {};
    }
    QByteArray csv("lpcn,frequency_hz\n");
    for (const QVariant& row : rows) {
        const QVariantMap entry = row.toMap();
        csv += QByteArray::number(entry.value(QStringLiteral("lpcn")).toInt()) + ','
               + QByteArray::number(entry.value(QStringLiteral("hz")).toLongLong()) + '\n';
    }
    return csv;
}

namespace {

/* The Hz @p mhz names, as the search store rounds a range's ends; 0 for none. */
quint32
range_hz(const QVariant& mhz) {
    bool ok = false;
    const double hz = mhz.toDouble(&ok) * 1e6;
    return ok && std::isfinite(hz) && hz >= 1.0 && hz <= 4294967295.0 ? static_cast<quint32>(std::llround(hz)) : 0U;
}

} // namespace

SessionArgsError
session_args_airspy_ranges_error(const QVariantList& ranges, QString* message) {
    for (const QVariant& value : ranges) {
        const QVariantMap range = value.toMap();
        const quint32 start = range_hz(range.value(QStringLiteral("startMHz")));
        const quint32 end = range_hz(range.value(QStringLiteral("endMHz")));
        if (!range.value(QStringLiteral("enabled")).toBool()
            || (app_receiver_airspy_tunes(start) && app_receiver_airspy_tunes(end))) {
            continue;
        }
        if (message != nullptr) {
            *message = app_receiver_airspy_range_text(QStringLiteral("Range \u201c%1\u201d (%2 to %3 MHz)")
                                                          .arg(range.value(QStringLiteral("name")).toString(),
                                                               QString::number(start / 1e6, 'f', 6),
                                                               QString::number(end / 1e6, 'f', 6)));
        }
        return SessionArgsError::AirspyFrequency;
    }
    return SessionArgsError::None;
}

QString
session_args_search_resume_error(const QVariantList& ranges, const QVariantMap& runningSource) {
    QString message;
    if (runningSource.value(QStringLiteral("sourceType")).toString() == QLatin1String("airspy")) {
        (void)session_args_airspy_ranges_error(ranges, &message);
    }
    return message;
}

namespace {

/* Whether an As saved start's decode flag or extra options (the system's, then the app's) choose the input themselves
   (issue #924, R19): an -i the decoder reads there, which comes after the one the app builds, or an input that opens
   no receiver (chooses_other_input(): --iq-replay, -r, -fU, -fB, -fP; gate r5f, r5m). The
   app then judges nothing of the input it does not open: the decoder does, at start, as before the app receiver. A start
   the app receiver replaced runs on the receiver's options, written last. */
/* The typed fields in the order the argv carries them (append_flag_args()): the decode flag, the system's extra options,
   then the app's. */
QString
typed_input_fields(const QVariantMap& system, const SessionArgPrefs& prefs) {
    return system.value(QStringLiteral("decodeFlag")).toString() + QLatin1Char(' ')
           + system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ') + prefs.extraArgs;
}

bool
typed_input_chosen(const QVariantMap& system, const SessionArgPrefs& prefs) {
    if (session_args_app_receiver_overridden(system)) {
        return false;
    }
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    const QString typed = typed_input_fields(system, prefs);
    bool replay = false;
    const QString spec = last_input_spec(typed.split(whitespace, Qt::SkipEmptyParts), &replay);
    // Gate r5f, r5m: the inputs that open no receiver at all, as a replaced start refuses them (-r's MBE files, the M17
    // UDP input and generators).
    return replay || !spec.isEmpty() || chooses_other_input(typed);
}

/* Whether @p tokens, one field's options, choose the input themselves as typed_input_chosen() reads them, or, for an
   Airspy @p kind, replace its serial (--airspy-serial, either form). An -i the field ends on counts though it has no
   value there: the options written after the field (the generated ones after the decode flag) would become it. */
bool
tokens_choose_receiver(const QString& tokens, const QString& kind) {
    const QStringList options = option_tokens(tokens);
    const bool input = std::any_of(options.cbegin(), options.cend(), [](const QString& token) {
        return token == QLatin1String("-i") || long_option_is(token, QLatin1String("--iq-replay"));
    });
    return input || chooses_other_input(tokens)
           || (kind == QLatin1String("airspy") && extra_sets_long_option(tokens, QLatin1String("--airspy-serial")));
}

/* Whether @p system's decode flag or extra options (the system's, then the app's) set the AM width themselves
   (--am-bandwidth-hz, either form; gate r4 K4). */
bool
am_width_typed(const QVariantMap& system, const SessionArgPrefs& prefs) {
    const QString typed = system.value(QStringLiteral("decodeFlag")).toString() + QLatin1Char(' ')
                          + system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ') + prefs.extraArgs;
    return extra_sets_long_option(typed, QLatin1String("--am-bandwidth-hz"));
}

/* The decode flag whose AM and TETRA needs the start judges (gate r5 L6): @p system's, unless the extra options (the
   system's or the app's) carry a decode preset (-f, either form) that would come after it; then none, and the decoder
   judges the preset it reads (R19). A live preset (radioSettings' decodeFlag, the decode flag itself) is written after
   the extra options, so with one the decode flag is the preset the session runs. */
QString
judged_decode_flag(const QVariantMap& system, const SessionArgPrefs& prefs) {
    QString decodeFlag = system.value(QStringLiteral("decodeFlag")).toString();
    if (system.value(QStringLiteral("radioSettings")).toMap().contains(QStringLiteral("decodeFlag"))) {
        return decodeFlag;
    }
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    const QString extras = system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ') + prefs.extraArgs;
    QStringList options;
    QStringList presets;
    short_option_tokens(long_option_tokens(extras.split(whitespace, Qt::SkipEmptyParts), &options), &options,
                        QLatin1Char('f'), &presets);
    return presets.isEmpty() ? decodeFlag : QString();
}

/* Why an Airspy cannot tune what @p system asks of it (issue #924, R4#5), or None: on an Airspy source (the app-built
   receiver), every enabled range of a Signal search ("searchRanges"), then the frequency the session starts on.
   @p message (optional) gets the sentence naming the frequency and the item. Any other source: None. */
SessionArgsError
airspy_frequency_error(const QVariantMap& system, const QString& sourceType, QString* message) {
    if (sourceType != QLatin1String("airspy")) {
        return SessionArgsError::None;
    }
    if (system.value(QStringLiteral("signalSearch")).toBool()) {
        const SessionArgsError rangeError =
            session_args_airspy_ranges_error(system.value(QStringLiteral("searchRanges")).toList(), message);
        if (rangeError != SessionArgsError::None) {
            return rangeError;
        }
    }
    const QString freqMhz = system.value(QStringLiteral("freqMhz")).toString().trimmed();
    if (app_receiver_airspy_tunes(session_args_freq_hz(freqMhz))) {
        return SessionArgsError::None;
    }
    if (message != nullptr) {
        const QString name = system.value(QStringLiteral("name")).toString();
        *message = app_receiver_airspy_range_text(
            QStringLiteral("%1 at %2 MHz")
                .arg(name.isEmpty() ? QStringLiteral("This system") : QStringLiteral("“%1”").arg(name), freqMhz));
    }
    return SessionArgsError::AirspyFrequency;
}

/* What the source and its receiver allow, after the app receiver replaced it (issue #924): the receiver fields
   (receiver_field_error()), the frequency, AM and TETRA on the radio it runs on (session_args_source_error()), then
   the Airspy's tuning range (airspy_frequency_error()). */
SessionArgsError
source_preflight(const QVariantMap& system, const SessionArgPrefs& prefs, QString* message) {
    const QString sourceType = system.value(QStringLiteral("sourceType")).toString();
    // R19: the app judges only the receiver it builds; an input the extra options choose is the decoder's to judge.
    const bool typedInput = typed_input_chosen(system, prefs);
    const SessionArgsError fieldError = receiver_field_error(system, sourceType, typedInput);
    if (fieldError != SessionArgsError::None) {
        return fieldError;
    }
    const QString decodeFlag = system.value(QStringLiteral("decodeFlag")).toString();
    const int systemKhz = stored_int_or(system.value(QStringLiteral("bandwidthKhz")), -1);
    const SessionArgsError sourceError = session_args_source_error(
        system, judged_decode_flag(system, prefs), sourceType,
        session_args_effective_bandwidth_khz(decodeFlag, sourceType, systemKhz, prefs.bandwidthKhz),
        system.value(QStringLiteral("freqMhz")).toString().trimmed(), typedInput, am_width_typed(system, prefs));
    if (sourceError != SessionArgsError::None || typedInput) {
        return sourceError;
    }
    return airspy_frequency_error(system, sourceType, message);
}

/* What the start says when the extra options pick the fixed live stream @p kind (issue #947): the input it names. */
QString
fixed_stream_extra_text(dsd_fixed_stream_kind kind) {
    return kind == DSD_FIXED_STREAM_IF_AUDIO
               ? QStringLiteral("An IF audio input is not available from saved systems. Run dsd-neo from the command "
                                "line, or remove the -i option from the extra decoder arguments.")
               : QStringLiteral("An I/Q stream input is not available from saved systems yet. Run dsd-neo from the "
                                "command line, or remove the -i option from the extra decoder arguments.");
}

/* A file source whose path the decoder would open as a fixed live stream (issue #947): `-i <path>` reads an
   "ifaudio:..." path, or an "iqtcp:" / "iqudp:" one, in any case, as that input, not as a recording
   (input_fixed_stream_kind()). Refused with the input named in @p message (may be NULL). */
SessionArgsError
fixed_stream_file_error(const QVariantMap& system, QString* message) {
    if (system.value(QStringLiteral("sourceType")).toString() != QLatin1String("file")) {
        return SessionArgsError::None;
    }
    const dsd_fixed_stream_kind kind = input_fixed_stream_kind(system.value(QStringLiteral("filePath")).toString());
    if (kind == DSD_FIXED_STREAM_NONE) {
        return SessionArgsError::None;
    }
    if (message != nullptr) {
        *message = kind == DSD_FIXED_STREAM_IF_AUDIO
                       ? QStringLiteral("This system's file path names an IF audio input (ifaudio:), not a recording. "
                                        "Edit the system and choose a recording, or run dsd-neo from the command line.")
                       : QStringLiteral("This system's file path names an I/Q stream (iqtcp: or iqudp:), not a "
                                        "recording. Edit the system and choose a recording, or run dsd-neo from the "
                                        "command line.");
    }
    return SessionArgsError::FixedStreamInput;
}

/* A fixed live stream the start would open (issue #947), which a saved system cannot run: the input the extra options
   pick (-i ifaudio, -i iqtcp:...), else a file path that names one (fixed_stream_file_error()). Asked by the start's
   preflight as well as the build, so the start screen gives this reason before it asks for USB access or judges the
   file's decode mode. */
SessionArgsError
fixed_stream_refusal(const QVariantMap& system, const SessionArgPrefs& prefs, QString* message) {
    const QString tokens = system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ') + prefs.extraArgs
                           + QLatin1Char(' ') + system.value(QStringLiteral("decodeFlag")).toString();
    const dsd_fixed_stream_kind extra = extra_fixed_stream_kind(tokens);
    if (extra != DSD_FIXED_STREAM_NONE) {
        if (message != nullptr) {
            *message = fixed_stream_extra_text(extra);
        }
        return SessionArgsError::FixedStreamInput;
    }
    return fixed_stream_file_error(system, message);
}

/* Whether the -i the typed fields choose, read as the decoder reads its argv (typed_input_fields(), the last -i getopt
   reads), is an I/Q capture: never when they replay with --iq-replay, which the decoder opens instead, or when the app
   receiver's options, written after them, choose the input. */
bool input_spec_names_file(const QString& spec);

bool
typed_capture_input(const QVariantMap& system, const SessionArgPrefs& prefs) {
    if (session_args_app_receiver_overridden(system)) {
        return false;
    }
    bool replay = false;
    const QString typed =
        last_input_spec(typed_input_fields(system, prefs).split(ascii_whitespace(), Qt::SkipEmptyParts), &replay);
    // A device spec is no file, whatever its text (an RTL-SDR serial "radio.iq").
    return !replay && input_spec_names_file(typed) && is_iq_capture_name(typed);
}

/* Whether a typed field (the decode flag, the system's or the app's extra options) holds --iq-replay, either form. */
bool
typed_replay(const QVariantMap& system, const SessionArgPrefs& prefs) {
    const QStringList options = option_tokens(typed_input_fields(system, prefs));
    return std::any_of(options.cbegin(), options.cend(),
                       [](const QString& token) { return long_option_is(token, QLatin1String("--iq-replay")); });
}

/* Issue #940 (B6): a start whose input is an I/Q capture, which -i would play as raw audio: a file system's recording,
   or the -i the typed fields choose (typed_capture_input()). */
SessionArgsError
capture_file_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    // Whatever the decode mode: only a typed --iq-replay keeps the file from being opened as audio.
    if (system.value(QStringLiteral("sourceType")).toString() == QLatin1String("file")
        && is_iq_capture_name(system.value(QStringLiteral("filePath")).toString()) && !typed_replay(system, prefs)) {
        return SessionArgsError::IqCaptureFile;
    }
    return typed_capture_input(system, prefs) ? SessionArgsError::IqCaptureFile : SessionArgsError::None;
}

QString capture_input_owner(const QVariantMap& system, const SessionArgPrefs& prefs);

/* IqCaptureFile, with the sentence for the field that chose the capture when that is a typed -i: the app's extra
   options, or the system's own (it has no File recording to change). */
SessionArgsError
capture_file_refusal(const QVariantMap& system, const SessionArgPrefs& prefs, QString* message) {
    if (message != nullptr && capture_input_owner(system, prefs) == QLatin1String("appExtras")) {
        *message =
            QStringLiteral("The Extra decoder arguments in Settings choose an I/Q capture as the input, which -i "
                           "reads as audio. Remove that -i in Settings, or replay the capture with --iq-replay.");
    } else if (message != nullptr && typed_capture_input(system, prefs)) {
        *message =
            QStringLiteral("This system's Extra decoder arguments choose an I/Q capture as the input, which -i "
                           "reads as audio. Edit the system and remove or replace that -i, or replay the capture "
                           "with --iq-replay.");
    }
    return SessionArgsError::IqCaptureFile;
}

/* Whether the -i spec @p spec (scheme normalized) names a file rather than a device or a stream: no radio, PulseAudio,
   TCP, UDP or M17 UDP input spec. */
bool
input_spec_names_file(const QString& spec) {
    const QByteArray dev = spec.toUtf8();
    return !spec.isEmpty() && !dsd_opts_audio_in_dev_is_radio_spec(dev.constData())
           && !dsd_opts_audio_in_dev_is_pulse_spec(dev.constData())
           && !dsd_opts_audio_in_dev_is_tcp_spec(dev.constData()) && !dsd_opts_audio_in_dev_is_udp_spec(dev.constData())
           && !dsd_opts_audio_in_dev_is_m17udp_spec(dev.constData());
}

/* Who mends an I/Q capture input: the app's extra options when the -i they hold is the one that wins (they come last
   in the argv), else the source. */
QString
capture_input_owner(const QVariantMap& system, const SessionArgPrefs& prefs) {
    bool replay = false;
    const QString app = last_input_spec(prefs.extraArgs.split(ascii_whitespace(), Qt::SkipEmptyParts), &replay);
    return !app.isEmpty() && typed_capture_input(system, prefs) ? QStringLiteral("appExtras") : QStringLiteral("item");
}

void
note_typed_run(TypedRuns* runs, TypedRunKind kind, qsizetype at, qsizetype count) {
    if (runs == nullptr) {
        return;
    }
    TypedRuns::Run& run = kind == TypedRunKind::System         ? runs->system
                          : kind == TypedRunKind::App          ? runs->app
                          : kind == TypedRunKind::ProfileFiles ? runs->profileFiles
                          : kind == TypedRunKind::Profile      ? runs->profile
                                                               : runs->decode;
    run.begin = at;
    run.end = at + count;
}

void
shift_typed_runs(TypedRuns* runs, qsizetype at, qsizetype count) {
    if (runs != nullptr) {
        runs->shift(at, count);
    }
}

/* The typed field that holds argv list index @p at, and @p at's 1-based place in it; Item for an element the app
   generated or passed on from a stored setting, with *position 0. */
SessionArgsField
typed_field_at(const TypedRuns& runs, qsizetype at, int* position) {
    const struct {
        const TypedRuns::Run* run = nullptr;
        SessionArgsField field;
    } fields[] = {{&runs.system, SessionArgsField::SystemExtras},
                  {&runs.app, SessionArgsField::AppExtras},
                  {&runs.decode, SessionArgsField::DecodeFlag}};

    const auto* const end = std::end(fields);
    const auto* const holder = std::find_if(std::begin(fields), end, [at](const auto& candidate) {
        return at >= candidate.run->begin && at < candidate.run->end;
    });
    if (holder == end) {
        *position = 0;
        return SessionArgsField::Item;
    }
    *position = static_cast<int>(at - holder->run->begin + 1);
    return holder->field;
}

/* Whether the check names the refused argument only by its position (no option name of its own to give): a stray
   word, an unknown option, and a refused value of a file -r plays (issue #1037). */
bool
refusal_by_position(const dsd_cli_argv_check& chk) {
    return chk.status == DSD_CLI_ARGV_OPERAND || chk.status == DSD_CLI_ARGV_UNKNOWN_LONG || chk.option[0] == '\0';
}

/* Whether the check's sentence gives the option's position as well as its name ("<opt> (argument N): ..."): a number
   the option does not take, a calculator setting with no --calc-lcn, a vendor key its option does not take, a key
   profile reference outside its grammar (issue #1037 part 2), a profile name no section can have, a profile with no
   config to read it from, a validation of another file than the profile's (issue #1043). An option the app generated (a decryption profile's
   vendor key) has no place in a typed field: its sentence then names the option alone. */
bool
refusal_numbers_its_option(const dsd_cli_argv_check& chk) {
    return chk.status == DSD_CLI_ARGV_BAD_NUMBER || chk.status == DSD_CLI_ARGV_CALC_UNPAIRED
           || chk.status == DSD_CLI_ARGV_BAD_KEY || chk.status == DSD_CLI_ARGV_BAD_REFERENCE
           || chk.status == DSD_CLI_ARGV_BAD_PROFILE_NAME || chk.status == DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG
           || chk.status == DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG;
}

/* The UTF-8 argv the decoder gets for a list, as the Android service converts it (android/start_argv.cpp): the
   program name first, then each element by dsd_utf16_to_utf8() (an unpaired surrogate becomes U+FFFD, a U+0000 refuses
   the element). Every copy is erased when it goes: keys ride in the argv. */
class Utf8Argv {
  public:
    explicit Utf8Argv(const QStringList& args) {
        static const char k_program[] = "dsd-neo";
        m_buffers.reserve(static_cast<std::size_t>(args.size()) + 1U);
        m_argv.reserve(static_cast<std::size_t>(args.size()) + 2U);
        m_buffers.emplace_back(k_program, k_program + sizeof k_program);
        m_argv.push_back(m_buffers.back().data());
        for (qsizetype i = 0; i < args.size(); ++i) {
            const QString& arg = args.at(i);
            m_buffers.emplace_back(static_cast<std::size_t>(arg.size()) * 3U + 1U, '\0');
            std::vector<char>& out = m_buffers.back();
            if (dsd_utf16_to_utf8(reinterpret_cast<const std::uint16_t*>(arg.utf16()),
                                  static_cast<std::size_t>(arg.size()), out.data(), out.size())
                == DSD_UTF16_TO_UTF8_FAILED) {
                m_unreadable = i;
                return;
            }
            // Each buffer's storage stays where it is while m_buffers grows within its reserve.
            m_argv.push_back(out.data());
        }
        m_argv.push_back(nullptr);
    }

    Utf8Argv(const Utf8Argv&) = delete;
    Utf8Argv& operator=(const Utf8Argv&) = delete;

    ~Utf8Argv() {
        for (std::vector<char>& buffer : m_buffers) {
            DSD_SECURE_ZERO(buffer.data(), buffer.size());
        }
    }

    /* The list index of the first element that holds U+0000, or -1. */
    qsizetype
    unreadable() const {
        return m_unreadable;
    }

    int
    argc() const {
        return static_cast<int>(m_argv.size()) - 1;
    }

    char**
    argv() {
        return m_argv.data();
    }

  private:
    std::vector<std::vector<char>> m_buffers;
    std::vector<char*> m_argv;
    qsizetype m_unreadable = -1;
};

/* Issue #1044 (B8): whether the decode flag's tokens would end the decoder's options ("--" its long pass reaches) or
   leave an option waiting for what the app appends after them, as the extra options' own gate refuses for those
   fields (session_args_extra_incomplete()). */
bool
decode_flag_hides_what_follows(const QVariantMap& system) {
    return session_args_extra_incomplete(typed_field(system.value(QStringLiteral("decodeFlag")).toString()));
}

/* A refused argument the decryption profile generated: no field and no sentence of the decoder's in @p fault. */
SessionArgsError
profile_refusal(SessionArgsFault* fault) {
    if (fault != nullptr) {
        *fault = SessionArgsFault();
    }
    return SessionArgsError::ProfileArguments;
}

/* Issue #1044: why the decoder would refuse the built list @p args (SessionArgsError::ExtraStructure, with the field in
   @p fault), or None. The decode flag that hides what follows first (B8), then the decoder's own structural check
   (dsd_cli_check_argv(), then its value check dsd_cli_check_values(), issue #1037) on the argv the Android service
   would hand it, which every Qt argv reaches as itself: it
   starts "--frontend none", so the bootstrap's lone-.ini shortcut never applies. A refused argument the decryption
   profile generated is the profile's (ProfileArguments, issue #1037 B4), told by its place before any position is
   counted inside a field. */
SessionArgsError
argv_structure_error(const QStringList& args, const QVariantMap& system, const TypedRuns& runs,
                     SessionArgsFault* fault) {
    SessionArgsFault found;
    if (decode_flag_hides_what_follows(system)) {
        found.field = SessionArgsField::DecodeFlag;
    } else {
        Utf8Argv argv(args);
        int position = 0;
        if (runs.from_profile(argv.unreadable())) {
            return profile_refusal(fault);
        }
        if (argv.unreadable() >= 0) {
            found.field = typed_field_at(runs, argv.unreadable(), &position);
            if (position > 0) {
                found.detail = QStringLiteral("argument %1 holds a character the decoder cannot read").arg(position);
            }
        } else {
            dsd_cli_argv_check chk;
            if (dsd_cli_check_argv(argv.argc(), argv.argv(), &chk) == DSD_CLI_ARGV_OK
                && dsd_cli_check_values(argv.argc(), argv.argv(), &chk) == DSD_CLI_ARGV_OK
                && dsd_cli_check_start_profile_source(argv.argc(), argv.argv(), &chk) == DSD_CLI_ARGV_OK) {
                return SessionArgsError::None;
            }
            if (runs.from_profile(static_cast<qsizetype>(chk.index) - 1)) {
                return profile_refusal(fault);
            }
            found.field = typed_field_at(runs, static_cast<qsizetype>(chk.index) - 1, &position);
            if (refusal_by_position(chk) || refusal_numbers_its_option(chk)) {
                chk.index = position; // its place in the field the user typed, never the whole argv's
            }
            if (!refusal_by_position(chk) || position > 0) {
                char msg[256];
                (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
                found.detail = QString::fromUtf8(msg);
            }
        }
    }
    if (fault != nullptr) {
        *fault = std::move(found);
    }
    return SessionArgsError::ExtraStructure;
}

/* Every refusal before the argv is assembled: the app receiver's (app_receiver_refusal()), the extra options, a file
   path that names a fixed live stream (fixed_stream_file_error()), the radio settings, then the source's
   (source_preflight()). */
SessionArgsError
build_refusal(const QVariantMap& system, const SessionArgPrefs& prefs, QString* message) {
    const SessionArgsError receiverError = app_receiver_refusal(system, prefs);
    if (receiverError != SessionArgsError::None) {
        return receiverError;
    }
    // WP-F5: never permit a saved/pasted option to reveal keys in any sink.
    const QString tokens = system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ') + prefs.extraArgs
                           + QLatin1Char(' ') + system.value(QStringLiteral("decodeFlag")).toString();
    const SessionArgsError extraError = session_args_extra_error(system, tokens, prefs);
    if (extraError == SessionArgsError::FixedStreamInput && message != nullptr) {
        *message = fixed_stream_extra_text(extra_fixed_stream_kind(tokens));
    }
    if (extraError != SessionArgsError::None) {
        return extraError;
    }
    const SessionArgsError fileError = fixed_stream_file_error(system, message);
    if (fileError != SessionArgsError::None) {
        return fileError;
    }
    if (capture_file_error(system, prefs) != SessionArgsError::None) {
        return capture_file_refusal(system, prefs, message);
    }
    if (!prefs.iqCapturePath.isEmpty() && prefs.iqCaptureMaxMb <= 0) {
        return SessionArgsError::IqCaptureRequest;
    }
    if (!radio_settings_valid(system.value(QStringLiteral("radioSettings")))) {
        return SessionArgsError::UnsafeOption;
    }
    const auto radioSettings = system.value(QStringLiteral("radioSettings")).toMap();
    if (radioSettings.contains(QStringLiteral("decodeFlag"))
        && radioSettings.value(QStringLiteral("decodeFlag")) != system.value(QStringLiteral("decodeFlag"))) {
        return SessionArgsError::UnsafeOption;
    }
    return source_preflight(system, prefs, message);
}

/* session_args_build(), with @p receiverTail: on a start the app receiver replaced, where the receiver's options go
   instead of the argv's end (a scan session adds its scan and extra options before them); nullptr: the argv's end. */
QStringList
build_session_args(const QVariantMap& input, const SessionArgPrefs& prefs, SessionArgsError* error, QString* message,
                   QStringList* receiverTail, TypedRuns* runs) {
    if (error != nullptr) {
        *error = SessionArgsError::None;
    }
    const auto fail = [error](SessionArgsError reason) {
        if (error != nullptr) {
            *error = reason;
        }
        return QStringList();
    };
    const QVariantMap system = session_args_apply_app_receiver(input, prefs.appReceiver);
    const SessionArgsError refusal = build_refusal(system, prefs, message);
    if (refusal != SessionArgsError::None) {
        return fail(refusal);
    }
    const QString sourceType = system.value(QStringLiteral("sourceType")).toString();
    // PPM is the one override persisted as a raw string, and it is spliced
    // verbatim into the ':'-delimited spec below — like the frequency, a
    // malformed value must fail here, not downstream as a silently unapplied
    // correction.
    const QString ppm = normalized_ppm(system, prefs);
    static const QRegularExpression ppmShape(QStringLiteral("^-?\\d+$"));
    if (is_radio_source(sourceType) && !ppmShape.match(ppm).hasMatch()) {
        return fail(SessionArgsError::Ppm);
    }
    double hangtime = 0.0;
    if (!resolve_hangtime(system, prefs, hangtime)) {
        return fail(SessionArgsError::Hangtime);
    }
    if (!session_args_profile_compatible(system)) {
        return fail(SessionArgsError::ProfileProtocol);
    }
    const QString keyType = system.value(QStringLiteral("encKeyType")).toString();
    const QString keyValue = system.value(QStringLiteral("encKeyValue")).toString();
    const QStringList keyTypes{QStringLiteral("basic"),     QStringLiteral("hex"),          QStringLiteral("rc4"),
                               QStringLiteral("scrambler"), QStringLiteral("m17Scrambler"), QStringLiteral("m17Aes")};
    const int keyIndex = keyTypes.indexOf(keyType);
    const SessionArgsError keyError = validate_key_args(system, keyType, keyValue, keyIndex);
    if (keyError != SessionArgsError::None) {
        return fail(keyError);
    }
    const int force = stored_int_or(system.value(QStringLiteral("encForceKey")), 0);

    const int gainOverride = stored_int_or(system.value(QStringLiteral("gainDb")), -1);
    const int gain = gainOverride >= 0 ? gainOverride : prefs.gainDb;
    const bool bias = bias_tee_effective(system.value(QStringLiteral("biasTee")), prefs.biasTee);
    const int bw =
        requested_bandwidth_khz(system.value(QStringLiteral("decodeFlag")).toString(),
                                stored_int_or(system.value(QStringLiteral("bandwidthKhz")), -1), prefs.bandwidthKhz);
    const QString tail = QStringLiteral(":%1M:%2:%3:%4:0:2")
                             .arg(system.value(QStringLiteral("freqMhz")).toString().trimmed())
                             .arg(gain)
                             .arg(ppm)
                             .arg(bw);
    const bool overridden = session_args_app_receiver_overridden(system);
    QStringList receiverArgs;
    append_input_args(receiverArgs, system, sourceType, tail, bias, overridden);

    QStringList args{QStringLiteral("--frontend"), QStringLiteral("none")};
    if (!overridden) {
        args << receiverArgs;
    }
    append_squelch_default_args(args, prefs);
    args << QStringLiteral("-o") << QStringLiteral("pulse");
    append_csv_args(args, system);
    const qsizetype profileFiles = args.size();
    append_profile_args(args, system);
    note_typed_run(runs, TypedRunKind::ProfileFiles, profileFiles, args.size() - profileFiles);
    append_key_args(args, keyIndex, keyType, keyValue, force);
    const qsizetype profileArgs = args.size();
    append_vendor_args(args, system.value("decryptionVendorArgs").toStringList());
    if (!system.value("decryptionProfileRef").toString().isEmpty()) {
        args << "--key-profile-ref" << system.value("decryptionProfileRef").toString();
    }
    note_typed_run(runs, TypedRunKind::Profile, profileArgs, args.size() - profileArgs);
    append_flag_args(args, system, prefs, hangtime, runs);
    radio_settings_append(args, system.value(QStringLiteral("radioSettings")).toMap());
    append_dmr_channels_args(args, system, runs);
    // Issue #924: the app receiver's options come after every option the user typed, so the last -i, the last
    // --airspy-* of each setting and the spec's bias tee are its own.
    if (overridden) {
        (receiverTail != nullptr ? *receiverTail : args) << receiverArgs;
    }
    return args;
}

TypedInputs
typed_inputs(const QVariantMap& system, const SessionArgPrefs& prefs) {
    TypedInputs typed{system, prefs};
    QStringList systemTokens;
    QStringList appTokens;
    joined_extra_tokens(system.value(QStringLiteral("extraArgs")).toString(), prefs.extraArgs, &systemTokens,
                        &appTokens);
    if (system.contains(QStringLiteral("extraArgs"))) {
        typed.system.insert(QStringLiteral("extraArgs"), systemTokens.join(QLatin1Char(' ')));
    }
    typed.prefs.extraArgs = appTokens.join(QLatin1Char(' '));
    // The decode flag as the argv carries it, for every gate (a lone surrogate must not hide a token from them); its
    // radio settings' copy, which must name the same flag, is read the same way.
    if (system.contains(QStringLiteral("decodeFlag"))) {
        typed.system.insert(QStringLiteral("decodeFlag"),
                            typed_field(system.value(QStringLiteral("decodeFlag")).toString()));
    }
    QVariantMap radio = system.value(QStringLiteral("radioSettings")).toMap();
    if (radio.contains(QStringLiteral("decodeFlag"))) {
        radio.insert(QStringLiteral("decodeFlag"), typed_field(radio.value(QStringLiteral("decodeFlag")).toString()));
        typed.system.insert(QStringLiteral("radioSettings"), radio);
    }
    return typed;
}

SessionArgPrefs
typed_scan_prefs(const SessionArgPrefs& prefs) {
    SessionArgPrefs typed = prefs;
    typed.extraArgs = scan_extra_tokens(prefs.extraArgs).join(QLatin1Char(' '));
    return typed;
}

/* @p args (built from @p system) when the decoder takes its structure, or none, with ExtraStructure in @p error and
   the fault in @p fault (issue #1044); unchecked when @p prefs says so (a save check) or nothing was built. */
QStringList
structure_checked(QStringList args, const QVariantMap& system, const TypedRuns& runs, const SessionArgPrefs& prefs,
                  SessionArgsError* error, SessionArgsFault* fault) {
    if (args.isEmpty() || !prefs.checkStructure) {
        return args;
    }
    const SessionArgsError refusal = argv_structure_error(args, system, runs, fault);
    if (refusal == SessionArgsError::None) {
        return args;
    }
    if (error != nullptr) {
        *error = refusal;
    }
    return {};
}

} // namespace

QString
session_args_scan_extras(const QString& extraArgs) {
    return scan_extra_tokens(extraArgs).join(QLatin1Char(' '));
}

bool
session_args_argv_sound(const QStringList& args) {
    return argv_structure_error(args, QVariantMap(), TypedRuns(), nullptr) == SessionArgsError::None;
}

QStringList
session_args_build(const QVariantMap& system, const SessionArgPrefs& prefs, SessionArgsError* error, QString* message,
                   SessionArgsFault* fault) {
    const TypedInputs typed = typed_inputs(system, prefs);
    TypedRuns runs;
    return structure_checked(build_session_args(typed.system, typed.prefs, error, message, nullptr, &runs),
                             typed.system, runs, typed.prefs, error, fault);
}

SessionArgsError
session_args_preflight_error(const QVariantMap& map, const SessionArgPrefs& prefs, QString* message) {
    const TypedInputs inputs = typed_inputs(map, prefs);
    const SessionArgPrefs& typed = inputs.prefs;
    const QVariantMap system = session_args_apply_app_receiver(inputs.system, typed.appReceiver);
    const SessionArgsError receiverError = app_receiver_refusal(system, typed);
    if (receiverError != SessionArgsError::None) {
        return receiverError;
    }
    const SessionArgsError fixedError = fixed_stream_refusal(system, typed, message);
    if (fixedError != SessionArgsError::None) {
        return fixedError;
    }
    if (capture_file_error(system, typed) != SessionArgsError::None) {
        return capture_file_refusal(system, typed, message);
    }
    return source_preflight(system, typed, message);
}

SessionArgsBuilder::SessionArgsBuilder(const AppPrefs* prefs, QObject* parent) : QObject(parent), m_prefs(prefs) {
    if (m_prefs != nullptr) {
        connect(m_prefs, &AppPrefs::extraArgsChanged, this, &SessionArgsBuilder::extraArgsSetPauseHoldChanged);
        connect(m_prefs, &AppPrefs::extraArgsChanged, this, &SessionArgsBuilder::extraArgsSetPrerollChanged);
    }
}

SessionArgsBuilder::~SessionArgsBuilder() = default;

void
SessionArgsBuilder::setSavedSystems(const SavedSystemsModel* systems) {
    m_systems = systems;
}

/* The UI's thread alone reads and sets it. */
static bool g_desktop_window = false;

void
session_args_set_desktop_window(bool desktop) {
    g_desktop_window = desktop;
}

SessionArgPrefs
session_args_prefs(const AppPrefs* prefs) {
    SessionArgPrefs out;
    out.desktopWindow = g_desktop_window;
    if (prefs != nullptr) {
        out.gainDb = prefs->gainDb();
        out.ppm = prefs->ppm();
        out.bandwidthKhz = prefs->bandwidthKhz();
        out.biasTee = prefs->biasTee();
        out.skipEncrypted = prefs->skipEncrypted();
        out.persistTgLockouts = prefs->persistTgLockouts();
        out.autoPpm = prefs->autoPpm();
        out.relaxedCrc = prefs->relaxedCrc();
        out.hangtimeSec = prefs->hangtimeSec();
        out.extraArgs = prefs->extraArgs();
        out.recordCalls = prefs->recordCalls();
        out.recordUnknownOnly = prefs->recordUnknownOnly();
        out.analogMaxGapMs = prefs->analogMaxGapMs();
        out.analogPrerollMs = prefs->analogPrerollMs();
        out.squelchDefault = prefs->squelch();
        out.appReceiver = app_receiver_from_map(prefs->appReceiver());
    }
    return out;
}

QVariantMap
SessionArgsBuilder::resolved(const QVariantMap& system, const SessionArgPrefs& prefs) const {
    QVariantMap input = session_args_apply_app_receiver(system, prefs.appReceiver);
    if (input.value(QStringLiteral("signalSearch")).toBool() && !input.contains(QStringLiteral("searchRanges"))
        && m_searchRanges) {
        input.insert(QStringLiteral("searchRanges"), m_searchRanges());
    }
    return input;
}

bool
SessionArgsBuilder::resolveEncryption(QVariantMap* input, const QString& keySourceUid, SessionArgsError* error,
                                      QString* profileError) const {
    if (profileError != nullptr) {
        profileError->clear();
    }
    if (m_systems && !input->contains(QStringLiteral("encKeyValue"))) {
        const QString source = keySourceUid.isEmpty() ? input->value(QStringLiteral("uid")).toString() : keySourceUid;
        input->insert(QStringLiteral("encKeyValue"), m_systems->keyValueForUid(source));
    }
    const QString profile = input->value(QStringLiteral("decryptionProfileUid")).toString();
    if (profile.isEmpty()) {
        return true;
    }
    QString refusal;
    const QVariantMap configuration = m_profiles ? m_profiles->configuration(profile, &refusal) : QVariantMap();
    if (!refusal.isEmpty() || configuration.isEmpty()) {
        if (error) {
            *error = SessionArgsError::KeyType;
        }
        if (profileError != nullptr) {
            *profileError = std::move(refusal);
        }
        return false;
    }
    for (auto i = configuration.cbegin(); i != configuration.cend(); ++i) {
        input->insert(i.key(), i.value());
    }
    return true;
}

QStringList
SessionArgsBuilder::buildArgs(const QVariantMap& system, const SessionArgPrefs& prefs, SessionArgsError* error,
                              QString* profileError, SessionArgsFault* fault) const {
    QVariantMap input = resolved(system, prefs);
    if (!resolveEncryption(&input, QString(), error, profileError)) {
        return {};
    }
    return session_args_build(input, prefs, error, nullptr, fault);
}

QString
session_args_saved_row_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    SessionArgPrefs asSaved = prefs;
    asSaved.appReceiver = AppReceiver();
    // Issue #1044: a save judges the row as saved; the argv's structure is the start's to judge (with the app's extra
    // options as they are then).
    asSaved.checkStructure = false;
    QVariantMap input = system;
    input.remove(QStringLiteral("appReceiver"));
    SessionArgsError error = SessionArgsError::None;
    QString message;
    (void)session_args_build(input, asSaved, &error, &message);
    if (error == SessionArgsError::None) {
        return QString();
    }
    return message.isEmpty() ? session_args_error_text(error) : message;
}

QVariantMap
session_args_receiver_option_conflict(const QVariantMap& system, const QString& kind, const SessionArgPrefs& prefs) {
    // Issue #1044 (B7): the fields as the argv carries them.
    const TypedInputs inputs = typed_inputs(system, prefs);
    const QVariantMap& typedSystem = inputs.system;
    const SessionArgPrefs& typed = inputs.prefs;

    const struct {
        const char* field = nullptr;
        QString tokens;
        const char* message = nullptr;
    } fields[] = {
        {"decodeFlag", typedSystem.value(QStringLiteral("decodeFlag")).toString(),
         "This site's decode options choose the receiver. Edit the site to change it."},
        {"extraArgs", typedSystem.value(QStringLiteral("extraArgs")).toString(),
         "This site's extra options choose the receiver. Edit the site to change it."},
        {"appExtraArgs", typed.extraArgs,
         "The extra options in Settings choose the receiver. Remove them there to change it here."},
    };

    const auto* chosen = std::find_if(std::begin(fields), std::end(fields),
                                      [&](const auto& field) { return tokens_choose_receiver(field.tokens, kind); });
    if (chosen != std::end(fields)) {
        return {{QStringLiteral("field"), QString::fromLatin1(chosen->field)},
                {QStringLiteral("message"), QString::fromLatin1(chosen->message)}};
    }
    // An option split across the two extra fields, which the start writes one after the other ("-i" ending the site's,
    // its value starting the app's), is read as the start reads it. The decode flag is followed by generated options,
    // so it is read alone above.
    QVariantMap asSaved = typedSystem;
    asSaved.remove(QStringLiteral("appReceiver"));
    const QString joined = fields[1].tokens + QLatin1Char(' ') + fields[2].tokens;
    if (typed_input_chosen(asSaved, typed) || tokens_choose_receiver(joined, kind)) {
        return {{QStringLiteral("field"), QStringLiteral("extraArgs")},
                {QStringLiteral("message"), QString::fromLatin1(fields[1].message)}};
    }
    return {};
}

QVariantMap
SessionArgsBuilder::receiverOptionConflict(const QVariantMap& system, const QString& kind) const {
    return session_args_receiver_option_conflict(system, kind, session_args_prefs(m_prefs));
}

QString
SessionArgsBuilder::savedRowError(const QVariantMap& system, const QString& keySourceUid) const {
    QVariantMap input = system;
    SessionArgsError error = SessionArgsError::None;
    QString profileError;
    if (!resolveEncryption(&input, keySourceUid, &error, &profileError)) {
        return profileError.isEmpty() ? session_args_error_text(error) : profileError;
    }
    return session_args_saved_row_error(input, session_args_prefs(m_prefs));
}

/* The category the start screen maps a refusal by; empty for None. Every key and profile refusal not named here is
   "encryption". */
QString
session_args_error_code(SessionArgsError error) {
    static const struct {
        SessionArgsError error;
        const char* category = nullptr;
    } k_categories[] = {
        {SessionArgsError::Frequency, "frequency"},
        {SessionArgsError::Ppm, "ppm"},
        {SessionArgsError::Hangtime, "hangtime"},
        {SessionArgsError::UnsafeOption, "unsafe-option"},
        {SessionArgsError::AmNeedsRadio, "am-needs-radio"},
        {SessionArgsError::AmBandwidth, "am-bandwidth"},
        {SessionArgsError::TetraNeedsIq, "tetra-needs-iq"},
        {SessionArgsError::TetraRate, "tetra-rate"},
        {SessionArgsError::RecordingMissing, "recording-missing"},
        {SessionArgsError::WindowOption, "window-option"},
        {SessionArgsError::CallRecordingOption, "call-recording-option"},
        {SessionArgsError::CallRecordingNoStorage, "call-recording-option"},
        {SessionArgsError::CallRecordingStaticWav, "call-recording-static-wav"},
        {SessionArgsError::FixedStreamInput, "fixed-stream-input"},
        {SessionArgsError::ExtraIncomplete, "extra-incomplete"},
        {SessionArgsError::RtlSerial, "rtl-serial"},
        {SessionArgsError::Source, "source"},
        {SessionArgsError::Endpoint, "endpoint"},
        {SessionArgsError::AirspySerial, "airspy-serial"},
        {SessionArgsError::AirspySettings, "airspy-settings"},
        {SessionArgsError::ReceiverDamaged, "receiver-damaged"},
        {SessionArgsError::ReceiverOptionDecode, "receiver-option"},
        {SessionArgsError::ReceiverOptionExtras, "receiver-option"},
        {SessionArgsError::ReceiverOptionAppExtras, "receiver-option"},
        {SessionArgsError::ReceiverArgsDecode, "receiver-args"},
        {SessionArgsError::ReceiverArgsExtras, "receiver-args"},
        {SessionArgsError::ReceiverArgsAppExtras, "receiver-args"},
        {SessionArgsError::AirspyFrequency, "airspy-frequency"},
        {SessionArgsError::ExtraStructure, "extra-structure"},
        {SessionArgsError::IqCaptureOption, "iq-capture-option"},
        {SessionArgsError::IqCaptureFile, "iq-capture-file"},
        {SessionArgsError::IqCaptureRequest, "iq-capture-request"},
    };

    if (error == SessionArgsError::None) {
        return QString();
    }
    const auto* const end = std::end(k_categories);
    const auto* const row = std::find_if(std::begin(k_categories), end,
                                         [error](const auto& candidate) { return candidate.error == error; });
    return row != end ? QString::fromLatin1(row->category) : QStringLiteral("encryption");
}

/* Who mends a fixed live stream refusal (issue #947): the field that holds the stream the refusal names. The refusal
   reads the source's extra options, then the app's, then the decode flag (fixed_stream_refusal()), and names the first
   stream it meets; a file path that names one is the source's. Read as the argv carries the fields (issue #1044). */
static QString
fixed_stream_owner(const QVariantMap& system, const SessionArgPrefs& prefs) {
    const TypedInputs typed = typed_inputs(system, prefs);
    if (extra_fixed_stream_kind(typed.system.value(QStringLiteral("extraArgs")).toString()) != DSD_FIXED_STREAM_NONE) {
        return QStringLiteral("item");
    }
    return extra_fixed_stream_kind(typed.prefs.extraArgs) != DSD_FIXED_STREAM_NONE ? QStringLiteral("appExtras")
                                                                                   : QStringLiteral("item");
}

QString
session_args_error_owner(SessionArgsError error, const QVariantMap& system, const SessionArgPrefs& prefs) {
    switch (error) {
        case SessionArgsError::None: return QString();
        case SessionArgsError::ReceiverDamaged: return QStringLiteral("receiver");
        case SessionArgsError::Endpoint:
        case SessionArgsError::RtlSerial:
        case SessionArgsError::AirspySerial:
        case SessionArgsError::AirspySettings:
            return session_args_app_receiver_overridden(system) ? QStringLiteral("receiver") : QStringLiteral("item");
        case SessionArgsError::ReceiverOptionAppExtras:
        case SessionArgsError::ReceiverArgsAppExtras: return QStringLiteral("appExtras");
        case SessionArgsError::FixedStreamInput: return fixed_stream_owner(system, prefs);
        case SessionArgsError::IqCaptureFile: {
            // Issue #940: the field whose -i names the capture (as the argv carries the fields).
            const TypedInputs typed = typed_inputs(system, prefs);
            return capture_input_owner(typed.system, typed.prefs);
        }
        case SessionArgsError::ExtraStructure: {
            // Issue #1044: the field the decoder's check found the fault in.
            SessionArgsError built = SessionArgsError::None;
            SessionArgsFault fault;
            (void)session_args_build(system, prefs, &built, nullptr, &fault);
            return fault.field == SessionArgsField::AppExtras ? QStringLiteral("appExtras") : QStringLiteral("item");
        }
        default: break;
    }
    /* An extra-option refusal the app's own extra options make, whatever the system's say, read as the argv carries
       them (issue #1044, B7). */
    const SessionArgPrefs typed = typed_inputs(system, prefs).prefs;
    const SessionArgsError appOnly = session_args_extra_error(QVariantMap(), typed.extraArgs, typed);
    return appOnly == error ? QStringLiteral("appExtras") : QStringLiteral("item");
}

/* The start check's verdict: @p message, when given, is the sentence to show in place of the error's own text, and
   @p owner who fixes it (session_args_error_owner()). */
static QVariantMap
validationResult(SessionArgsError error, const QString& message = QString(), const QString& owner = QString()) {
    QVariantMap result;
    result.insert(QStringLiteral("ok"), error == SessionArgsError::None);
    result.insert(QStringLiteral("error"), session_args_error_code(error));
    result.insert(QStringLiteral("errorText"), message.isEmpty() ? session_args_error_text(error) : message);
    result.insert(QStringLiteral("category"), owner);
    if (error == SessionArgsError::AmBandwidth) {
        result.insert(QStringLiteral("bandwidthChoices"), session_args_am_bandwidth_choices());
    }
    return result;
}

QVariantMap
SessionArgsBuilder::verdict(SessionArgsError error, const QVariantMap& system, const SessionArgPrefs& prefs,
                            const QString& profileError, const SessionArgsFault* fault) {
    if (error == SessionArgsError::ExtraStructure) {
        // Issue #1044: the field the fault lies in says who mends it; the sentences name it.
        const SessionArgsFault found = fault != nullptr ? *fault : SessionArgsFault();
        const QString name = system.value(QStringLiteral("name")).toString();
        QVariantMap result = validationResult(error, session_args_structure_text(found, name, true),
                                              found.field == SessionArgsField::AppExtras ? QStringLiteral("appExtras")
                                                                                         : QStringLiteral("item"));
        result.insert(QStringLiteral("field"), session_args_field_name(found.field));
        result.insert(QStringLiteral("shortText"), session_args_structure_text(found, name, false));
        result.insert(QStringLiteral("code"), session_args_error_code(error));
        result.insert(QStringLiteral("detail"), found.detail);
        return result;
    }
    // A preflight refusal's own sentence (AirspyFrequency names the frequency and the item).
    QString message;
    if (error == SessionArgsError::None || session_args_preflight_error(system, prefs, &message) != error) {
        message.clear();
    }
    if (error == SessionArgsError::FixedStreamInput) {
        /* The input the refusal names (issue #947), in build_refusal()'s order: the extra options', else the file
           path's. */
        const TypedInputs typed = typed_inputs(system, prefs);
        const QString tokens = typed.system.value(QStringLiteral("extraArgs")).toString() + QLatin1Char(' ')
                               + typed.prefs.extraArgs + QLatin1Char(' ')
                               + typed.system.value(QStringLiteral("decodeFlag")).toString();
        const dsd_fixed_stream_kind extra = extra_fixed_stream_kind(tokens);
        if (extra != DSD_FIXED_STREAM_NONE) {
            message = fixed_stream_extra_text(extra);
        } else {
            (void)fixed_stream_file_error(system, &message);
        }
    }
    QVariantMap result = validationResult(error, message, session_args_error_owner(error, system, prefs));
    // Why the system's decryption profile cannot serve it, which the profile and not the key fields fixes: the start
    // screen shows it in place of its general encryption sentence.
    const QString profile = error == SessionArgsError::ProfileProtocol || error == SessionArgsError::ProfileArguments
                                ? session_args_error_text(error)
                                : profileError;
    if (error != SessionArgsError::None && !profile.isEmpty()) {
        result.insert(QStringLiteral("profileError"), profile);
    }
    return result;
}

QVariantMap
SessionArgsBuilder::build(const QVariantMap& system, const QString& kind) const {
    SessionArgsError error = SessionArgsError::None;
    QString profileError;
    SessionArgsFault fault;
    QVariantMap input;
    SessionArgPrefs prefs;
    (void)startCandidate(system, kind, &error, &profileError, &fault, &input, &prefs);
    return verdict(error, input, prefs, profileError, &fault);
}

QStringList
SessionArgsBuilder::startCandidate(const QVariantMap& system, const QString& kind, SessionArgsError* error,
                                   QString* profileError, SessionArgsFault* fault, QVariantMap* input,
                                   SessionArgPrefs* prefs) const {
    SessionArgPrefs used = session_args_prefs(m_prefs);
    QVariantMap resolvedInput = resolved(system, used);
    addStartPaths(&resolvedInput, &used, kind);
    SessionArgsError refused = SessionArgsError::None;
    QStringList args = buildArgs(resolvedInput, used, &refused, profileError, fault);
    if (error != nullptr) {
        *error = refused;
    }
    if (input != nullptr) {
        *input = std::move(resolvedInput);
    }
    if (prefs != nullptr) {
        *prefs = std::move(used);
    }
    return args;
}

QString
SessionArgsBuilder::startRefusalText(const QVariantMap& map, const QString& kind) const {
    const QVariantMap preflight = preflightError(map);
    if (!preflight.isEmpty()) {
        return preflight.value(QStringLiteral("message")).toString();
    }
    const QVariantMap built = build(map, kind);
    return built.value(QStringLiteral("ok")).toBool() ? QString() : built.value(QStringLiteral("errorText")).toString();
}

void
SessionArgsBuilder::addStartPaths(QVariantMap* input, SessionArgPrefs* prefs, const QString& kind) const {
    if (kind == QLatin1String("saved") && m_systems != nullptr) {
        const QString uid = SavedSystemsModel::canonicalUid(input->value(QStringLiteral("uid")).toString());
        if (!uid.isEmpty() && m_systems->rowForUid(uid) >= 0) {
            QVariantMap channels = *input;
            channels.insert(QStringLiteral("dmrChannels"), m_systems->dmrChannels(uid));
            const QString path = SavedSystemsModel::dmrChannelsFilePath(uid);
            /* One too long for the decoder is left out, as the start leaves it out (prepareDmrChannels()), rather than
               refused by the decoder's value check (issue #1037). */
            if (!session_args_dmr_channels_csv(channels).isEmpty()
                && static_cast<size_t>(path.toUtf8().size()) < sizeof(dsd_opts::dmr_chan_overrides_file)) {
                input->insert(QStringLiteral("dmrChanOverridesPath"), path);
            }
        }
    }
    if (m_recordingSessions != nullptr && prefs->recordingFolder.isEmpty()) {
        // A stand-in: the folder a start records into is absolute, and only its name goes into the argv.
        prefs->recordingFolder = QDir::rootPath() + QStringLiteral("dsd-neo-recordings");
    }
}

namespace {

/* Saved system @p uid's failure episode for its channels file. @p failed: this start could not
   pass them (the episode stays, so a dismissed notice stays dismissed while they keep failing); otherwise a start handed
   the host an argv that passes them, or that has none to pass, and a failure before it is over, so the next one is a
   new episode. For the whole process, as the notice list is. */
quint64
dmr_channels_episode(const QString& uid, bool failed) {
    struct Episode {
        quint64 number = 0;
        bool failed = false;
    };

    static std::mutex lock;
    static QHash<QString, Episode> episodes;
    const std::lock_guard<std::mutex> locker(lock);
    Episode& episode = episodes[uid];
    if (!failed && episode.failed) {
        ++episode.number;
    }
    episode.failed = failed;
    return episode.number;
}

/* The notice list's name for saved system @p uid's channels file. */
QString
dmr_channels_notice_name(const QString& uid) {
    return QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv");
}

/* Discussion #900 F3: saved system @p uid's channels file could not be written (@p reason), so its start goes on without
   them. Logged, and posted on the notice list Home's card shows, one per system's file and failure episode. */
void
note_dmr_channels_unwritten(const QString& uid, const QString& reason) {
    const QString name = dmr_channels_notice_name(uid);
    LOG_WARN("%s could not be written (%s): the saved system starts without its DMR Tier III channels.\n",
             qUtf8Printable(name), qUtf8Printable(reason));
    json_store_post_notice({name, reason, QString(), dmr_channels_episode(uid, true)});
}

/* Whether the decoder can take @p path as --dmr-chan-overrides (its field, NUL included). */
bool
dmr_channels_path_fits(const QString& path) {
    return static_cast<size_t>(path.toUtf8().size()) < sizeof(dsd_opts::dmr_chan_overrides_file);
}

/* A start handed the host an argv with saved system @p uid's channels, or with none to pass: a failure before it is over.
   Its notice is withdrawn, so the next failure is a new notice whether or not this one was dismissed. Nothing for an
   empty @p uid: no saved system's start, or one whose channels could not be passed. */
void
note_dmr_channels_passed(const QString& uid) {
    if (uid.isEmpty()) {
        return;
    }
    (void)dmr_channels_episode(uid, false);
    json_store_withdraw_notice(dmr_channels_notice_name(uid));
}

} // namespace

QString
SessionArgsBuilder::prepareDmrChannels(QVariantMap* input) const {
    QString uid = SavedSystemsModel::canonicalUid(input->value(QStringLiteral("uid")).toString());
    if (uid.isEmpty()) {
        return {};
    }
    // The saved system's own entries, not whatever copy of them the map the start was handed carries.
    if (m_systems != nullptr && m_systems->rowForUid(uid) >= 0) {
        input->insert(QStringLiteral("dmrChannels"), m_systems->dmrChannels(uid));
    }
    const QByteArray csv = session_args_dmr_channels_csv(*input);
    if (csv.isEmpty()) {
        SavedSystemsModel::removeDmrChannelsFile(uid);
        return uid;
    }
    const QString path = SavedSystemsModel::dmrChannelsFilePath(uid);
    QString reason;
    if (!dmr_channels_path_fits(path)) {
        note_dmr_channels_unwritten(uid, QStringLiteral("its path is too long for the decoder"));
        return {};
    }
    if (!SavedSystemsModel::writeDmrChannelsFile(uid, csv, &reason)) {
        note_dmr_channels_unwritten(uid, reason);
        return {};
    }
    input->insert(QStringLiteral("dmrChanOverridesPath"), path);
    return uid;
}

QStringList
SessionArgsBuilder::buildForStart(const QVariantMap& system, SessionArgPrefs* prefs, const DecoderHost* host,
                                  const QString& kind, SessionArgsError* error, bool* recording, QString* channelsUid,
                                  QString* profileError, SessionArgsFault* fault) const {
    QStringList args = buildArgs(system, *prefs, error, profileError, fault);
    // Discussion #900 F3: a saved system starts with its own Tier III channels; Explore and a search with none.
    QVariantMap input = system;
    channelsUid->clear();
    if (*error == SessionArgsError::None && kind == QLatin1String("saved")) {
        *channelsUid = prepareDmrChannels(&input);
        args = buildArgs(input, *prefs, error, profileError, fault);
    }
    *recording = *error == SessionArgsError::None && host != nullptr && m_recordingSessions != nullptr;
    if (*recording) {
        // A saved system records into its own folder; Explore and Signal search share one, whatever uid the map
        // carries. The folder goes into the argv, so the system is built again with it once it is known valid.
        const QString uid = system.value(QStringLiteral("uid")).toString();
        const bool saved = kind == QLatin1String("saved") && !uid.isEmpty();
        const QString folder =
            m_recordingSessions->beginSession(saved ? QStringLiteral("saved") : QStringLiteral("explore"), uid,
                                              system.value(QStringLiteral("name")).toString());
        // Built again either way: with no folder, an extra -P would record outside the app's storage and is refused.
        // Gate r4 K3: the prefs the final build ran with, so the verdict names who fixes a refusal of them (an
        // extra -P with no storage is the app's own extra options').
        prefs->recordingFolder = folder;
        prefs->recordingUnavailable = folder.isEmpty();
        args = buildArgs(input, *prefs, error, profileError, fault);
    }
    return args;
}

void
SessionArgsBuilder::endUnstartedRecording(bool recording, bool started, const DecoderHost* host) const {
    if (recording && !started && !host->sessionActive()) {
        m_recordingSessions->endSession();
    }
}

QVariantMap
SessionArgsBuilder::start(const QVariantMap& system, DecoderHost* host, const QString& kind) const {
    return startSession(system, host, kind, false, -1, -1);
}

QVariantMap
SessionArgsBuilder::start(const QVariantMap& system, DecoderHost* host, const QString& kind,
                          qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) const {
    return startSession(system, host, kind, true, expectedStopGeneration, expectedForegroundEpoch);
}

namespace {

/* A start refused before the host was asked: @p error and its sentence @p text. */
QVariantMap
start_refused(const QString& error, const QString& text) {
    return {{QStringLiteral("ok"), false},
            {QStringLiteral("error"), error},
            {QStringLiteral("errorText"), text},
            {QStringLiteral("started"), false},
            {QStringLiteral("superseded"), false}};
}

/* A start's expectation that is a read that failed. */
bool
expectation_unreadable(bool expects, qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) {
    return expects && (expectedStopGeneration < 0 || expectedForegroundEpoch < 0);
}

/* The sentence a capture the store's last check refused (@p code) shows. */
QString
capture_space_text(const QString& code) {
    if (code == QLatin1String("space")) {
        return QStringLiteral(
            "There is no longer room for this I/Q capture: it needs its limit plus 200 MiB free. Free "
            "up some storage or choose a smaller limit, then try again.");
    }
    if (code == QLatin1String("unknownSpace")) {
        return QStringLiteral("DSD-neo could not read how much storage is free, so it did not start the I/Q capture. "
                              "Try again.");
    }
    return QStringLiteral("The I/Q capture's folder is no longer there. Try Start and record I/Q again.");
}

} // namespace

QString
session_args_capture_route_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    const QVariantMap effective = session_args_apply_app_receiver(system, prefs.appReceiver);
    const QString source = effective.value(QStringLiteral("sourceType")).toString();
    if (source != QLatin1String("usb") && source != QLatin1String("rtltcp") && source != QLatin1String("airspy")) {
        return QStringLiteral("Record I/Q needs a system on an RTL-SDR, rtl_tcp or Airspy receiver.");
    }
    // A recording start carries nothing typed: no field can choose another input, an inspection or another receiver.
    if (!system.value(QStringLiteral("extraArgs")).toString().trimmed().isEmpty()) {
        return QStringLiteral("To record I/Q, clear this system's Extra decoder arguments (Edit, then Advanced).");
    }
    if (!prefs.extraArgs.trimmed().isEmpty()) {
        return QStringLiteral("To record I/Q, clear the Extra decoder arguments in Settings.");
    }
    if (!session_args_recording_decode_flags().contains(system.value(QStringLiteral("decodeFlag")).toString())) {
        return QStringLiteral("To record I/Q, choose one of the decode modes for this system (Edit, then Decode).");
    }
    return {};
}

QStringList
session_args_recording_decode_flags() {
    // The mode picker's flags (qml/Util.js DECODE_MODES), compared as saved: a QML test starts recording with each picker
    // flag, and UI_QT_SESSION_ARGS holds this list to those thirteen.
    static const QStringList kFlags{QString(),
                                    QStringLiteral("-ft"),
                                    QStringLiteral("-mq"),
                                    QStringLiteral("-fs"),
                                    QStringLiteral("-fi"),
                                    QStringLiteral("-fn"),
                                    QStringLiteral("-fm"),
                                    QStringLiteral("-fd"),
                                    QStringLiteral("-fy"),
                                    QStringLiteral("-fz"),
                                    QStringLiteral("-fT"),
                                    QStringLiteral("-fA"),
                                    QStringLiteral("-fM")};
    return kFlags;
}

QVariantMap
SessionArgsBuilder::startRecording(const QVariantMap& system, DecoderHost* host, const QString& capturePath,
                                   int maxMb) const {
    const CaptureStart capture{capturePath, maxMb};
    return startSession(system, host, QStringLiteral("saved"), false, -1, -1, &capture);
}

QString
SessionArgsBuilder::captureRefusal(const QVariantMap& system) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return session_args_capture_route_error(resolved(system, prefs), prefs);
}

QVariantMap
SessionArgsBuilder::takeCapture(const QVariantMap& input, const CaptureStart* capture, SessionArgPrefs* prefs) const {
    if (capture == nullptr) {
        return {};
    }
    const QString route = capture->maxMb > 0 && !capture->path.isEmpty()
                              ? session_args_capture_route_error(input, *prefs)
                              : QStringLiteral("The I/Q capture could not be set up. Try again.");
    if (!route.isEmpty()) {
        return start_refused(QStringLiteral("iq-capture-route"), route);
    }
    prefs->iqCapturePath = capture->path;
    prefs->iqCaptureMaxMb = capture->maxMb;
    return {};
}

QVariantMap
SessionArgsBuilder::startSession(const QVariantMap& system, DecoderHost* host, const QString& kind, bool expects,
                                 qint64 expectedStopGeneration, qint64 expectedForegroundEpoch,
                                 const CaptureStart* capture) const {
    if (expectation_unreadable(expects, expectedStopGeneration, expectedForegroundEpoch)) {
        // A value that could not be read: guessing "no user stop" could start over the user's Stop, and guessing "still
        // in the foreground" could start while the app is hidden.
        return start_refused(QStringLiteral("stop-generation"), DecoderHost::stopGenerationUnreadableText());
    }
    SessionArgsError error = SessionArgsError::None;
    bool recording = false;
    QString channelsUid;
    QString profileError;
    SessionArgsFault fault;
    // Issue #924: one prefs snapshot for the whole start: the receiver it runs on, every build and the verdict.
    SessionArgPrefs prefs = session_args_prefs(m_prefs);
    const QVariantMap input = resolved(system, prefs);
    // Issue #940: startRecording()'s capture rides this start only; its route is checked before any build begins a
    // recording.
    QVariantMap refused = takeCapture(input, capture, &prefs);
    if (!refused.isEmpty()) {
        return refused;
    }
    const QStringList args =
        buildForStart(input, &prefs, host, kind, &error, &recording, &channelsUid, &profileError, &fault);
    auto result = verdict(error, input, prefs, profileError, &fault);
    refused = admitCapture(capture, error == SessionArgsError::None, recording, host);
    if (!refused.isEmpty()) {
        return refused;
    }
    // Noted only for a start that goes to the host: the build with the folder can still refuse it, as a scan list's can.
    const bool asked = error == SessionArgsError::None && host != nullptr;
    if (!args.isEmpty()) {
        result.insert(QStringLiteral("receiver"), session_args_receiver_of_map(input));
    }
    if (asked) {
        host->noteStartAttempt(input.value(QStringLiteral("sourceType")).toString());
        // The argv that goes to the host passes the saved channels (or has none to pass): a failure before is over.
        note_dmr_channels_passed(channelsUid);
    }
    const bool started =
        asked
        && (expects ? host->startWithStopExpectation(args, expectedStopGeneration, expectedForegroundEpoch)
                    : host->start(args));
    endUnstartedRecording(recording, started, host);
    result.insert(QStringLiteral("started"), started);
    if (expects) {
        // Only the host's answer to this start: a flag left from an earlier one says nothing of a build error.
        result.insert(QStringLiteral("superseded"), asked && !started && host->startSuperseded());
    }
    retainProfile(system, started, host);
    return result;
}

void
SessionArgsBuilder::retainProfile(const QVariantMap& system, bool started, const DecoderHost* host) const {
    if (started && host->sessionActive() && m_profiles) {
        m_profiles->retainForSession(system.value("decryptionProfileUid").toString());
    }
}

QVariantMap
SessionArgsBuilder::admitCapture(const CaptureStart* capture, bool built, bool recording,
                                 const DecoderHost* host) const {
    // The store's last check runs on the finished argv, just before the host: the build can write files and wait on the
    // recording store meanwhile. A refusal ends the recording session the build began.
    if (capture == nullptr || !built || host == nullptr) {
        return {};
    }
    const QString code =
        m_captureAdmission ? m_captureAdmission(capture->path, capture->maxMb) : QStringLiteral("gone");
    if (code.isEmpty()) {
        return {};
    }
    endUnstartedRecording(recording, false, host);
    return start_refused(QStringLiteral("iq-capture-space"), capture_space_text(code));
}

bool
// cppcheck-suppress functionStatic // Q_INVOKABLE: QML calls this on the sessionArgs context object.
SessionArgsBuilder::freqValid(const QString& freqMhz) const {
    return session_args_freq_valid(freqMhz);
}

QVariantMap
SessionArgsBuilder::withAppReceiver(const QVariantMap& map) const {
    return session_args_apply_app_receiver(map, session_args_prefs(m_prefs).appReceiver);
}

QVariantMap
SessionArgsBuilder::startReceiver(const QVariantMap& map, bool scanList) const {
    (void)scanList; // A list map resolves as any other (gate r4 R22).
    return session_args_start_receiver(map, session_args_prefs(m_prefs));
}

bool
SessionArgsBuilder::appReceiverApplies(const QVariantMap& map) const {
    return session_args_app_receiver_applies(map, session_args_prefs(m_prefs).appReceiver);
}

QVariantMap
SessionArgsBuilder::preflightError(const QVariantMap& map) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    const QVariantMap input = resolved(map, prefs);
    QString message;
    const SessionArgsError error = session_args_preflight_error(input, prefs, &message);
    if (error == SessionArgsError::None) {
        return {};
    }
    QVariantMap refusal{{QStringLiteral("code"), session_args_error_code(error)},
                        {QStringLiteral("category"), session_args_error_owner(error, input, prefs)},
                        {QStringLiteral("message"), message.isEmpty() ? session_args_error_text(error) : message}};
    // As a build refusal carries them: the widths the start's own sentence offers.
    if (error == SessionArgsError::AmBandwidth) {
        refusal.insert(QStringLiteral("bandwidthChoices"), session_args_am_bandwidth_choices());
    }
    return refusal;
}

QString
SessionArgsBuilder::endpointError(const QString& host, const QVariant& port) {
    return session_args_endpoint_error(host, port);
}

bool
SessionArgsBuilder::airspySerialValid(const QString& serial) {
    return app_receiver_airspy_serial_valid(serial);
}

QVariantMap
session_args_effective_airspy(const QVariantMap& airspy) {
    QVariantMap effective = app_receiver_airspy_defaults();
    for (const QString& key : app_receiver_airspy_keys()) {
        if (key != QLatin1String("serial") && airspy.contains(key)) {
            effective.insert(key, app_receiver_airspy_value(key, airspy.value(key)));
        }
    }
    // The device: as an Airspy's serial compares, without case; one no text names stays apart from every serial.
    const QVariant serial = app_receiver_airspy_serial_text(airspy.value(QStringLiteral("serial")));
    effective.insert(QStringLiteral("serial"), serial.isNull() ? QStringLiteral("?") : serial.toString().toUpper());
    return effective;
}

QVariantMap
SessionArgsBuilder::effectiveAirspy(const QVariant& airspy) {
    return session_args_effective_airspy(airspy.toMap());
}

QVariant
SessionArgsBuilder::airspySerialText(const QVariant& serial) {
    return app_receiver_airspy_serial_text(serial);
}

QString
SessionArgsBuilder::airspyValue(const QString& key, const QVariant& value) {
    return app_receiver_airspy_value(key, value);
}

QString
SessionArgsBuilder::amBandwidthError(const QString& sourceType, int bandwidthKhz) const {
    int khz = bandwidthKhz;
    if (khz <= 0) {
        khz = m_prefs != nullptr ? m_prefs->bandwidthKhz() : SessionArgPrefs().bandwidthKhz;
    }
    return session_args_am_fits_bandwidth(sourceType, khz) ? QString()
                                                           : session_args_error_text(SessionArgsError::AmBandwidth);
}

bool
SessionArgsBuilder::extraArgsSetPauseHold() const {
    return m_prefs != nullptr && session_args_extra_sets_pause_hold(m_prefs->extraArgs());
}

bool
SessionArgsBuilder::extraArgsSetPreroll() const {
    return m_prefs != nullptr && session_args_extra_sets_preroll(m_prefs->extraArgs());
}

int
SessionArgsBuilder::effectiveBandwidthKhz(const QString& decodeFlag, const QString& sourceType,
                                          int bandwidthKhz) const {
    const int prefsKhz = m_prefs != nullptr ? m_prefs->bandwidthKhz() : SessionArgPrefs().bandwidthKhz;
    return session_args_effective_bandwidth_khz(decodeFlag, sourceType, bandwidthKhz, prefsKhz);
}

QString
SessionArgsBuilder::tetraRateError(const QString& decodeFlag, const QString& sourceType, int bandwidthKhz) const {
    if (!decode_flag_names(decodeFlag, QStringLiteral("-fT"))) {
        return QString();
    }
    return session_args_tetra_rate_error(sourceType, effectiveBandwidthKhz(decodeFlag, sourceType, bandwidthKhz));
}

// cppcheck-suppress functionStatic // Q_INVOKABLE: QML validation uses the shared startup rules.
QString
SessionArgsBuilder::keyError(const QString& type, const QString& value, const QString& csvPath, int force,
                             const QString& protocol) const {
    QString rule = session_args_key_protocol_error(protocol, type, value);
    if (!rule.isEmpty()) {
        return rule;
    }
    const QStringList types{QStringLiteral("basic"),     QStringLiteral("hex"),          QStringLiteral("rc4"),
                            QStringLiteral("scrambler"), QStringLiteral("m17Scrambler"), QStringLiteral("m17Aes")};
    const QVariantMap fields{{QStringLiteral("keyCsvPath"), csvPath}, {QStringLiteral("encForceKey"), force}};
    return session_args_error_text(validate_key_args(fields, type, value, types.indexOf(type)));
}

} // namespace dsd_qt
