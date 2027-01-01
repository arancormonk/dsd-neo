// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
.pragma library

// The tuning part of a screen-reader step (issue #782; SpeechPacer). A scan
// can hop every 300 ms, and each hop moves the target and its frequency: were
// those a step, every reading paced by one would be read out at the step
// floor for as long as the scan runs. So while a scan rotates its step is
// whether it is held, as the scan header's; off a scan, a new frequency or
// target is a step. "Rotates" is the running-scan predicate (a trunk scan or
// a -Y channel scan, not a paused one), not the list's size: a -Y scan has no
// target count, and a paused trunk scan keeps its count while the operator tunes.
function tuneStep(m) {
    if (m.scanRotationActive === true)
        return "scan|" + (m.scanHold === true);
    return "tune|" + m.scanTargetId + "|" + m.centerFreqHz;
}

// Only numeric talkgroups get the TG prefix; callsigns remain names in their own right.
// An empty tgText is a target that has not decoded: no "TG " with nothing after it.
function talkgroupHeadline(name, tgText, tgId) {
    return tgId > 0 && tgText.length > 0 && name === tgText ? "TG " + tgText : name.length > 0 ? name : tgText;
}

// dsd_call_kind's private voice call (issue #773): one radio calling another, so its
// target is a radio, never a talkgroup.
var CALL_KIND_PRIVATE = 3;

function callIsPrivate(kind) {
    return kind === CALL_KIND_PRIVATE;
}

// A call no party named (#773): no target text or number and no source. TETRA speech
// before a D-SETUP, a DMR call whose link control could not be read (#1036), and X2-TDMA
// and ProVoice voice, which never carry identity. Analog has no protocol label, so its
// channel keeps naming its call.
function callIsAnonymous(tgText, tgId, srcText, protocolLabel) {
    return tgText.length === 0 && !(tgId > 0) && srcText.length === 0 && protocolLabel.length > 0;
}

// An EDACS call whose target is no numbered talkgroup, but named by its text: a system
// all-call or a call to group 0 (issue #1009). "TG " never goes before it.
function targetIsEdacsText(tgText, tgId, protocolLabel) {
    return tgText.length > 0 && !(tgId > 0) && (protocolLabel === "EDACS" || protocolLabel === "ProVoice");
}

// What the hero and the second-slot strip headline a call with. A private call names
// its other party: that radio's label, else its text (a callsign), else a known nonzero
// id as "ID n", else "Private call" -- never a service or channel name, which would read
// as a talkgroup. A call no party named names its protocol. Everything else is a
// talkgroup call, headlined as before.
function callHeadline(kind, name, tgText, tgId, tgLabel, srcText, protocolLabel) {
    if (callIsPrivate(kind)) {
        if (tgLabel.length > 0)
            return tgLabel;
        if (tgText.length > 0 && !(tgId > 0 && tgText === idText(tgId)))
            return tgText;
        return tgId > 0 ? qsTr("ID %1").arg(idText(tgId)) : qsTr("Private call");
    }
    if (callIsAnonymous(tgText, tgId, srcText, protocolLabel))
        return qsTr("%1 call").arg(protocolLabel);
    return talkgroupHeadline(name, tgText, tgId);
}

// Issue #644: the action that listens to the tuned channel with its own
// settings (Main's listenActions). One saved system says what it starts,
// "Start “Name”", as Signal search does; a scan-list row, or several of either
// (which open a menu), say "Listen with its settings".
function listenText(actions) {
    return actions.length === 1 && actions[0].key === "saved" ? actions[0].text : qsTr("Listen with its settings");
}

// What a screen reader says for that action: the one action's own name
// ("Listen to Hospital / ER desk with its settings"), and why it cannot run
// when it cannot, as its menu row says it; or how many there are.
function listenAccessibleName(actions) {
    if (actions.length !== 1)
        return qsTr("Listen with its settings: %1 to choose from").arg(actions.length);
    var action = actions[0];
    return action.accessibleName + (action.enabled === false && action.description ? ". " + action.description : "");
}

// The names of those actions, once each, as the tuned-name line joins them.
function listenNames(actions) {
    var names = [];
    for (var action of actions) {
        if (names.indexOf(action.name) < 0)
            names.push(action.name);
    }
    return names.join(" / ");
}

// String.arg(double) uses QString's six-significant-digit formatting. Convert
// numeric IDs to decimal text first so seven-digit IDs never become exponents.
function idText(id) {
    var n = Number(id);
    return isFinite(n) ? String(Math.round(n)) : "";
}

// Decode chip catalog: label ↔ CLI flags. The empty flag is the engine's own
// default, the Auto decoder set (-fa: NXDN and every other digital mode
// except TETRA), so "Auto" passes nothing. Each entry carries the whole flag set
// its system type needs — the user picks what they are listening to, never a
// demodulator: a simulcast P25 site needs QPSK (`-mq`) or it reads at ~1 dB
// and never locks, so that travels with the chip rather than surfacing as a
// "modulation" question.
var DECODE_MODES = [
    {
        label: "Auto", short: "Auto", flag: "",
        hint: "Decodes every digital mode except TETRA (NXDN included) — good first choice for most systems."
    },
    {
        // -ft, not -f1: the statewide/county systems this chip is pitched at are
        // commonly Phase 2, and -f1 sets frame_p25p2=0 — every Phase 2 voice
        // grant would tune and stay permanently mute. -ft keeps the P25p1
        // control channel plus both voice phases.
        // trunked: an explicit P25 pick almost certainly means a trunked
        // system, so the wizard suggests turning call-following on. Only the
        // two P25 chips carry it — DMR, NXDN and TETRA trunk too, but
        // conventional use (TETRA's direct mode) is common enough there that
        // neither answer is a safe suggestion.
        label: "P25", short: "P25", flag: "-ft", trunked: true,
        hint: "Standard P25 — most statewide and county digital systems."
    },
    {
        // -mq alone, not -f1 -mq: QPSK is what LSM needs, and the engine's default
        // decode set, Auto, already covers both P25 Phase 1 and Phase 2.
        label: "P25 Simulcast", short: "P25 LSM", flag: "-mq", trunked: true,
        hint: "Simulcast P25 (LSM) — pick this when standard P25 never locks or sounds garbled."
    },
    {
        label: "DMR", short: "DMR", flag: "-fs",
        hint: "DMR — businesses, ham repeaters and some public safety."
    },
    {
        label: "NXDN48", short: "NXDN48", flag: "-fi",
        hint: "NXDN 4800 — NEXEDGE and IDAS narrowband."
    },
    {
        label: "NXDN96", short: "NXDN96", flag: "-fn",
        hint: "NXDN 9600 — wideband NEXEDGE."
    },
    {
        // -fm, lowercase: -fM is AM. Issue #890: a dPMR system can be saved, and so join a
        // scan list, like the other simplex modes.
        label: "dPMR", short: "dPMR", flag: "-fm",
        hint: "dPMR — digital PMR446 and 6.25 kHz business radio."
    },
    {
        label: "D-STAR", short: "D-STAR", flag: "-fd",
        hint: "D-STAR — ham digital voice."
    },
    {
        label: "YSF", short: "YSF", flag: "-fy",
        hint: "Yaesu System Fusion — ham digital voice."
    },
    {
        label: "M17", short: "M17", flag: "-fz",
        hint: "M17 — open-source ham digital voice."
    },
    {
        // No `trunked`: -fT decodes a trunked (TMO) network and direct mode
        // (DMO) alike, and DMO is not trunked. With call-following on, the
        // decoder keeps speech off any channel it has not tuned to for a call,
        // so suggesting it would leave a DMO channel silent with no error to
        // explain it; on a TMO control channel the user turns it on.
        // iqOrSymbols: its pi/4-DQPSK symbols come from a radio's I/Q, or from
        // a symbol capture (.bin) of them; demodulated audio has lost them.
        label: "TETRA", short: "TETRA", flag: "-fT", iqOrSymbols: true,
        hint: "TETRA — trunked networks (TMO) and direct mode (DMO). Needs a radio source at a 72 kHz bandwidth, or a symbol capture."
    },
    {
        // -fA is the analog monitor. On a radio it receives narrowband FM through
        // the NFM channel filter, whose width the Radio sheet sets (issue #525).
        label: "NFM — analog FM", short: "NFM", flag: "-fA",
        hint: "Analog narrowband FM voice — repeaters, business and public-service radio."
    },
    {
        // -fM is native AM (issue #524): the engine demodulates it from the
        // radio's I/Q. Audio from a network or file source arrives already
        // demodulated, so iqOnly chips are offered only for radio sources.
        label: "AM", short: "AM", flag: "-fM", iqOnly: true,
        hint: "Analog AM voice — airband and other AM channels. Needs a radio source."
    }
]

// Whether a decode flag is a chip only a radio source can run (iqOnly: AM,
// issue #524). Network and file audio arrives already demodulated.
function decodeFlagNeedsRadio(flag) {
    for (var i = 0; i < DECODE_MODES.length; i++) {
        if (DECODE_MODES[i].iqOnly === true && DECODE_MODES[i].flag === flag)
            return true
    }
    return false
}

// Whether a decode flag is a chip only a radio source or a symbol capture file
// can run (iqOrSymbols: TETRA).
function decodeFlagNeedsIqOrSymbols(flag) {
    for (var i = 0; i < DECODE_MODES.length; i++) {
        if (DECODE_MODES[i].iqOrSymbols === true && DECODE_MODES[i].flag === flag)
            return true
    }
    return false
}

// Whether a file path opens as a symbol capture, as the engine dispatches a
// file: the last "." of the whole path starts ".bin", ".raw" or ".sym".
function isSymbolCapture(path) {
    var dot = path.lastIndexOf(".")
    var extension = dot >= 0 ? path.substring(dot, dot + 4) : ""
    return extension === ".bin" || extension === ".raw" || extension === ".sym"
}

// Whether an RTL-SDR serial field holds what an rtl:serial= spec can carry:
// empty (the first device), or the decoder's own rule,
// dsd_rtl_serial_is_valid(), which session_args_rtl_serial_valid() applies
// again when the argv is built: 1 to 127 printable ASCII characters, no ':'
// (the spec's separator) or '"', no space at either end. Never trimmed: " A"
// is refused rather than silently opening the dongle named "A".
function rtlSerialValid(text) {
    return text.length === 0 || (text.length <= 127 && /^[\x20-\x7e]*$/.test(text) && !/[:"]/.test(text)
                                 && text[0] !== " " && text[text.length - 1] !== " ")
}

// What an RTL-SDR serial field says when rtlSerialValid() refuses its text.
function rtlSerialError(text) {
    return rtlSerialValid(text) ? "" : qsTr("Enter up to 127 printable ASCII characters, with no : or \" and no space at either end.")
}

// The NFM channel widths the Radio sheet steps through, in Hz: the full RF
// passband the channel filter keeps, not the tuner or audio bandwidth. The
// engine accepts any whole Hz from 8000 to 25000 (the terminal row and the CLI
// take those); these are the common channel plans. 16000 is the default.
var NFM_WIDTHS_HZ = [8000, 11250, 12500, 16000, 20000, 25000]
var NFM_DEFAULT_WIDTH_HZ = 16000

// The AM channel widths the Radio sheet steps through under the AM preset
// (issue #524), likewise: the engine accepts any whole Hz from 5000 to 20000;
// these are the common steps. 6000 is the default.
var AM_WIDTHS_HZ = [5000, 6000, 8000, 10000, 15000, 20000]
var AM_DEFAULT_WIDTH_HZ = 6000

// A channel width as kHz text with trailing zeros dropped, as the engine prints
// it (dsd_analog_width_format()): "12.5 kHz", "11.25 kHz", "16 kHz".
function widthKhzText(hz) {
    return String(hz / 1000) + " kHz"
}

// The width in @a widths after (direction 1) or before (-1) @a hz, or -1 at
// the end of the list. A width between steps moves to the nearest one in that
// direction. @a maxHz, when above 0, is the widest width the DSP rate filters:
// steps above it are skipped, since the engine would refuse them.
function nextWidthIn(widths, hz, direction, maxHz) {
    var fits = function (w) { return !(maxHz > 0) || w <= maxHz }
    if (direction > 0) {
        for (var i = 0; i < widths.length; i++) {
            if (widths[i] > hz && fits(widths[i]))
                return widths[i]
        }
    } else {
        for (var j = widths.length - 1; j >= 0; j--) {
            if (widths[j] < hz && fits(widths[j]))
                return widths[j]
        }
    }
    return -1
}

// Flags a saved system may carry that the chip catalog above does not offer:
// one left over from an older catalog, and the composite forms the
// RadioReference import picks on the user's behalf. They keep their saved
// behavior (the session-args builder splices the stored flag verbatim); this map
// only keeps their card label honest, since decodeLabel() matches DECODE_MODES
// on the whole flag string and would otherwise read "Auto".
//
// EDACS deliberately stays out of DECODE_MODES: that array is the user-pickable
// catalog, and these are flags the importer chooses. The custom-AFS forms
// (-fh344, -fH434) still read "Auto" — they go through extraArgs.
var LEGACY_DECODE_LABELS = {
    "-f1": "P25",
    "-fh": "EDACS",
    "-fH": "EDACS",
    "-fe": "EDACS EA",
    "-fE": "EDACS EA",
    "-ft -^": "P25",
    "-mq -^": "P25 LSM",
    "-fs -Y": "DMR Scan",
    "-fi -Y": "NXDN48 Scan",
    "-fn -Y": "NXDN96 Scan",
    "-ft -Y": "P25 Scan",
    "-mq -Y": "P25 LSM Scan"
}

// Where digital voice actually lives, for someone exploring who does not yet know
// a single local frequency. The same US-centric assumption the decode chips make
// ("most statewide and county digital systems"); anyone elsewhere types a
// frequency instead, which is why the catalog is a convenience and not the only
// way to move.
//
// `start` is where a chip drops you: a busy part of the band rather than its
// bottom edge, so the first screen of waterfall usually has something on it.
// `low`/`high` also bound the sweep — it wraps inside the band it began in rather
// than walking off into spectrum nobody asked about.
// `trunked` marks the bands where a bare carrier is far more often a trunked
// control channel than a conventional voice channel: 700 and 800 are where the
// statewide and county P25 systems the decode chips are pitched at live, and
// 851.375 — the wizard's own frequency prefill — is one. VHF and UHF stay out
// because conventional repeater pairs are at least as common there, so neither
// answer would be a safe suggestion. See suggestsTrunking().
var BANDS = [
    { label: "VHF", low: 136.0e6, high: 174.0e6, start: 154.0e6 },
    { label: "UHF", low: 380.0e6, high: 470.0e6, start: 453.0e6 },
    { label: "700", low: 763.0e6, high: 806.0e6, start: 770.0e6, trunked: true },
    { label: "800", low: 806.0e6, high: 869.0e6, start: 855.0e6, trunked: true }
]

// The tuner's usable range. R820T/R828D — the tuner in essentially every RTL
// dongle — covers 24-1766 MHz, and RTL over USB or TCP is the only radio this
// app builds with: both Android presets set DSD_ENABLE_SOAPYSDR=OFF
// (CMakePresets.json:215,242). Not a hard contract even so — the engine is the
// authority and refuses an out-of-range tune with its own message. This only
// stops the rail offering frequencies nothing can reach.
var TUNER_LOW_HZ = 24.0e6
var TUNER_HIGH_HZ = 1766.0e6

// The band containing hz, or null when tuned outside all of them. nextStepHz()
// is the only caller that treats a null result as a fallback, and what it falls
// back to is unbounded stepping — off-band there is no window to wrap a step
// against, so it simply keeps going.
function bandFor(hz) {
    for (var i = 0; i < BANDS.length; i++) {
        if (hz >= BANDS[i].low && hz < BANDS[i].high)
            return BANDS[i]
    }
    return null
}

// The MHz text for a frequency, without a unit: "769.76875", "851.0125".
//
// Five decimals, not four. 12.5 kHz and 6.25 kHz channel plans put real
// frequencies on the fifth decimal — 769.76875 is a control channel someone is
// listening to — and four would render it as 769.7687, a frequency the radio is
// not on. The trailing zero is dropped so the commoner 4-decimal channels do not
// carry a digit that means nothing.
function mhzText(hz) {
    var s = (hz / 1.0e6).toFixed(5)
    return s.charAt(s.length - 1) === "0" ? s.substring(0, s.length - 1) : s
}

// A signed reading to `digits` places, without a negative zero: toFixed keeps
// the sign of a value that rounds to zero ("-0.0", ECMA-262 Number.prototype.
// toFixed), as C's printf does, so an SNR of -0.04 dB would read "-0.0 dB".
// Only a text whose digits are all zero loses its sign; NaN reads "NaN".
// A translated template with its %1, %2, ... filled in one pass. Chained
// .arg() calls scan the text again after each fill, so a value that itself
// holds "%1" (a file, system or talkgroup name) was filled in turn and the
// message came out garbled. A placeholder with no value stays as written.
function fill(template, values) {
    return String(template).replace(/%(\d+)/g, function (match, number) {
        var index = Number(number) - 1
        return index >= 0 && index < values.length ? String(values[index]) : match
    })
}

function fixed(value, digits) {
    var s = Number(value).toFixed(digits)
    return /^-[0.]+$/.test(s) ? s.substring(1) : s
}

// The same number with its unit: "769.76875 MHz".
function fmtMhz(hz) {
    return mhzText(hz) + " MHz"
}

// A frequency as a value to tune or save rather than to read: to the Hz.
// mhzText rounds to 10 Hz, so a carrier found at 851.015625 would be saved, and
// tuned on the next start, as 851.01563. A whole multiple of 10 Hz keeps
// mhzText's spelling, so every value written before reads the same; anything
// finer keeps all six decimals, which the frequency fields accept.
function mhzValueText(hz) {
    var whole = Math.round(hz)
    if (!isFinite(whole) || whole % 10 === 0)
        return mhzText(hz)
    return (whole / 1.0e6).toFixed(6)
}

// The receiver Explore or Signal search starts on: the remembered one, unless
// that is a USB kind that is not plugged in while exactly the other kind is
// (attached is the host's attachedDeviceSource: "usb", "airspy", "both" or
// empty). Remembering an RTL dongle must not fail a start with only an Airspy
// attached, nor the reverse. An rtl_tcp server is never overridden, and with
// both kinds or nothing attached the remembered kind stands. With nothing
// remembered, the one kind attached is the answer.
function effectiveSource(remembered, attached) {
    if (remembered === "rtltcp")
        return remembered
    if ((attached === "usb" || attached === "airspy") && remembered !== attached)
        return attached
    return remembered
}

// Site calculations stay in kilometers; convert only the displayed distance.
function fmtDistanceKm(km, metricUnits) {
    if (typeof km !== "number" || !isFinite(km) || km < 0)
        return ""
    return metricUnits ? qsTr("%1 km").arg(km.toFixed(1))
                       : qsTr("%1 mi").arg((km / 1.609344).toFixed(1))
}

// A distance setting (#786 GPS roaming) in the unit shown, to a tenth with no
// trailing ".0": "25 km", "0.5 mi", and a value picked in the other unit as it
// converts ("62.1 mi"). Empty for no distance.
function fmtDistanceSetting(km, metricUnits) {
    if (typeof km !== "number" || !isFinite(km) || km < 0)
        return ""
    var value = String(Math.round((metricUnits ? km : km / 1.609344) * 10) / 10)
    return metricUnits ? qsTr("%1 km").arg(value) : qsTr("%1 mi").arg(value)
}

// The catalog entry a chip flag names, or null. One lookup for every question
// asked of the catalog, so a flag that has to be matched some other way — the
// importer's composite forms are already the reason LEGACY_DECODE_LABELS exists
// — is taught here once rather than in each accessor.
function findDecodeMode(flag) {
    for (var i = 0; i < DECODE_MODES.length; i++) {
        if (DECODE_MODES[i].flag === flag)
            return DECODE_MODES[i]
    }
    return null
}

// LEGACY_DECODE_LABELS is a plain object, so a bare `[flag] !== undefined` also
// answers for every Object.prototype member: a saved decodeFlag of "constructor",
// "toString" or "__proto__" would hand a Function back to callers that expect a
// label string and render it into a chip. hasOwnProperty is what keeps the lookup
// to the twelve rows actually declared.
function legacyDecodeLabel(flag) {
    if (typeof flag !== "string")
        return null
    if (!Object.prototype.hasOwnProperty.call(LEGACY_DECODE_LABELS, flag))
        return null
    return LEGACY_DECODE_LABELS[flag]
}

function decodeLabel(flag) {
    var mode = findDecodeMode(flag)
    if (mode !== null)
        return mode.short
    var legacy = legacyDecodeLabel(flag)
    if (legacy !== null)
        return legacy
    return "Auto"
}

function decodeHint(flag) {
    var mode = findDecodeMode(flag)
    if (mode !== null)
        return mode.hint
    // A composite the catalog does not offer still gets a line: this row going
    // blank was half of what made an imported system read as "nothing chosen".
    if (legacyDecodeLabel(flag) !== null)
        return "Saved with this system — tap another chip to change it."
    return ""
}

// The chip row to render for `flag`: the catalog, with the entry a composite
// flag refines swapped for the composite itself, or the composite appended when
// the catalog has no entry it refines (EDACS, which is kept out on purpose).
//
// The importer picks flags DECODE_MODES deliberately does not offer — "-mq -^",
// "-fs -Y", the EDACS forms — and the row matches on the whole flag string, so
// they used to select nothing at all. Pointing them at their base chip instead
// would be worse than the blank row: the base carries the SHORT flag, so one
// tap would silently drop the "-^" or the "-Y" the import added. The chip the
// user sees therefore carries the WHOLE flag. Tapping it changes nothing;
// tapping any other replaces it cleanly.
//
// Swapping rather than appending also keeps the row honest: "-mq -^" would
// otherwise sit next to "P25 Simulcast" as a second, near-identical chip.
function decodeChips(flag) {
    if (findDecodeMode(flag) !== null)
        return DECODE_MODES
    var label = legacyDecodeLabel(flag)
    if (label === null)
        return DECODE_MODES

    var out = []
    var placed = false
    for (var i = 0; i < DECODE_MODES.length; i++) {
        var m = DECODE_MODES[i]
        // `m.flag + " "` and not a bare prefix: Auto's empty flag would match
        // everything, and "-f1" must not be read as refining "-f".
        if (!placed && m.flag !== "" && flag.indexOf(m.flag + " ") === 0) {
            out.push({ label: label, short: label, flag: flag,
                       trunked: m.trunked, hint: decodeHint(flag) })
            placed = true
        } else if (!placed && m.label === label) {
            // A legacy ALIAS rather than a refinement: "-f1" carries the same
            // label as the catalog's "-ft" P25 chip but is not "-ft "-prefixed,
            // so appending it would put two chips reading "P25" side by side -
            // and WizardScreen.qml names the delegate after the label, so the two
            // would share an objectName as well. Swap, exactly as a refinement does.
            out.push({ label: label, short: label, flag: flag,
                       trunked: m.trunked, hint: decodeHint(flag) })
            placed = true
        } else {
            out.push(m)
        }
    }
    if (!placed)
        out.push({ label: label, short: label, flag: flag, hint: decodeHint(flag) })
    return out
}

// Whether the wizard should suggest turning call-following on, for a user who
// has not answered "is it trunked?" themselves.
//
// The chip is the stronger signal and answers alone whenever it names a system
// type. The Auto chip names none, so the frequency is all there is to go on —
// and that case is not academic: Auto is the default selection, so a user who
// accepts the wizard's own 851.375 prefill never taps a chip at all. Reading
// that as "not trunked" hands the decoder a control channel with call-following
// off, which locks on and plays nothing, with no error to explain the silence.
//
// @a hz may be NaN (an empty or half-typed field); bandFor() returns null for
// it, so the answer is simply "no suggestion".
//
// Flags outside the catalog (the RadioReference import's composite forms) never
// reach this: the import carries the database's own trunking answer instead.
function suggestsTrunking(flag, hz) {
    var mode = findDecodeMode(flag)
    if (mode === null)
        // Unreachable for the composites: the only two writers that can put one
        // in decodeFlag - applyRadioReference() and openForEdit() - both call
        // answerTrunking() with it, and refreshTrunkingSuggestion() (the sole
        // caller here) returns early once trunkingAnswered is set. Tapping the
        // composite chip decodeChips() splices in cannot reach it either, since
        // that chip only exists while decodeFlag already holds the composite.
        // If either writer ever stops answering, resolve the composite the way
        // decodeChips() does rather than widening findDecodeMode().
        return false
    if (mode.trunked === true)
        return true
    // An explicit system type that does not carry `trunked` has answered for
    // itself — DMR and NXDN trunk too, but conventional use is common enough
    // there that the band must not override the user's own pick.
    if (mode.flag !== "")
        return false
    var band = bandFor(hz)
    return band !== null && band.trunked === true
}

// The one-line mono meta under a saved system's name: "851.375 MHz · P25 trunked"
// on the dongle, "851.375 MHz · RTL-TCP · P25 trunked" on a networked tuner.
function systemMeta(sys, appReceiverSet) {
    var parts = []
    if (sys.sourceType === "usb" || sys.sourceType === "airspy" || sys.sourceType === "rtltcp") {
        if (sys.freqMhz && sys.freqMhz.length > 0)
            parts.push(sys.freqMhz + " MHz")
        // Ahead of the decode label rather than after it. The card's meta elides
        // from the right, and a trailing marker was the first thing cut — which
        // left a networked tuner and a dongle on the same frequency reading
        // identically, the one case the marker exists to tell apart. Cutting the
        // decode tail instead costs the least: it repeats the chip the user
        // picked, while the source does not appear anywhere else on the card.
        // A saved-system card whose title another card shares names its
        // receiver on a line of its own (receiverLabel: "USB", "USB serial",
        // "RTL-TCP host:port", "Airspy serial"), which says RTL-TCP itself.
        // Issue #924: none while an app receiver (@p appReceiverSet) is set,
        // which the card starts on instead of the one it was saved with.
        if (sys.sourceType === "rtltcp" && !sys.receiverLabel && !appReceiverSet)
            parts.push("RTL-TCP")
        var decode = decodeLabel(sys.decodeFlag)
        parts.push(sys.trunking ? decode + " trunked" : decode)
    } else if (sys.sourceType === "udp") {
        parts.push("UDP :" + sys.port)
        parts.push(decodeLabel(sys.decodeFlag))
    } else if (sys.sourceType === "tcp") {
        parts.push("TCP " + sys.host + ":" + sys.port)
        parts.push(decodeLabel(sys.decodeFlag))
    } else {
        var path = sys.filePath || ""
        // The file's name; its whole path, as saved, on a saved-system card
        // whose title another card shares (sharedTitle), where the line wraps
        // (issue #901 r3 S1), so two files of one name in different folders
        // read apart.
        parts.push(sys.sharedTitle ? path : path.substring(path.lastIndexOf('/') + 1))
        parts.push(decodeLabel(sys.decodeFlag))
    }
    return parts.join(" · ")
}

// Issue #901 (D7, B1, B4): where a Listen card (a saved system's, a scan
// list's) puts its actions, across the card. @a s gives the card's width and
// side padding, whether it is compact, and the natural widths of its controls
// (the site button's only counts with hasSites, Play's only with playShown,
// though Play's place is kept while it is hidden). Only these inputs decide,
// never the title's laid-out width, so nothing it returns can feed back.
//
// The default card has More over Play at the right and the site button left
// of Play; the compact card is one row, site button, Play and More on the
// title's line, More at the right edge. In both, the site button is drawn
// only while the title keeps 96 px beside it (`siteDrawn`; a flat minimum,
// so a one-site group keeps its button at normal text on a 320 dp phone, a
// 110 px title, as before); otherwise the card names the count in its supporting line
// and its More menu (and long press) offer Sites. The card's height never
// follows it: 122 px by default and 68 compact at normal text while its
// lines fit (a shared title's wrapping lines grow it).
function listenCardActions(s) {
    var gap = 8
    var labelGap = 12
    var inner = Math.max(0, s.width - 2 * s.padding)
    var minimum = 96
    var siteWidth = Math.min(s.siteWidth, inner)
    var playPart = s.playShown ? s.playWidth + gap : 0
    // Beside the labels with the site button, and without it (the default
    // column keeps Play's width, as Play's place is kept).
    var withSite = s.compact ? siteWidth + gap + playPart + s.moreWidth : playPart + siteWidth
    var without = s.compact ? playPart + s.moreWidth : s.playWidth
    var siteDrawn = s.hasSites && inner - withSite - labelGap >= minimum
    var out = {siteDrawn: siteDrawn, minimum: minimum, siteWidth: siteWidth,
        labelsWidth: Math.max(0, inner - (siteDrawn ? withSite : without) - labelGap)}
    var right = s.width - s.padding
    if (!s.compact) {
        out.playX = right - s.playWidth
        out.moreX = out.playX + (s.playWidth - s.moreWidth) / 2
        out.siteX = (s.playShown ? out.playX - gap : right) - siteWidth
    } else {
        out.moreX = right - s.moreWidth
        out.playX = out.moreX - gap - s.playWidth
        out.siteX = (s.playShown ? out.playX : out.moreX) - gap - siteWidth
    }
    return out
}

// Issue #901: the same card's rows, down it, from listenCardActions()'
// answer @a a and the heights in @a s: its labels column's (`labelsHeight`),
// the title and ONE supporting line's with the gap between them
// (`headLines`; a shared title's wrapping supporting line grows the card
// below, r5 H5),
// and the controls'. Play's height counts while it is hidden, as its place
// does. Gives each control's y, the labels' y, where the actions end
// (`actionsBottom`), the card's height without a refresh hint (`height`) and
// its bottom padding (`bottomPadding`, under a hint too).
//
// Default: More at the top, Play under it, the site button centred on Play,
// and the labels centred 10 px above the middle of that box (122 px at
// normal text). Compact: 12 px of padding, the actions centred on a head as
// tall as the two lines plus that padding, at least Play plus 8 above and
// below; a receiver or place line under the two lines grows the card.
function listenCardRows(a, s) {
    var out = {}
    if (s.compact) {
        var head = Math.max(s.headLines + 24, s.playHeight + 16)
        out.labelsY = (head - s.headLines) / 2
        out.moreY = (head - s.moreHeight) / 2
        out.playY = (head - s.playHeight) / 2
        out.siteY = (head - s.siteHeight) / 2
        out.actionsBottom = Math.max(out.moreY + s.moreHeight, out.playY + s.playHeight,
            a.siteDrawn ? out.siteY + s.siteHeight : 0)
        out.bottomPadding = 12
        out.height = Math.max(out.labelsY + s.labelsHeight + out.bottomPadding, head)
        return out
    }
    out.bottomPadding = s.padding
    out.moreY = 0
    out.playY = s.moreHeight + 6
    out.siteY = out.playY + (s.playHeight - s.siteHeight) / 2
    out.actionsBottom = Math.max(s.moreHeight, out.playY + s.playHeight, a.siteDrawn ? out.siteY + s.siteHeight : 0)
    out.labelsY = Math.max(s.padding, (out.actionsBottom + s.padding - s.labelsHeight) / 2 - 10)
    out.height = Math.max(out.labelsY + s.labelsHeight, out.actionsBottom) + out.bottomPadding
    return out
}

// "Last listened 2 minutes ago" / "Last listened a day ago" / "Not yet listened".
// nowMs is the real clock lastHeard is stamped from (savedSystems.realtimeNowMs()).
// An age, never a calendar day: 24 to 48 hours ago is "a day ago", which a
// listen late the evening before the day before yesterday can be.
function heardText(lastHeardSecs, nowMs) {
    if (!lastHeardSecs || lastHeardSecs <= 0)
        return qsTr("Not yet listened")
    var delta = Math.floor(nowMs / 1000) - lastHeardSecs
    if (delta < 60)
        return qsTr("Last listened just now")
    if (delta < 3600) {
        var minutes = Math.floor(delta / 60)
        return minutes === 1 ? qsTr("Last listened a minute ago") : qsTr("Last listened %1 minutes ago").arg(minutes)
    }
    if (delta < 86400) {
        var hours = Math.floor(delta / 3600)
        return hours === 1 ? qsTr("Last listened an hour ago") : qsTr("Last listened %1 hours ago").arg(hours)
    }
    if (delta < 172800)
        return qsTr("Last listened a day ago")
    return qsTr("Last listened %1 days ago").arg(Math.floor(delta / 86400))
}

// Issue #902: a moment the app saw (Unix ms) as a clock time: "14:32:05" on
// the local day @p day names, "2026-11-20 14:32:05" on any other date (older,
// or later after a clock correction). @p day is savedSystems.localDay
// ({startMs, revision}); reading it keeps a binding current across midnight.
// With no day every time carries its date; with no time (missing, 0 or less,
// not finite) the text is empty.
function clockText(ms, day) {
    if (typeof ms !== "number" || !isFinite(ms) || ms <= 0)
        return ""
    var at = new Date(ms)
    var start = day && typeof day.startMs === "number" && isFinite(day.startMs) ? new Date(day.startMs) : null
    var today = start !== null && at.getFullYear() === start.getFullYear() && at.getMonth() === start.getMonth() && at.getDate() === start.getDate()
    return Qt.formatDateTime(at, today ? "hh:mm:ss" : "yyyy-MM-dd hh:mm:ss")
}

// Compact age for a call row's right edge: "1m", "2h", "3d", and from 1000 days whole
// years ("3y", at most "99y"), so every age fits the slot the Monitor sizes from its widest
// forms (issue #901). A call whose time is not known (0) has no age. nowMs is the decode
// clock the row's when is stamped on (metrics.decodeNowMs), not the viewer's clock.
function shortAge(whenSecs, nowMs) {
    if (!(whenSecs > 0))
        return ""
    var delta = Math.floor(nowMs / 1000) - whenSecs
    if (delta < 60)
        return qsTr("now")
    if (delta < 3600)
        return Math.floor(delta / 60) + "m"
    if (delta < 86400)
        return Math.floor(delta / 3600) + "h"
    var days = Math.floor(delta / 86400)
    if (days < 1000)
        return days + "d"
    return Math.min(99, Math.floor(days / 365)) + "y"
}

// "0:07" — the monitor timer and call durations share this shape.
function fmtDuration(secs) {
    if (secs === undefined || secs === null || secs < 0)
        return ""
    var m = Math.floor(secs / 60)
    var s = secs % 60
    return m + ":" + (s < 10 ? "0" + s : s)
}

// The argv a saved system starts with is built by the C++ SessionArgsBuilder
// (the `sessionArgs` context property): the ':'-delimited rtl specs it
// assembles silently mistune a session when malformed, so they are built and
// validated in host-tested code, not here.

// Uppercased mono meta for the monitor header: "851.375 MHZ · TRUNKED · USB".
function monitorMeta(sys) {
    // A config file's entry: what the file says of it (ConfigEntriesModel).
    if (sys.config === true)
        return String(sys.detail || "").toUpperCase()
    if (sys.sourceType === "file")
        return qsTr("Replay") + " · " + String(sys.filePath || "").split('/').pop()
    var parts = []
    if ((sys.sourceType === "usb" || sys.sourceType === "airspy" || sys.sourceType === "rtltcp") && sys.freqMhz && sys.freqMhz.length > 0)
        parts.push(sys.freqMhz + " MHz")
    if (sys.trunking)
        parts.push(qsTr("trunked"))
    if (sys.sourceType === "usb")
        parts.push("USB")
    else if (sys.sourceType === "airspy")
        parts.push("Airspy")
    else if (sys.sourceType === "rtltcp")
        parts.push("RTL-TCP")
    else if (sys.sourceType === "udp")
        parts.push("UDP")
    else if (sys.sourceType === "tcp")
        parts.push("TCP")
    else
        parts.push(qsTr("file"))
    return parts.join(" · ").toUpperCase()
}

// A call row's target in the lists' meta line, by who the call was to
// (gi: 0 a talkgroup, 1 a radio, a private call, else not known): "TG 100",
// "TO RADIO 42", "TO 42". Empty without a target.
function targetMeta(tg, gi) {
    if (!(tg > 0))
        return ""
    return gi === 0 ? "TG " + tg : gi === 1 ? "TO RADIO " + tg : "TO " + tg
}

// The same in words, for a detail line: "Talkgroup 100", "Sent to radio 42",
// "Sent to 42".
function targetLine(tg, gi) {
    if (!(tg > 0))
        return ""
    return gi === 0 ? qsTr("Talkgroup %1").arg(idText(tg)) : gi === 1 ? qsTr("Sent to radio %1").arg(idText(tg)) : qsTr("Sent to %1").arg(idText(tg))
}

// Keep source labels and numeric IDs together in both call lists.
function sourceText(id, name) {
    if (!name || name === String(id))
        return id > 0 ? String(id) : ""
    return id > 0 ? name + " (" + id + ")" : name
}

// Profile forms describe decoder capabilities; protocol and modulation stay distinct.
// -fp is ProVoice, which no profile protocol describes, so it reads as mixed. dPMR (-fm)
// reads as mixed too, as in session_args.cpp and the legacy migration: an NXDN profile's
// scrambler also serves dPMR.
function decryptionProtocol(flags) {
    var value = flags || ""
    if (value.indexOf("-ft") >= 0 || value.indexOf("-f1") >= 0 || value.indexOf("-f2") >= 0 || value.indexOf("-mq") >= 0) return "p25"
    if (value.indexOf("-fs") >= 0) return "dmr"
    if (value.indexOf("-fi") >= 0 || value.indexOf("-fn") >= 0) return "nxdn"
    if (value.indexOf("-fz") >= 0) return "m17"
    if (value.indexOf("-fd") >= 0) return "dstar"
    if (value.indexOf("-fy") >= 0) return "ysf"
    return "mixed"
}

// A scan row's or target's own squelch (--squelch-db or --squelch), for the channel-map review
// and the target preview. Absent inherits the session's default; 0 is off; a margin is the
// row's own auto squelch, that many dB over the noise floor it learns, or with @a noise its
// noise squelch, opening at that many dB of FM quieting.
function squelchSummary(db, marginDb, noise) {
    if (marginDb !== undefined && marginDb !== null && marginDb > 0)
        return noise === true ? qsTr("Squelch: noise +%1 dB").arg(marginDb)
            : qsTr("Squelch: auto +%1 dB").arg(marginDb)
    if (db === undefined || db === null)
        return qsTr("Squelch: inherit")
    return db === 0 ? qsTr("Squelch: off") : qsTr("Squelch: %1 dB").arg(db)
}

// Issue #899: the squelch the app gives analog sessions, as AppPrefs holds it
// ("off", "auto+N" or "noise+N", N from 3 to 30 with no leading zero).
var SQUELCH_DEFAULT = "noise+10"

// That setting as {mode, margin}: mode 0 Off (margin 0), 1 Auto, 2 Noise. Null
// for any other text.
function parseSquelchSetting(text) {
    if (text === "off")
        return {mode: 0, margin: 0}
    var found = /^(auto|noise)\+([1-9][0-9]?)$/.exec(String(text))
    if (!found)
        return null
    var margin = Number(found[2])
    if (margin < 3 || margin > 30)
        return null
    return {mode: found[1] === "auto" ? 1 : 2, margin: margin}
}

// The setting text for @a mode (0 Off, 1 Auto, 2 Noise) and @a margin.
function squelchSettingText(mode, margin) {
    if (mode === 1)
        return "auto+" + margin
    return mode === 2 ? "noise+" + margin : "off"
}

// The level a squelch stepper asks for next (issue #899), from the reading
// (@a off, else @a db) by @a delta dB, or NaN when it stays: always a whole dB,
// never against the step's direction. Off sits one step below @a floor: a step
// down stops on the floor and the next is off (0), and a step up from off is
// the floor. -5 dB is the last threshold a step up makes (0 is off); a level
// above it, set elsewhere, stays.
function squelchStep(off, db, delta, floor) {
    if (off)
        return delta > 0 ? floor : NaN
    var next = Math.round(db + delta)
    if (next < floor) {
        if (delta > 0)
            next = floor
        else
            next = db > floor + 0.001 ? floor : 0
    } else if (next > -5) {
        if (db >= -5 - 0.001)
            return NaN
        next = -5
    }
    return Math.abs(next - db) < 0.001 ? NaN : next
}

// An analog row's or target's own channel width, for the channel-map review and the target
// preview (issue #526): an am row's --am-bandwidth-hz when @a am, else an nfm row's
// --nfm-bandwidth-hz. Absent inherits the configured width of that kind.
function analogBandwidthSummary(am, hz) {
    if (hz === undefined || hz === null)
        return am ? qsTr("AM bandwidth: inherit") : qsTr("NFM bandwidth: inherit")
    return am ? qsTr("AM bandwidth: %1").arg(widthKhzText(hz)) : qsTr("NFM bandwidth: %1").arg(widthKhzText(hz))
}

// An nfm row's or target's own CTCSS/DCS tone policy (--tone-allow, --tone-block,
// --no-tone-filter), for the channel-map review and the target preview (issue #527): @a mode is
// its dsd_tone_filter_mode (0 off, 1 allow, 2 block) and @a list its displayed list. Absent runs
// the configured policy.
function toneFilterSummary(mode, list) {
    if (mode === undefined || mode === null)
        return qsTr("Tone filter: inherit")
    if (mode === 1)
        return qsTr("Tone filter: allow %1").arg(list)
    if (mode === 2)
        return qsTr("Tone filter: block %1").arg(list)
    return qsTr("Tone filter: off")
}

// Whether a saved system's decode flags run an analog monitor (-fA NFM, -fM AM), whose scan
// entries have no digital modulation, keys or talkgroups (issue #526). Exactly one of those
// flags, as the scan-list generator maps them (scan_list_entry_analog_kind()): any other
// combination is refused there, so it keeps its digital controls here.
function decodeFlagIsAnalog(flags) {
    var flag = String(flags || "").trim().split(/\s+/).join(" ")
    return flag === "-fA" || flag === "-fM"
}

// Issue #580: the first few of the lines a backup leaves out (what its export could
// not carry, and library files the restoring phone could not read), for the export
// result, the restore confirmation and the Home card alike.
function notIncludedText(items) {
    return qsTr("Not included:") + "\n" + firstFew(items || [])
}

// @p lines each on its own, at most five of them and how many more there are.
function firstFew(lines) {
    var text = lines.slice(0, 5).join("\n")
    return lines.length > 5 ? text + "\n" + qsTr("and %1 more").arg(lines.length - 5) : text
}

// Issue #828: the name the app gives each file a backup reads (the five stores,
// the Signal search avoid file and the settings file) and each other file Home's
// store notice card can name (call history's, the Signal search history, the
// remembered talkgroups of issue #903), for messages that name a file that
// couldn't be read. A name not listed is shown as it is.
function storeLabel(fileName) {
    switch (String(fileName || "")) {
    case "call_history.json":
        return qsTr("Call history")
    case "call-history-settings":
        return qsTr("Call history settings")
    case "signal-search-history.v2":
        return qsTr("Signal search history")
    case "saved_systems.json":
        return qsTr("Saved systems")
    case "scan_lists.json":
        return qsTr("Scan lists")
    case "imported_files.json":
        return qsTr("Imported files")
    case "decryption_profiles.json":
        return qsTr("Decryption profiles")
    case "signal-search-ranges.json":
        return qsTr("Signal search ranges")
    case "signal-search-history.v1.avoids.json":
        return qsTr("Signal search permanent avoids")
    case "dsd-neo-app.ini":
        return qsTr("Settings")
    case "heard_talkgroups.json":
        return qsTr("Remembered talkgroups")
    case "dmr-channels":
        return qsTr("A saved system's DMR channels")
    }
    return String(fileName || "")
}

// "A", "A and B", "A, B and C": names run into one sentence.
function andList(names) {
    var list = names || []
    if (list.length < 2)
        return list.length ? String(list[0]) : ""
    return fill(qsTr("%1 and %2"), [list.slice(0, -1).join(", "), list[list.length - 1]])
}

// Issue #580: a waiting restore whose apply has started (backup.restoreCancellable
// false), which only the next start can finish or undo. Settings, the Home card
// and a refused cancel all say it in these words.
function restorePartWayText() {
    return qsTr("This restore is part-way through and can't be cancelled. Close and reopen DSD-neo to finish it.")
}

// The monitor's "Signal & site" summary (issue #718) names the site in one
// token: the "SITE n" part of the site line (P25, NXDN, EDACS) or the DMR
// "Site n" one where it has one, else the protocol and its first identity
// ("DMR · CC 1").
function siteShortForm(line) {
    if (!line)
        return ""
    var parts = String(line).split(" · ")
    for (var i = 0; i < parts.length; ++i) {
        if (parts[i].indexOf("SITE ") === 0 || parts[i].indexOf("Site ") === 0)
            return parts[i]
    }
    return parts.slice(0, 2).join(" · ")
}

// Join summary tokens ({text, color}, color empty for the row's own colour)
// with " · ", as StyledText for the row and as plain text for accessibility.
function summaryMarkup(tokens) {
    var markup = []
    var plain = []
    for (var i = 0; i < tokens.length; ++i) {
        var text = String(tokens[i].text)
        var escaped = text.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
        markup.push(tokens[i].color ? "<font color=\"" + tokens[i].color + "\">" + escaped + "</font>" : escaped)
        plain.push(text)
    }
    return {markup: markup.join(" · "), plain: plain.join(" · ")}
}

// The longest run of whole tokens, joined by sep, that fits avail pixels as the
// FontMetrics fm measures it, ending in more when any were left out. A token is
// never cut, because "SYS" without its value says less than no "SYS": a first
// token that fits only without more is returned alone, and only one wider than
// the whole line is returned with more, for the Text to elide.
function fitTokens(tokens, avail, fm, sep, more) {
    if (!tokens || tokens.length === 0)
        return ""
    var all = tokens.join(sep)
    if (fm.advanceWidth(all) <= avail)
        return all
    var text = tokens[0]
    for (var i = 1; i < tokens.length; i++) {
        var next = text + sep + tokens[i]
        if (fm.advanceWidth(next + more) > avail)
            break
        text = next
    }
    if (fm.advanceWidth(text + more) > avail && fm.advanceWidth(text) <= avail)
        return text
    return text + more
}

// Issue #708: a call recording size, decimal as the phone's own storage screens
// count it (RecordingStore::kBytesPerMb): "820 kB", "4.2 MB", "312 MB", "1.4 GB".
// One decimal below ten of a unit, where a whole number would hide most of it.
function sizeText(bytes) {
    var b = Math.max(0, Number(bytes) || 0)
    var unit = function (value, name) {
        var digits = value < 10 && Math.round(value * 10) % 10 !== 0 ? 1 : 0
        return fixed(value, digits) + " " + name
    }
    if (b < 1e6)
        return Math.max(b > 0 ? 1 : 0, Math.round(b / 1e3)) + " kB"
    if (b < 1e9)
        return unit(b / 1e6, "MB")
    return unit(b / 1e9, "GB")
}

// A file's name as a person reads it, from a picked reference, which is
// URL-encoded ("content://…/primary%3ADownload%2Fmap.csv"): its last segment,
// decoded once (issue #830). Never for a name the host gave, which is decoded
// already. A malformed escape leaves the reference as it came.
function referenceName(reference) {
    var decoded = reference
    try {
        decoded = decodeURIComponent(reference)
    } catch (e) {
        // Not an encoded reference: named as it came.
    }
    return decoded.substring(decoded.lastIndexOf('/') + 1)
}

// #832: what a failed import says, the same on the wizard, Imported files
// and Scan lists. `result` is an importedFiles.importFinished() or a
// replayFiles.replayImportFinished() answer; `context` is "replay" for a
// replay capture (its size is checked against the free space), else a CSV.
// Empty for a success (an "empty" file is the host's own warning) and for a
// cancel, which the user asked for.
function importMessage(result, context) {
    var error = result.error || ""
    if (result.ok || error === "cancelled")
        return ""
    var name = result.name || ""
    if (error === "too_large")
        return context === "replay" ? replaySpaceMessage(result, name) : csvSizeMessage(result, name)
    if (error === "read")
        return name ? qsTr("Could not read %1. Check that it is still available, then try again.").arg(name)
                    : qsTr("Could not read this file. Check that it is still available, then try again.")
    if (error === "local")
        return localCopyMessage(result.noSpace === true, name)
    // Issue #940 (B6): a dsd-neo I/Q capture's data or sidecar, which -i would read as audio.
    if (error === "iq_capture")
        return name ? qsTr("%1 is an I/Q capture, which a File source can’t play. Choose an audio or symbol recording (.wav, .bin).").arg(name)
                    : qsTr("This file is an I/Q capture, which a File source can’t play. Choose an audio or symbol recording (.wav, .bin).")
    if (error === "format")
        return result.detail ? formatDetailMessage(result.detail, name) : formatMessage(result.type, name)
    if (error === "stale")
        return qsTr("The imported file changed while the new copy was being made. Nothing was replaced.")
    if (error === "untold")
        return result.detail
    // The row an update was picked for went while the picker was up (issue #829).
    if (error === "changed")
        return result.detail || qsTr("That file changed while you were picking. Try again.")
    // No picker could ask (issue #829): DocumentPicker's reason.
    if (error === "unavailable")
        return result.detail || qsTr("The file picker could not open. Try again.")
    if (error === "busy")
        return result.detail || qsTr("Stop the decoder before replacing target files.")
    if (error === "save")
        return result.detail || qsTr("Could not save the list of imported files. Try again.")
    if (error === "path")
        return result.detail || qsTr("Cannot replace this imported file.")
    return name ? qsTr("Could not import %1.").arg(name) : qsTr("Could not import this file.")
}

// The import limits are whole MiB (backup::kMaxFileBytes and the bundle's).
function mibText(bytes) {
    return keptWhole(qsTr("%1 MiB").arg(Math.round((Number(bytes) || 0) / (1024 * 1024))))
}

// A figure and its unit kept on one line inside a wrapped message.
function keptWhole(text) {
    return text.replace(/ /g, "\u00a0")
}

// A CSV over its limit: one file over the per-file limit, or a CSV with its
// companions over the larger bundle limit.
function csvSizeMessage(result, name) {
    var limit = Number(result.limitBytes) || 0
    if (limit > 32 * 1024 * 1024)
        return qsTr("These files are too large to import together. A CSV and its companion files can be up to %1 in all.").arg(mibText(limit))
    return name ? fill(qsTr("%1 is too large to import. A CSV file can be up to %2."), [name, mibText(limit || 32 * 1024 * 1024)])
                : qsTr("This file is too large to import. A CSV file can be up to %1.").arg(mibText(limit || 32 * 1024 * 1024))
}

// A replay capture the free space cannot hold. The store keeps some space
// spare (reserveBytes) and counts it in neededBytes, so the numbers shown are
// the file's own size, the free space and that spare part, rounded the way a
// person says it: a file smaller than the free space then still reads as not
// fitting, and says why.
function replaySpaceMessage(result, name) {
    var file = name || qsTr("this file")
    var free = keptWhole(sizeText(result.freeBytes))
    var reserve = Number(result.reserveBytes) || 0
    var spare = keptWhole(qsTr("%1 GB").arg(fixed(reserve / 1e9, 1)))
    var size = Number(result.neededBytes) - reserve
    if (Number(result.neededBytes) > 0 && size >= 0) {
        var sized = keptWhole(sizeText(size))
        return reserve > 0 ? fill(qsTr("There is not enough free space to copy %1 (%2). This device has %3 free, and DSD-neo keeps about %4 spare."), [file, sized, free, spare])
                           : fill(qsTr("There is not enough free space to copy %1 (%2). This device has %3 free."), [file, sized, free])
    }
    return reserve > 0 ? fill(qsTr("There is not enough free space to copy %1. This device has %2 free, and DSD-neo keeps about %3 spare."), [file, free, spare])
                       : fill(qsTr("There is not enough free space to copy %1. This device has %2 free."), [file, free])
}

function localCopyMessage(noSpace, name) {
    var file = name || qsTr("this file")
    return noSpace ? qsTr("Could not save a copy of %1 on this device. Free up some storage, then try again.").arg(file)
                   : qsTr("Could not save a copy of %1 on this device.").arg(file)
}

// A file its kind cannot parse, when the parser gave no reason of its own.
// A refused file's reason, said with what failed: the reason alone (a
// parser's "header must start with …") does not say the file was not taken.
function formatDetailMessage(detail, name) {
    return name ? fill(qsTr("Could not import %1: %2"), [name, detail]) : qsTr("Could not import this file: %1").arg(detail)
}

function formatMessage(type, name) {
    var kinds = {
        chan: qsTr("channel map"),
        group: qsTr("talkgroup list"),
        keysDec: qsTr("decimal key file"),
        keysHex: qsTr("hex key file"),
        p25Bandplan: qsTr("P25 band plan"),
        src: qsTr("radio ID list"),
        dmrTgKeys: qsTr("DMR key mapping file"),
        vertexKeys: qsTr("Vertex keystream file"),
        trunkTargets: qsTr("target CSV")
    }
    var kind = kinds[type] || qsTr("CSV file")
    return name ? fill(qsTr("%1 is not a valid %2."), [name, kind]) : qsTr("This file is not a valid %1.").arg(kind)
}

// The storage limit in its choices' words: 0 is no limit.
function limitText(mb) {
    return mb > 0 ? sizeText(mb * 1e6) : qsTr("No limit")
}

// Issue #1052: how long Signal search keeps a detection: "7 days", or "No limit".
function ageLimitText(days) {
    return days > 0 ? qsTr("%1 days").arg(countText(days)) : qsTr("No limit")
}

// Issue #940: an I/Q capture's size, in the binary units its limit is set in
// (iqLimitText()), so a size and its limit read alike: "820 KiB", "4.2 MiB",
// "312 MiB", "1.4 GiB". One decimal below ten of a unit, as sizeText().
function iqSizeText(bytes) {
    var b = Math.max(0, Number(bytes) || 0)
    var unit = function (value, name) {
        var digits = value < 10 && Math.round(value * 10) % 10 !== 0 ? 1 : 0
        return fixed(value, digits) + " " + name
    }
    if (b < 1048576)
        return Math.max(b > 0 ? 1 : 0, Math.round(b / 1024)) + " KiB"
    if (b < 1073741824)
        return unit(b / 1048576, "MiB")
    return unit(b / 1073741824, "GiB")
}

// Issue #940: an I/Q capture limit, in MiB as the decoder takes it: "512 MiB", "1 GiB".
function iqLimitText(mb) {
    var n = Number(mb) || 0
    return n >= 1024 && n % 1024 === 0 ? qsTr("%1 GiB").arg(n / 1024) : qsTr("%1 MiB").arg(n)
}

// Issue #940: a capture limit given in bytes (the decoder's own, from the
// options snapshot), as iqLimitText() says one of whole MiB.
function iqLimitBytesText(bytes) {
    var b = Math.max(0, Number(bytes) || 0)
    return b > 0 && b % 1048576 === 0 ? iqLimitText(b / 1048576) : iqSizeText(b)
}

// A count with the locale's digit grouping: "1,204".
function countText(n) {
    return Number(n || 0).toLocaleString(Qt.locale(), "f", 0)
}

// Issue #909: the recordings a play skipped, as History's playlist bar and a
// sheet's Play all parts say it.
function skippedText(count) {
    return count === 1 ? qsTr("Skipped 1 recording that couldn't be played")
        : qsTr("Skipped %1 recordings that couldn't be played").arg(countText(count))
}

// "312 MB of 1 GB · 1,204 recordings", or without "of …" under no limit.
function recordingUsageText(usedBytes, limitMb, count) {
    var used = limitMb > 0 ? fill(qsTr("%1 of %2"), [sizeText(usedBytes), limitText(limitMb)]) : sizeText(usedBytes)
    var counted = count === 1 ? qsTr("1 recording") : qsTr("%1 recordings").arg(countText(count))
    return used + " · " + counted
}

// A name made safe inside a file name, by the rule the recording store names
// folders with (recording_sanitize_name()): path separators, the characters
// Windows refuses and control characters become "_", and the ends lose dots and
// spaces.
function fileNameText(name) {
    return String(name || "").replace(/[\u0000-\u001f\u007f\/\\:*?"<>|]/g, "_").replace(/^[\s.]+|[\s.]+$/g, "")
}

// Issue #909: where @p host's History playlist stands on the call row logged
// under @p uid, for its marker (CallRow.playback): 1 playing that call (or
// opening it, or in the pause after it), 2 paused on it (also while it opens
// paused: the player names why it pauses; and halted for another app's audio,
// opening or not, as the bar and the sheet read "Paused for another app's
// audio"), 0 neither (no History playlist open, or it is on another call).
// Bound per row; it reads only readings that change with playbackChanged,
// never the position.
function playlistMark(host, uid) {
    if (!host || host.playbackOrigin !== "history" || host.playbackMode !== 2)
        return 0
    var state = host.playbackState
    // 5: a start asked for and not yet made (issue #909, R49), marked playing.
    if (state < 1 || state > 5 || state === 4 || !host.playbackKey || host.playbackKey !== String(uid))
        return 0
    var pausedOpening = state === 1 && String(host.playbackPausedReason || "").length > 0
    return state === 3 || pausedOpening || host.playbackInterrupted === true ? 2 : 1
}

// A player position in milliseconds as "m:ss", whole seconds played.
function playbackTimeText(ms) {
    return fmtDuration(Math.max(0, Math.floor((Number(ms) || 0) / 1000)))
}

// A recording's length in milliseconds as "m:ss", to the nearest second; a
// length under half a second reads 0:01, so a real recording never reads empty.
function playbackLengthText(ms) {
    var value = Number(ms) || 0
    return fmtDuration(value > 0 ? Math.max(1, Math.round(value / 1000)) : 0)
}

// Issue #756: the analog pause hold, in ms, as Settings shows it: "Off" at 200 or
// less (the carrier's own 200 ms hangover), else seconds spelled out, as the
// Screen delay is, and as exact as the value: "0.5 seconds", "1 second",
// "1.25 seconds". A value Settings does not offer reads as itself. 200 (the
// default) and 10000 (the largest value) are the decoder's
// DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS and DSD_ANALOG_RECORD_MAX_GAP_MAX_MS.
function pauseHoldText(ms) {
    var value = Number(ms) || 0
    if (!pauseHoldOn(value))
        return qsTr("Off")
    return secondsSpelledText(value)
}

// Issue #668: the NFM pre-roll, in ms, as Settings shows it: "Off" at 0 (or
// less), else seconds spelled out as the pause hold is: "0.2 seconds",
// "1 second". 1000 (the largest value) is DSD_ANALOG_RECORD_PREROLL_MAX_MS.
function prerollText(ms) {
    var value = Number(ms) || 0
    return value > 0 ? secondsSpelledText(value) : qsTr("Off")
}

// A positive length in ms as seconds spelled out, as exact as the value.
function secondsSpelledText(ms) {
    return ms === 1000 ? qsTr("1 second") : qsTr("%1 seconds").arg(ms / 1000)
}

// Whether a pause hold of `ms` is on: 200 or less is off, the decoder's rule.
function pauseHoldOn(ms) {
    return (Number(ms) || 0) > 200
}

// Issue #708: the store notices Settings and the Call recordings screen share.
function recordingStorageAwayText() {
    return qsTr("Storage for call recordings isn't available right now. Saved recordings are kept.")
}

function removedByLimitText(count) {
    return count === 1 ? qsTr("The storage limit removed the oldest recording.")
                       : qsTr("The storage limit removed the %1 oldest recordings.").arg(countText(count))
}

// @p computer: the app is a desktop window (Desktop.on), which a script library cannot read for itself.
function deleteFailuresText(count, reason, computer) {
    var text = count === 1 ? qsTr("1 recording couldn't be deleted.")
                           : qsTr("%1 recordings couldn't be deleted.").arg(countText(count))
    return reason ? text + " " + (computer ? qsTr("The computer said: %1") : qsTr("The phone said: %1")).arg(reason) : text
}

// Issue #902: accepted deletes a read again of their storage dropped while
// they waited. Asking again deletes them.
function deletesCancelledText() {
    return qsTr("Some recordings weren't deleted because their storage changed. Delete them again.")
}

// Issue #902: deletes (asked for or by the storage limit) not done because
// the file at the recording's name was not the one recorded. Nothing to
// retry: the file stays as it is.
function deletesSkippedText() {
    return qsTr("Some files weren't deleted because they changed after they were recorded. They were left as they are.")
}

// Issue #782: the words a group of plain Text items shows, for the one
// accessible node that reads them (a reading's label and value, a strip of
// readings). Each visible child's text in order, the parts of a nested row
// joined by a space and the group's children by ", ". A child that names
// itself (a button, with its accessibleName) is read on its own and adds
// nothing here, nor do dots and other items without text. Read from a
// binding, it follows each child's visibility and text.
function shownText(item) {
    return shownParts(item, ", ")
}

function shownParts(item, sep) {
    var parts = []
    var kids = item ? item.children : []
    for (var i = 0; i < kids.length; ++i) {
        var kid = kids[i]
        if (!kid.visible || kid.accessibleName !== undefined)
            continue
        // A part whose state only its colour shows gives the words it stands for.
        if (kid.spokenText !== undefined) {
            if (String(kid.spokenText).length > 0)
                parts.push(String(kid.spokenText))
        } else if (kid.textFormat !== undefined && kid.text !== undefined) {
            if (String(kid.text).length > 0)
                parts.push(String(kid.text))
        } else {
            var inner = shownParts(kid, " ")
            if (inner.length > 0)
                parts.push(inner)
        }
    }
    return parts.join(sep)
}

// Which of a group's parts are shown, without reading their text: a key that
// changes only when a reading appears or disappears (SpeechPacer's step).
function shownKey(item) {
    var key = ""
    var kids = item ? item.children : []
    for (var i = 0; i < kids.length; ++i) {
        var kid = kids[i]
        if (kid.accessibleName !== undefined)
            continue
        key += kid.visible ? "1" : "0"
        if (kid.spokenText === undefined && kid.textFormat === undefined)
            key += "(" + shownKey(kid) + ")"
    }
    return key
}

// Text from the air (an SMS body, an alias) drawn on a one-line label: each
// run of line breaks becomes one space, since a Text lays out every line it is
// given and a second line runs over whatever sits beside or under the label.
// Display only; the details and the export keep the text as received.
function oneLine(text) {
    return String(text).replace(/[\r\n\v\f\u0085\u2028\u2029]+/g, " ")
}

// What a gain left at App default runs (B3): the app's own tuner gain, where 0
// is the tuner's automatic gain. The system editor and the scan list editor
// both show it under App default.
function gainDefaultNote(gainDb) {
    return qsTr("App default · %1").arg(gainDb === 0 ? qsTr("Automatic") : qsTr("%1 dB").arg(gainDb));
}

// What a form says of a save that did not go through: the sentence of @p said, the lastSave() of the model it asked, or
// @p otherwise where the model knows no more, as on the window's own lists.
function saveText(said, otherwise) {
    return said && said.text ? said.text : otherwise;
}

// Why a system is not removed yet, for the question that is asked again: the library's sentence of @p said, lastSave(), and
// below it the scan lists that it only counts.
function neededText(said) {
    var names = said.users.map(function (list) { return list.name; });
    return names.length > 1 ? said.text + "\n" + firstFew(names) : said.text;
}

// What was picked in a form, for importedFiles.arePicked(): @p picked, {path, mark} by field, with @p file for @p
// field. Null, or one without a path, is none.
function withPick(picked, field, file) {
    var out = Object.assign({}, picked);
    delete out[field];
    if (file && file.path)
        out[field] = {
            path: file.path,
            mark: file.mark || ""
        };
    return out;
}
