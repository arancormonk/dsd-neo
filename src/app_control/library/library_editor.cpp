// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The form of a saved system, and of what is set for all, for the terminal, which is C. What a change comes to is decided
   in library.cpp. */

#include <dsd-neo/app_control/library_editor.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_systems.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../session/option_walk.h"
#include "../session/start_parts.h"
#include "../session/text_rules.h"
#include "library_references.h"
#include "library_systems_list.h"
#include "library_wait.h"
#include "stored_json.h"

using dsd_library::Fields;
using dsd_library::Library;
using dsd_library::PickedFile;
using dsd_library::Row;
using dsd_library::Saved;
using dsd_library::Status;
using dsd_library::Store;
using dsd_library::StoredRows;
using dsd_library::StoredSettings;
using dsd_library::StoredSystem;
using dsd_library::text_json;
using dsd_session::c_text;
using dsd_session::from_c_text;
using dsd_session::MessageId;
using dsd_session::Text;

namespace {

/* What the form says now: the record as it would be stored, read. */
struct Now {
    StoredSystem system;
    StoredSettings settings; /* those of the form, or those that are set for all */
};

/* One thing to choose, and what it writes. */
struct Choice {
    std::string text;
    Fields edit;
    bool current = false;
    /* Stored, and nothing that can be chosen here. */
    bool is_kept = false;
    /* What the form was opened with: the stored value itself comes back. */
    bool is_opened = false;
};

using Choices = std::vector<Choice>;
using Shown = bool (*)(const Now& now);
using Reads = Text (*)(const Now& now);
/* Writes what was typed into @p edit, or says why it is refused. */
using Writes = std::string (*)(const Text& typed, const Now& now, Fields* edit);
using Lists = Choices (*)(const Now& now);

struct Field {
    const char* label;
    dsd_app_field_edit edit;
    const char16_t* key;
    Shown shown;
    Reads reads;
    /* What the form says of a text that is not shown as it is; null for one that is, or for a choice. */
    std::string (*says)(const Text& text);
    const char* ask;
    Writes writes;
    Lists lists;
    const char* file_kind;
};

constexpr const char* kHere = "in the desktop window";
constexpr const char* kForAll = "as set for all systems";
constexpr const char* kBiasTee = "Bias tee: power on the antenna input, for an amplifier there";
constexpr const char16_t* kReceiverForAll = u"receiver/choice";
constexpr const char16_t* kBiasTeeForAll = u"tuner/biasTee"; /* of an RTL-SDR: an Airspy has its own in the choice */

/* ---- Receivers ---- */

struct Receiver {
    const char16_t* source;
    const char* name;
};

constexpr Receiver kReceivers[] = {{u"usb", "RTL-SDR (USB)"}, {u"rtltcp", "RTL-TCP server"}, {u"airspy", "Airspy"},
                                   {u"tcp", "TCP audio"},     {u"udp", "UDP audio"},         {u"file", "Recording"}};

bool
is_receiver(const Text& source) {
    return std::any_of(std::begin(kReceivers), std::end(kReceivers),
                       [&source](const Receiver& one) { return source == one.source; });
}

std::string
receiver_name(const Text& source) {
    const auto* const known = std::find_if(std::begin(kReceivers), std::end(kReceivers),
                                           [&source](const Receiver& one) { return source == one.source; });
    return known != std::end(kReceivers) ? known->name : "not known";
}

/* What the window fills in for a receiver of its own (defaultHostFor(), defaultPortFor() in WizardScreen.qml). */
Text
usual_host(const Text& source) {
    return source == u"tcp" ? u"127.0.0.1" : u"192.168.1.10";
}

int
usual_port(const Text& source) {
    return source == u"tcp" || source == u"udp" ? 7355 : 1234;
}

/* Whether @p source can have what @p flag decodes (decodeFlagRunsHere() in WizardScreen.qml): AM takes a radio, and TETRA
   a radio or a capture of symbols. */
bool
runs_on(const Text& flag, const Text& source, const Text& file_path) {
    if (dsd_session::is_radio(source) || (flag != u"-fM" && flag != u"-fT")) {
        return true;
    }
    const std::size_t dot = file_path.rfind(u'.');
    const Text kind = dot == Text::npos ? Text() : file_path.substr(dot, 4);
    return flag == u"-fT" && source == u"file" && (kind == u".bin" || kind == u".raw" || kind == u".sym");
}

/* The receiver that is set for all systems, as the settings store it. */
Fields
receiver_edit(const dsd_session::AppReceiver& receiver) {
    Fields airspy;
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        const dsd_session::OptionalText& setting = receiver.airspy.settings[i];
        if (setting.present) {
            airspy[from_c_text(dsd_session::kAirspyKeys[i])] = text_json(setting.text);
        }
    }
    Fields choice;
    choice[u"kind"] = text_json(receiver.kind);
    choice[u"rtlSerial"] = text_json(receiver.rtl_serial);
    if (!receiver.host.empty()) { /* an empty one would damage the choice, whatever its kind */
        choice[u"host"] = text_json(receiver.host);
    }
    choice[u"port"] = dsd_library::whole_json(receiver.port);
    choice[u"airspy"] = dsd_library::object_json(airspy);
    const dsd_library::Json json = dsd_library::object_json(choice);
    Fields edit;
    edit[kReceiverForAll] = text_json(from_c_text(std::string(json.begin(), json.end())));
    return edit;
}

/* ---- When a field is shown ---- */

bool
always(const Now& /*now*/) {
    return true;
}

bool
on_radio(const Now& now) {
    return dsd_session::is_radio(now.system.source);
}

bool
on_rtl(const Now& now) {
    return now.system.source == u"usb" || now.system.source == u"rtltcp";
}

/* A receiver that is set for all systems takes the gain of each (gainShown in WizardScreen.qml). */
bool
on_gain(const Now& now) {
    const dsd_session::AppReceiver& set = now.settings.receiver;
    return on_rtl(now)
           || (dsd_session::app_receiver_applies(now.system.source, set) && !set.damaged
               && (set.kind == u"usb" || set.kind == u"rtltcp"));
}

bool
on_usb(const Now& now) {
    return now.system.source == u"usb";
}

bool
on_server(const Now& now) {
    return now.system.source == u"rtltcp" || now.system.source == u"tcp";
}

bool
on_port(const Now& now) {
    return on_server(now) || now.system.source == u"udp";
}

bool
all_on_usb(const Now& now) {
    return now.settings.receiver.kind == u"usb";
}

bool
all_on_server(const Now& now) {
    return now.settings.receiver.kind == u"rtltcp";
}

bool
all_on_airspy(const Now& now) {
    return now.settings.receiver.kind == u"airspy";
}

/* Whether a start can use the bias tee of an RTL-SDR that is set for all systems. */
bool
all_on_rtl(const Now& now) {
    return !all_on_airspy(now);
}

/* ---- What a text says, and what it may ---- */

template <Text StoredSystem::* Member>
Text
reads_text(const Now& now) {
    return now.system.*Member;
}

Text
read_port(const Now& now) {
    return now.system.port > 0 ? dsd_session::number(now.system.port) : Text();
}

Text
read_gain(const Now& now) {
    return now.system.gain_db >= 0 ? dsd_session::number(now.system.gain_db) : Text();
}

Text
read_all_serial(const Now& now) {
    return now.settings.receiver.rtl_serial;
}

Text
read_all_host(const Now& now) {
    return now.settings.receiver.host;
}

Text
read_all_port(const Now& now) {
    return dsd_session::number(now.settings.receiver.port);
}

std::string
say_serial(const Text& text) {
    return text.empty() ? "the first one" : c_text(text);
}

std::string
say_missing(const Text& text) {
    return text.empty() ? "missing" : c_text(text);
}

std::string
say_frequency(const Text& text) {
    return text.empty() ? "missing" : c_text(text) + " MHz";
}

std::string
say_gain(const Text& text) {
    return text.empty() ? kForAll : text == u"0" ? "automatic" : c_text(text) + " dB";
}

std::string
say_ppm(const Text& text) {
    return text.empty() ? kForAll : c_text(text) + " ppm";
}

std::string
say_hang(const Text& text) {
    return text.empty() ? kForAll : c_text(text) + " s";
}

std::string
say_file(const Text& text) {
    return text.empty() ? "none" : dsd_library::file_name_of(text);
}

/* Whether the decoder knows the option @p name. Any other can be one with a key right behind it. */
bool
is_known_option(const Text& name) {
    return name.compare(0, 2, u"--") != 0 || dsd_cli_long_option_arity(c_text(name).c_str()) != DSD_CLI_LONG_UNKNOWN;
}

/* The options by their names, as a start reads them: a value can be a key. */
std::string
say_options(const Text& text) {
    const std::vector<Text> given = dsd_session::typed_words(text);
    const std::vector<Text> names = dsd_session::read_options(given).names;
    std::string out;
    bool hides = given.size() != names.size();
    bool others = false;
    for (const Text& name : names) {
        const Text bare = name.substr(0, name.find(u'='));
        hides = hides || bare.size() != name.size();
        if (is_known_option(bare)) {
            out += (out.empty() ? "" : ", ") + c_text(bare);
        } else {
            others = true;
        }
    }
    if (given.empty()) {
        return "none";
    }
    if (others || out.empty()) {
        out += out.empty() ? "others" : ", others";
    }
    return out + (hides ? " (values hidden)" : "");
}

bool
whole_within(const Text& typed, int least, int most, int* out) {
    return typed == dsd_session::trim(typed) && dsd_session::parse_int(typed, out) && *out >= least && *out <= most;
}

std::string
sentence(MessageId id) {
    return id == MessageId::None ? std::string()
                                 : c_text(dsd_session::message_text(dsd_session::message_source(id), {}));
}

std::string
write_name(const Text& typed, const Now& /*now*/, Fields* edit) {
    const Text name = dsd_session::trim(typed);
    (*edit)[u"name"] = text_json(name);
    return name.empty() ? "A system needs a name." : "";
}

std::string
serial_refusal(const Text& typed) {
    return sentence(typed.empty() || dsd_session::rtl_serial_valid(typed) ? MessageId::None : MessageId::RtlSerial);
}

std::string
write_serial(const Text& typed, const Now& /*now*/, Fields* edit) {
    (*edit)[u"rtlSerial"] = text_json(typed);
    return serial_refusal(typed);
}

std::string
write_host(const Text& typed, const Now& /*now*/, Fields* edit) {
    (*edit)[u"host"] = text_json(typed);
    return sentence(dsd_session::endpoint_error(typed, {true, 1}));
}

std::string
port_refusal(const Text& typed, int* port) {
    const bool is_plain = typed.find_first_not_of(u"0123456789") == Text::npos; /* no sign, as in the window */
    return sentence(is_plain && whole_within(typed, 1, 65535, port) ? MessageId::None : MessageId::EndpointPort);
}

std::string
write_port(const Text& typed, const Now& /*now*/, Fields* edit) {
    int port = 0;
    const std::string refusal = port_refusal(typed, &port);
    (*edit)[u"port"] = dsd_library::whole_json(port);
    return refusal;
}

std::string
write_frequency(const Text& typed, const Now& /*now*/, Fields* edit) {
    (*edit)[u"freqMhz"] = text_json(typed);
    return sentence(dsd_session::freq_hz(typed) != 0U ? MessageId::None : MessageId::Frequency);
}

std::string
write_gain(const Text& typed, const Now& /*now*/, Fields* edit) {
    int gain = -1;
    const bool valid = typed.empty() || whole_within(typed, 0, 49, &gain);
    (*edit)[u"gainDb"] = dsd_library::whole_json(gain);
    return valid ? "" : "Enter a gain from 1 to 49 dB, or 0 for automatic.";
}

std::string
write_ppm(const Text& typed, const Now& /*now*/, Fields* edit) {
    int ppm = 0;
    (*edit)[u"ppm"] = text_json(typed);
    return typed.empty() || whole_within(typed, -200, 200, &ppm) ? "" : "Enter a correction from -200 to 200 ppm.";
}

/* One or two digits, and one behind the point (hangtimeValid() in WizardScreen.qml). */
std::string
write_hang(const Text& typed, const Now& /*now*/, Fields* edit) {
    const std::size_t whole = std::min(typed.find_first_not_of(u"0123456789"), typed.size());
    const bool has_tenth =
        typed.size() == whole + 2U && typed[whole] == u'.' && typed.back() >= u'0' && typed.back() <= u'9';
    double seconds = 0.0;
    const bool valid = typed.empty()
                       || ((whole == 1U || whole == 2U) && (whole == typed.size() || has_tenth)
                           && dsd_session::parse_real(typed, &seconds) && seconds <= 30.0);
    (*edit)[u"hangtime"] = text_json(typed);
    return valid ? "" : "Enter a hang time from 0 to 30 seconds, with one decimal at most.";
}

std::string
write_options(const Text& typed, const Now& /*now*/, Fields* edit) {
    (*edit)[u"extraArgs"] = text_json(dsd_session::trim(typed));
    return std::string();
}

std::string
write_all_serial(const Text& typed, const Now& now, Fields* edit) {
    dsd_session::AppReceiver receiver = now.settings.receiver;
    receiver.rtl_serial = typed;
    *edit = receiver_edit(receiver);
    return serial_refusal(typed);
}

std::string
write_all_host(const Text& typed, const Now& now, Fields* edit) {
    dsd_session::AppReceiver receiver = now.settings.receiver;
    receiver.host = typed;
    *edit = receiver_edit(receiver);
    return sentence(dsd_session::endpoint_error(typed, {true, 1}));
}

std::string
write_all_port(const Text& typed, const Now& now, Fields* edit) {
    dsd_session::AppReceiver receiver = now.settings.receiver;
    const std::string refusal = port_refusal(typed, &receiver.port);
    *edit = receiver_edit(receiver);
    return refusal;
}

/* ---- Choices ---- */

Fields
one(const char16_t* key, const dsd_library::Json& value) {
    Fields edit;
    edit[key] = value;
    return edit;
}

/* What is stored and none of the choices stays until another one is made. */
void
keep_current(Choices* choices, const std::string& text) {
    if (std::none_of(choices->begin(), choices->end(), [](const Choice& each) { return each.current; })) {
        choices->insert(choices->begin(), {text, Fields(), true, true});
    }
}

Choices
yes_or_no(const char16_t* key, bool now) {
    return {{"Off", one(key, dsd_library::flag_json(false)), !now},
            {"On", one(key, dsd_library::flag_json(true)), now}};
}

/* Another receiver, and what the window changes with it: an address that is still the usual one of the receiver before,
   and a mode that the new one cannot have (applySourceDefaults(), dropRadioOnlyDecodeFlag() in WizardScreen.qml). */
Fields
source_edit(const Now& now, const Text& source) {
    const StoredSystem& system = now.system;
    Fields edit = one(u"sourceType", text_json(source));
    if (system.host == usual_host(system.source)) {
        edit[u"host"] = text_json(usual_host(source));
    }
    if (system.port == usual_port(system.source)) {
        edit[u"port"] = dsd_library::whole_json(usual_port(source));
    }
    if (!runs_on(system.decode_flag, source, system.file_path)) {
        edit[u"decodeFlag"] = text_json(Text());
    }
    return edit;
}

/* A recording is picked in the window, which copies it. */
Choices
source_choices(const Now& now) {
    Choices out;
    for (const Receiver& each : kReceivers) {
        const Text source = each.source;
        if (source != u"file") {
            out.push_back({each.name, source_edit(now, source), now.system.source == source});
        }
    }
    keep_current(&out, receiver_name(now.system.source));
    return out;
}

/* Whether @p receiver lacks nothing but its host, which is the next thing to type. */
bool
wants_host(const dsd_session::AppReceiver& receiver) {
    return receiver.kind == u"rtltcp" && receiver.host.empty();
}

Choices
all_source_choices(const Now& now) {
    const dsd_session::AppReceiver& set = now.settings.receiver;
    Choices out;
    const auto add = [&](const char* text, const char16_t* kind) {
        dsd_session::AppReceiver receiver = set;
        receiver.kind = kind;
        out.push_back({text, receiver_edit(receiver), (!set.damaged || wants_host(set)) && set.kind == kind});
    };
    add("As saved in each system", u"");
    for (const Receiver& each : kReceivers) {
        if (dsd_session::is_radio(each.source)) {
            add(each.name, each.source);
        }
    }
    keep_current(&out, "Cannot be used");
    return out;
}

Choices
mode_choices(const Now& now) {
    const Text flag = dsd_session::trim(now.system.decode_flag);
    Choices out;
    std::string kept = "custom";
    for (const dsd_library::ModeName& each : dsd_library::mode_names()) {
        if (runs_on(each.flag, now.system.source, now.system.file_path)) {
            out.push_back({each.label, one(u"decodeFlag", text_json(each.flag)), flag == each.flag});
        } else if (flag == each.flag) {
            kept = each.label;
        }
    }
    keep_current(&out, kept);
    return out;
}

Choices
follow_choices(const Now& now) {
    return yes_or_no(u"trunking", now.system.trunking);
}

Choices
bias_choices(const Now& now) {
    return yes_or_no(kBiasTeeForAll, now.settings.bias_tee);
}

Choices
record_choices(const Now& now) {
    return yes_or_no(u"recording/recordCalls", now.settings.record_calls);
}

/* A stored yes or no is an older store's, and reads as one of these. */
Choices
own_bias_choices(const Now& now) {
    const auto bias = [&now](const char* text, int mode) {
        return Choice{text, one(u"biasTee", dsd_library::whole_json(mode)), now.system.bias_tee == mode, false};
    };
    return {bias(kForAll, -1), bias("On", 1), bias("Off", 0)};
}

Choices
memory_choices(const Now& now) {
    const auto keeps = [&now](const char* text, bool yes) {
        return Choice{text, one(u"rememberTalkgroups", dsd_library::flag_json(yes)),
                      now.system.remember_talkgroups == yes, false};
    };
    return {keeps("Remembered", true), keeps("Not remembered", false)};
}

Choices
bandwidth_choices(const Now& now) {
    Choices out = {{kForAll, one(u"bandwidthKhz", dsd_library::whole_json(-1)), now.system.bandwidth_khz <= 0}};
    for (const int khz : {4, 6, 8, 12, 16, 24, 48, 72}) {
        out.push_back({std::to_string(khz) + " kHz", one(u"bandwidthKhz", dsd_library::whole_json(khz)),
                       now.system.bandwidth_khz == khz});
    }
    keep_current(&out, std::to_string(now.system.bandwidth_khz) + " kHz");
    return out;
}

/* ---- Keys ---- */

constexpr const char16_t* kOwnKeys[] = {u"encKeyType", u"encKeyValue", u"keyCsvPath", u"encForceKey"};

/* What a choice of a profile, or of none with an empty @p uid, writes: no key of the system's own stays. */
Fields
without_own_key(const Text& uid) {
    Fields edit = one(u"decryptionProfileUid", text_json(uid));
    for (const char16_t* const key : kOwnKeys) {
        edit[key] = text_json(Text());
    }
    edit[u"encForceKey"] = dsd_library::whole_json(0);
    return edit;
}

/* What @p system has of its own, as the form calls it; "" for nothing. */
std::string
own_key(const StoredSystem& system) {
    if (!system.key_csv.empty()) {
        return "The key file that it has";
    }
    if (!system.key_type.empty()) {
        return "The key that it has";
    }
    return !system.key_value.empty() || system.force_key != 0 ? "Settings of a key that is not there" : "";
}

/* "None", the profiles that fit the mode, and what the system has of its own. */
Choices
key_choices(const Now& now, const std::vector<Row>& profiles, const Row& opened) {
    const StoredSystem& system = now.system;
    const std::string has = own_key(system);
    Choices out = {{"None", without_own_key(Text()), system.profile_uid.empty() && has.empty()}};
    for (const Row& profile : profiles) {
        dsd_session::SystemInput input = dsd_library::system_input(system);
        const auto refusal =
            dsd_library::use_profile(profiles, profile.uid, &input, nullptr, [](const Text&) { return true; });
        if (refusal == dsd_library::ProfileRefusal::None && dsd_session::profile_compatible(input)) {
            const std::string label = c_text(dsd_library::text_of(dsd_library::value_in(profile.fields, u"label")));
            out.push_back({"Profile " + (label.empty() ? "(no name)" : label), without_own_key(profile.uid),
                           system.profile_uid == profile.uid});
        }
    }
    const std::string had = own_key(dsd_library::read_system(opened.fields));
    if (!had.empty()) {
        Fields own = one(u"decryptionProfileUid", text_json(Text()));
        for (const char16_t* const key : kOwnKeys) {
            const auto stored = opened.fields.find(key);
            if (stored != opened.fields.end()) {
                own[key] = stored->second;
            }
        }
        out.push_back({had, own, system.profile_uid.empty() && !has.empty()});
    }
    keep_current(&out, "A profile that does not fit");
    return out;
}

/* ---- The fields ---- */

constexpr Field kSystemFields[] = {
    {"Name", DSD_APP_FIELD_TEXT, u"name", always, reads_text<&StoredSystem::name>, say_missing, "Name", write_name,
     nullptr, nullptr},
    {"Receiver", DSD_APP_FIELD_CHOICE, u"sourceType", always, nullptr, nullptr, "Receiver of this system", nullptr,
     source_choices, nullptr},
    {"Serial", DSD_APP_FIELD_TEXT, u"rtlSerial", on_usb, reads_text<&StoredSystem::rtl_serial>, say_serial,
     "Serial of the RTL-SDR, empty for the first one", write_serial, nullptr, nullptr},
    {"Host", DSD_APP_FIELD_TEXT, u"host", on_server, reads_text<&StoredSystem::host>, say_missing,
     "Host name or IPv4 address", write_host, nullptr, nullptr},
    {"Port", DSD_APP_FIELD_TEXT, u"port", on_port, read_port, say_missing, "Port", write_port, nullptr, nullptr},
    {"Frequency", DSD_APP_FIELD_TEXT, u"freqMhz", on_radio, reads_text<&StoredSystem::freq_mhz>, say_frequency,
     "Frequency in MHz", write_frequency, nullptr, nullptr},
    {"Mode", DSD_APP_FIELD_CHOICE, u"decodeFlag", always, nullptr, nullptr, "What to decode", nullptr, mode_choices,
     nullptr},
    {"Follow calls", DSD_APP_FIELD_CHOICE, u"trunking", always, nullptr, nullptr,
     "Follow the calls of a trunked system", nullptr, follow_choices, nullptr},
    {"Gain", DSD_APP_FIELD_TEXT, u"gainDb", on_gain, read_gain, say_gain,
     "Gain in dB: 0 for automatic, empty for the one set for all systems", write_gain, nullptr, nullptr},
    {"PPM correction", DSD_APP_FIELD_TEXT, u"ppm", on_rtl, reads_text<&StoredSystem::ppm>, say_ppm,
     "Correction in ppm: empty for the one set for all systems", write_ppm, nullptr, nullptr},
    {"Bandwidth", DSD_APP_FIELD_CHOICE, u"bandwidthKhz", on_radio, nullptr, nullptr, "DSP bandwidth", nullptr,
     bandwidth_choices, nullptr},
    {"Bias tee", DSD_APP_FIELD_CHOICE, u"biasTee", on_rtl, nullptr, nullptr, kBiasTee, nullptr, own_bias_choices,
     nullptr},
    {"Hang time", DSD_APP_FIELD_TEXT, u"hangtime", always, reads_text<&StoredSystem::hangtime>, say_hang,
     "Hang time in seconds: empty for the one set for all systems", write_hang, nullptr, nullptr},
    {"Channel map", DSD_APP_FIELD_FILE, u"chanCsvPath", always, reads_text<&StoredSystem::channel_csv>, say_file,
     "Channel map", nullptr, nullptr, "chan"},
    {"Talkgroup list", DSD_APP_FIELD_FILE, u"groupCsvPath", always, reads_text<&StoredSystem::group_csv>, say_file,
     "Talkgroup list", nullptr, nullptr, "group"},
    {"Heard groups", DSD_APP_FIELD_CHOICE, u"rememberTalkgroups", always, nullptr, nullptr,
     "Talkgroups heard on this system, for its Talkgroups screen in the window", nullptr, memory_choices, nullptr},
    {"Band plan", DSD_APP_FIELD_FILE, u"p25BandplanCsvPath", always, reads_text<&StoredSystem::bandplan_csv>, say_file,
     "P25 band plan", nullptr, nullptr, "iden"},
    {"Radio IDs", DSD_APP_FIELD_FILE, u"srcCsvPath", always, reads_text<&StoredSystem::source_csv>, say_file,
     "Radio IDs", nullptr, nullptr, "src"},
    {"Decryption", DSD_APP_FIELD_CHOICE, u"decryptionProfileUid", always, nullptr, nullptr,
     "Decryption: \"None\" also takes away the key or key file that the system has", nullptr, nullptr, nullptr},
    {"Extra options", DSD_APP_FIELD_TEXT, u"extraArgs", always, reads_text<&StoredSystem::extra_args>, say_options,
     "All extra options, in place of those that it has: empty for none", write_options, nullptr, nullptr},
};

constexpr Field kSharedFields[] = {
    {"Receiver", DSD_APP_FIELD_CHOICE, kReceiverForAll, always, nullptr, nullptr, "Receiver that every start uses",
     nullptr, all_source_choices, nullptr},
    {"Serial", DSD_APP_FIELD_TEXT, kReceiverForAll, all_on_usb, read_all_serial, say_serial,
     "Serial of the RTL-SDR, empty for the first one", write_all_serial, nullptr, nullptr},
    {"Host", DSD_APP_FIELD_TEXT, kReceiverForAll, all_on_server, read_all_host, say_missing,
     "Host name or IPv4 address", write_all_host, nullptr, nullptr},
    {"Port", DSD_APP_FIELD_TEXT, kReceiverForAll, all_on_server, read_all_port, say_missing, "Port", write_all_port,
     nullptr, nullptr},
    {"RTL bias tee", DSD_APP_FIELD_CHOICE, kBiasTeeForAll, all_on_rtl, nullptr, nullptr,
     "Bias tee of an RTL-SDR: power on the antenna input, for an amplifier there", nullptr, bias_choices, nullptr},
    {"Bias tee", DSD_APP_FIELD_LOCKED, kReceiverForAll, all_on_airspy, nullptr, nullptr,
     "The antenna power of an Airspy is set in the desktop window.", nullptr, nullptr, nullptr},
    {"Record calls", DSD_APP_FIELD_CHOICE, u"recording/recordCalls", always, nullptr, nullptr,
     "Record the calls of every start", nullptr, record_choices, nullptr},
};

/* ---- The form ---- */

/* A field of the form, with its texts. */
struct Line {
    const Field* field = nullptr;
    std::string value;
    std::string text;
    dsd_app_editor_field shown = {};
};

/* Whether a prompt shows @p text whole, and types any of it. */
bool
fits_prompt(const Text& text) {
    return text.size() < DSD_APP_FIELD_TEXT_MAX
           && std::all_of(text.begin(), text.end(), [](char16_t unit) { return unit >= u' ' && unit <= u'~'; });
}

} // namespace

struct dsd_app_editor {
    Library library{dsd_library::terminal_wait_ms()};
    Store store = Store::Systems;
    Row opened;
    /* What the form says otherwise than the opened record, without what follows from that. */
    Fields edit;
    /* What was typed of a receiver and is not saved now: a serial, while the receiver is one that has none, and what the
       receiver for all systems would be as another kind. */
    Fields aside;
    std::vector<PickedFile> files;
    /* The files that the opened record names, and those of the present one, as they were then. */
    std::vector<PickedFile> opened_files;
    std::vector<PickedFile> present_files;
    std::vector<Row> profiles;
    /* What is set for all systems; the defaults when nobody can tell. */
    StoredSettings settings;
    /* What a save said of which nobody can tell whether it is stored, and the record as it would be then. */
    Fields in_doubt;
    Fields tried;
    /* What is stored now, after a clash. */
    Row present;
    Now now;
    std::vector<Line> lines;
    /* Those that were asked for last, and the fields that they decide on. */
    Choices choices;
    std::vector<Text> chosen_keys;
    std::string said;
};

namespace {

/* What is stored once @p edit of @p base is saved, but for what ends with it. */
Fields
edited(Store store, const Fields& base, const Fields& edit) {
    Fields next = base;
    for (const auto& field : edit) {
        next[field.first] = field.second;
    }
    dsd_library::settle(store, base, edit, &next);
    return next;
}

constexpr const char16_t* kReceiverKeys[] = {u"sourceType", u"rtlSerial", u"host", u"port", u"airspy"};

/* What switches the antenna power on that the form shows. */
const char16_t*
power_key(Store store) {
    return store == Store::Systems ? u"biasTee" : kBiasTeeForAll;
}

bool
is_receiver_key(Store store, const Text& key) {
    return store == Store::Systems
               ? std::find(std::begin(kReceiverKeys), std::end(kReceiverKeys), key) != std::end(kReceiverKeys)
               : key == kReceiverForAll;
}

/* Whether @p key is part of the receiver or of its power, which are one choice. */
bool
is_powered(Store store, const Text& key) {
    return is_receiver_key(store, key) || key == power_key(store);
}

bool
says_powered(Store store, const Fields& edit) {
    return std::any_of(edit.begin(), edit.end(),
                       [store](const Fields::value_type& field) { return is_powered(store, field.first); });
}

/* The same of one system: @p edit, and with a part of its receiver or its bias tee all of both that the form shows. */
Fields
whole_receiver_edit(const Fields& opened, const Fields& edit) {
    Fields draft = edit;
    if (!says_powered(Store::Systems, edit)) {
        return draft;
    }
    Now now;
    now.system = dsd_library::read_system(edited(Store::Systems, opened, edit));
    if (!on_rtl(now)) {
        draft.erase(power_key(Store::Systems)); /* not shown, so not agreed to */
        return draft;
    }
    const auto as_opened = [&](const char16_t* key) {
        const auto stored = opened.find(key);
        if (stored != opened.end()) {
            draft.insert(*stored);
        }
    };
    as_opened(u"sourceType");
    as_opened(u"biasTee");
    draft.insert({u"sourceType", text_json(now.system.source)});
    draft.insert({u"biasTee", dsd_library::whole_json(now.system.bias_tee)});
    if (on_usb(now)) {
        as_opened(u"rtlSerial");
        draft.insert({u"rtlSerial", text_json(now.system.rtl_serial)});
    } else {
        as_opened(u"host");
        as_opened(u"port");
    }
    return draft;
}

/* @p edit of what is set for all systems, made of @p opened. The receiver and the bias tee that the form shows for it are
   one choice: with either of them both are said, so that no receiver gets the antenna power of another one. */
Fields
whole_shared_edit(const Fields& opened, const Fields& edit) {
    Fields draft = edit;
    if (!says_powered(Store::Settings, edit)) {
        return draft;
    }
    Now now;
    now.settings = dsd_library::read_settings(edited(Store::Settings, opened, edit));
    if (all_on_rtl(now)) {
        const auto stored = opened.find(kReceiverForAll);
        draft.insert(stored != opened.end() ? *stored : *receiver_edit(now.settings.receiver).begin());
        draft.insert({kBiasTeeForAll, dsd_library::flag_json(now.settings.bias_tee)});
    } else {
        draft.erase(kBiasTeeForAll); /* not shown, so not agreed to */
    }
    return draft;
}

/* What is saved over @p base for @p edit, which was made of @p opened, with what follows from it: a serial is an RTL-SDR's
   alone, no key of its own stays with a profile or with none, and another tuning is no longer the site. */
Fields
whole_edit(Store store, const Fields& opened, const Fields& base, const Fields& edit) {
    if (store != Store::Systems) {
        return whole_shared_edit(opened, edit);
    }
    Fields draft = whole_receiver_edit(opened, edit);
    const StoredSystem now = dsd_library::read_system(edited(store, opened, edit));
    const auto touches = [&edit](const Text& key) { return edit.count(key) != 0; };
    if ((touches(u"sourceType") || touches(u"rtlSerial"))
        && dsd_library::read_system(edited(store, base, draft)).source != u"usb") {
        draft.erase(u"rtlSerial");
        if (base.count(u"rtlSerial") != 0) {
            draft[u"rtlSerial"] = text_json(Text());
        }
    }
    if ((touches(u"decryptionProfileUid") || std::any_of(std::begin(kOwnKeys), std::end(kOwnKeys), touches))
        && own_key(now).empty()) {
        for (const auto& field : without_own_key(now.profile_uid)) {
            draft[field.first] = field.second;
        }
    }
    if (dsd_library::tuning_change_ends_site(base, draft)) {
        Fields ended = base;
        dsd_library::end_site(&ended);
        for (const auto& field : ended) {
            if (base.at(field.first) != field.second) {
                draft[field.first] = field.second;
            }
        }
    }
    return draft;
}

Now
read_now(const dsd_app_editor& editor, const Fields& record) {
    Now now;
    now.settings = editor.settings;
    if (editor.store == Store::Systems) {
        now.system = dsd_library::read_system(record);
    } else {
        now.settings = dsd_library::read_settings(record);
    }
    return now;
}

Choices
choices_of(const dsd_app_editor& editor, const Field& field, const Now& now) {
    return field.lists != nullptr ? field.lists(now) : key_choices(now, editor.profiles, editor.opened);
}

/* Whether @p text of @p field is an address or a serial that no start takes. It can be a password then, and is not
   shown. */
bool
is_withheld(const Field& field, const Text& text, const Now& now) {
    const bool can_be = field.writes == write_host || field.writes == write_serial || field.writes == write_all_host
                        || field.writes == write_all_serial;
    Fields ignored;
    return can_be && !text.empty() && !field.writes(text, now, &ignored).empty();
}

/* What the form says of @p field in @p now. */
std::string
value_of_field(const dsd_app_editor& editor, const Field& field, const Now& now) {
    if (field.edit == DSD_APP_FIELD_LOCKED) {
        return kHere;
    }
    if (field.reads != nullptr) {
        const Text text = field.reads(now);
        return is_withheld(field, text, now) ? "cannot be used" : field.says(text);
    }
    const Choices choices = choices_of(editor, field, now);
    const auto current = std::find_if(choices.begin(), choices.end(), [](const Choice& each) { return each.current; });
    const bool other =
        field.key == Text(u"sourceType") && dsd_session::app_receiver_applies(now.system.source, now.settings.receiver);
    return current->text + (other ? ", not used: one is set for all" : "");
}

template <std::size_t Count>
std::vector<Line>
lines_of(const dsd_app_editor& editor, const Field (&fields)[Count]) {
    std::vector<Line> lines;
    for (std::size_t i = 0; i < Count; ++i) {
        const Field& field = fields[i];
        if (!field.shown(editor.now)) {
            continue;
        }
        Line line;
        line.field = &field;
        line.value = value_of_field(editor, field, editor.now);
        line.shown.id = static_cast<int>(i);
        line.shown.edit = field.edit;
        line.shown.ask = field.ask;
        if (field.edit == DSD_APP_FIELD_TEXT) {
            const Text text = field.reads(editor.now);
            if (field.says == say_options || is_withheld(field, text, editor.now)) {
                line.shown.is_hidden = text.empty() ? 0 : 1;
            } else if (fits_prompt(text)) {
                line.text = c_text(text);
            } else {
                line.shown.edit = DSD_APP_FIELD_LOCKED;
                line.shown.ask = "This cannot be shown whole here. Change it in the desktop window.";
                line.value = std::string(kHere) + ": " + c_text(text);
            }
        }
        lines.push_back(line);
    }
    for (Line& line : lines) { /* where they stay now */
        line.shown.label = line.field->label;
        line.shown.value = line.value.c_str();
        line.shown.text = line.text.c_str();
        line.shown.file_kind = line.field->file_kind != nullptr ? line.field->file_kind : "";
    }
    return lines;
}

void
refresh(dsd_app_editor* editor) {
    const Store store = editor->store;
    const Fields& opened = editor->opened.fields;
    Fields record = edited(store, opened, whole_edit(store, opened, opened, editor->edit));
    if (store == Store::Settings) { /* as it was typed, also what the kind that is chosen does not have */
        for (const Fields* const typed : {&editor->aside, &editor->edit}) {
            for (const auto& field : *typed) {
                record[field.first] = field.second;
            }
        }
    }
    editor->now = read_now(*editor, record);
    editor->lines = store == Store::Systems ? lines_of(*editor, kSystemFields) : lines_of(*editor, kSharedFields);
}

/* Takes @p more into the form, in the place of what the fields @p anew say. What means the same as in the opened record
   then is no edit: it could go over what another program saves meanwhile. What is in doubt stays one until the next save
   has seen what is stored. */
void
take(dsd_app_editor* editor, const Fields& more, const std::vector<Text>& anew = {}) {
    const Fields& opened = editor->opened.fields;
    Fields edit = editor->edit;
    edit.insert(editor->aside.begin(), editor->aside.end());
    for (const auto& field : more) {
        edit[field.first] = field.second;
    }
    for (const Text& key : anew) {
        edit.erase(key);
    }
    const Store store = editor->store;
    const std::vector<Text> differ =
        dsd_library::differing_fields(store, opened, edited(store, opened, whole_edit(store, opened, opened, edit)));
    editor->edit.clear();
    std::copy_if(edit.begin(), edit.end(), std::inserter(editor->edit, editor->edit.end()),
                 [&](const Fields::value_type& field) {
                     return editor->in_doubt.count(field.first) != 0
                            || std::find(differ.begin(), differ.end(), field.first) != differ.end();
                 });
    editor->aside.clear();
    const auto typed = edit.find(store == Store::Systems ? u"rtlSerial" : kReceiverForAll);
    if (typed != edit.end()
        && (store == Store::Settings
            || dsd_library::read_system(edited(store, opened, editor->edit)).source != u"usb")) {
        editor->aside.insert(*typed);
    }
    refresh(editor);
}

/* The stored fields that a choice of @p field decides on. */
std::vector<Text>
keys_of(const Field& field) {
    std::vector<Text> keys = {field.key};
    if (field.lists == nullptr && field.edit == DSD_APP_FIELD_CHOICE) {
        keys.insert(keys.end(), std::begin(kOwnKeys), std::end(kOwnKeys));
    }
    return keys;
}

/* The choices of @p field now. What the form was opened with is always one of them. */
Choices
offered(const dsd_app_editor& editor, const Field& field) {
    Choices choices = choices_of(editor, field, editor.now);
    const std::vector<Text> keys = keys_of(field);
    if (std::none_of(keys.begin(), keys.end(), [&editor](const Text& key) { return editor.edit.count(key) != 0; })) {
        return choices; /* it has that now */
    }
    const Now opened = read_now(editor, editor.opened.fields);
    const Choices then = choices_of(editor, field, opened);
    const auto first = std::find_if(then.begin(), then.end(), [](const Choice& each) { return each.current; });
    /* Two profiles can have one name. */
    const auto profile = [](const Choice& each) {
        return dsd_library::text_of(dsd_library::value_in(each.edit, u"decryptionProfileUid"));
    };
    const auto here = std::find_if(choices.begin(), choices.end(), [&](const Choice& each) {
        return each.text == first->text && profile(each) == profile(*first);
    });
    if (here != choices.end()) {
        here->is_opened = editor.store == Store::Systems; /* the receiver for all is one field of several rows */
    } else {
        const bool is_source = field.key == Text(u"sourceType");
        choices.insert(
            choices.begin(),
            {first->text, is_source ? source_edit(editor.now, opened.system.source) : Fields(), false, true, true});
    }
    return choices;
}

const Field&
field_of(const dsd_app_editor& editor, int id) {
    const auto line =
        std::find_if(editor.lines.begin(), editor.lines.end(), [id](const Line& each) { return each.shown.id == id; });
    if (line == editor.lines.end()) {
        throw std::out_of_range("no such field");
    }
    return *line->field;
}

/* ---- Saving ---- */

/* What @p key is called in a sentence. */
std::string
word_for(Store store, const Field* field, const Text& key) {
    if (field != nullptr) {
        return c_text(dsd_session::lower_ascii(from_c_text(field->label)));
    }

    static const struct {
        unsigned group;
        const char* word;
    } kGroups[] = {{dsd_library::kReceiverGroup, "receiver"},
                   {dsd_library::kModeGroup, "mode"},
                   {dsd_library::kSiteGroup, "site"},
                   {dsd_library::kKeysGroup, "keys"}};

    const unsigned group = dsd_library::field_rule(store, key).group;
    const auto* const known =
        std::find_if(std::begin(kGroups), std::end(kGroups), [group](const auto& each) { return each.group == group; });
    return known != std::end(kGroups) ? known->word : "another setting";
}

std::string
joined(const std::vector<std::string>& words) {
    std::string out;
    for (const std::string& word : words) {
        out += (out.empty() ? "" : ", ") + word;
    }
    return out;
}

/* The fields of @p saved that another program changed. The receiver and the bias tee that the form shows for it are named
   together, whichever of them it was. */
std::vector<dsd_library::Clash>
told_clashes(const dsd_app_editor& editor, const Saved& saved) {
    const Store store = editor.store;
    std::vector<dsd_library::Clash> clashes = saved.clashes;
    const bool is_shown = store == Store::Systems ? on_rtl(editor.now) : all_on_rtl(editor.now);
    if (!is_shown || !says_powered(store, editor.edit)) {
        return clashes;
    }
    const auto is_one = [store](const dsd_library::Clash& clash) { return is_powered(store, clash.key); };
    std::vector<dsd_library::Clash> both;
    std::copy_if(clashes.begin(), clashes.end(), std::back_inserter(both), is_one);
    if (both.empty()) {
        return clashes;
    }
    clashes.erase(std::remove_if(clashes.begin(), clashes.end(), is_one), clashes.end());
    const auto add = [store, &both](const char16_t* key) {
        both.push_back({key, dsd_library::field_rule(store, key).may_show, Text()});
    };
    const auto is_power = [store](const dsd_library::Clash& clash) { return clash.key == power_key(store); };
    both.erase(std::remove_if(both.begin(), both.end(), is_power), both.end());
    if (both.empty()) {
        add(store == Store::Systems ? u"sourceType" : kReceiverForAll);
    }
    add(power_key(store));
    clashes.insert(clashes.end(), both.begin(), both.end());
    return clashes;
}

/* What another program changed of what was changed here, each once; with @p values also to what, where that is shown. */
std::vector<std::string>
clash_words(const dsd_app_editor& editor, const Saved& saved, bool values) {
    const Now theirs = read_now(editor, saved.present.fields);
    const Field* const begin = editor.store == Store::Systems ? std::begin(kSystemFields) : std::begin(kSharedFields);
    const Field* const end = editor.store == Store::Systems ? std::end(kSystemFields) : std::end(kSharedFields);
    std::vector<std::string> words;
    for (const dsd_library::Clash& clash : told_clashes(editor, saved)) {
        const auto* const field =
            std::find_if(begin, end, [&clash](const Field& each) { return clash.key == each.key; });
        std::string word = word_for(editor.store, field != end ? field : nullptr, clash.key);
        if (values && field != end && clash.shown && field->shown(theirs)) {
            word += " (now " + dsd_library::short_text(value_of_field(editor, *field, theirs)) + ")";
        }
        if (std::find(words.begin(), words.end(), word) == words.end()) {
            words.push_back(word);
        }
    }
    return words;
}

/* How many rows of @p width letters the words of @p text take. */
std::size_t
rows_of(const std::string& text, std::size_t width) {
    std::size_t rows = 1;
    std::size_t used = 0;
    for (const Text& word : dsd_session::words(from_c_text(text))) {
        if (used != 0 && used + 1U + word.size() > width) {
            ++rows;
            used = 0;
        }
        used += (used != 0 ? 1U : 0U) + word.size();
        rows += (used - 1U) / width;
        used = (used - 1U) % width + 1U;
    }
    return rows;
}

/* The question after a clash: "Another program changed this too: frequency (now 851.5 MHz), keys." It is short enough to be
   answered on a screen of 40 columns and 12 lines, where a chooser has five rows of 34 cells for it. */
std::string
clash_text(const dsd_app_editor& editor, const Saved& saved) {
    const auto asks = [](const std::string& what) { return "Another program changed this too: " + what + "."; };
    /* How wide another letter is, only the terminal knows. */
    const auto fits = [](const std::string& text) {
        return rows_of(text, 34) <= 5U
               && std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80U; });
    };
    std::string out = asks(joined(clash_words(editor, saved, true)));
    std::vector<std::string> words = clash_words(editor, saved, false);
    if (!fits(out)) {
        out = asks(joined(words));
    }
    for (std::size_t more = 1; !fits(out); ++more) {
        words.pop_back();
        out = asks(joined(words) + " and " + std::to_string(more) + " more");
    }
    return out;
}

/* ---- What a start would refuse ---- */

/* Why a start would refuse the system @p record as it is saved, with the options @p for_all of all systems. */
dsd_session::Message
start_refusal(const dsd_app_editor& editor, const Fields& record, const Text& for_all = Text()) {
    const StoredSystem system = dsd_library::read_system(record);
    dsd_session::SystemInput input = dsd_library::system_input(system);
    /* Whether the profile can be used at all is the save's to say. */
    (void)dsd_library::use_profile(editor.profiles, system.profile_uid, &input, nullptr,
                                   [](const Text&) { return true; });
    dsd_session::StartPrefs prefs;
    prefs.gain_db = editor.settings.gain_db;
    prefs.ppm = editor.settings.ppm;
    prefs.bandwidth_khz = editor.settings.bandwidth_khz;
    prefs.bias_tee = editor.settings.bias_tee;
    prefs.extra_args = for_all;
    prefs.record_calls = editor.settings.record_calls;
    prefs.library_start = true; /* both programs refuse the options that they decide themselves */
    return dsd_session::saved_row_error(input, prefs);
}

/* A system without a fault, but for the receiver of @p record and its fields @p keys. A recording is a sound one of the
   same sort. */
Fields
sound_but_for(const Fields& record, const std::vector<Text>& keys) {
    Fields out;
    out[u"name"] = text_json(u"x");
    out[u"host"] = text_json(u"127.0.0.1");
    out[u"port"] = dsd_library::whole_json(1234);
    out[u"freqMhz"] = text_json(u"100");
    const StoredSystem system = dsd_library::read_system(record);
    out[u"sourceType"] = is_receiver(system.source) ? text_json(system.source) : text_json(u"usb");
    out[u"filePath"] = runs_on(u"-fT", u"file", system.file_path) ? text_json(u"x.bin") : text_json(u"x.wav");
    for (const Text& key : keys) {
        const auto field = record.find(key);
        if (field != record.end()) {
            out[key] = field->second;
        } else {
            out.erase(key);
        }
    }
    return out;
}

/* Why @p next, which @p draft makes of @p base, is not saved; none when it is. Each new value is looked at by itself, and
   with those that it has to go together with: what was wrong before neither hides a new fault nor keeps another field from
   being saved. */
dsd_session::Message
refusal_of(const dsd_app_editor& editor, const Fields& base, const Fields& draft, const Fields& next) {
    static const struct {
        std::vector<Text> changed;
        std::vector<Text> with;
        /* Whether the same fault from before is another field's. What was chosen anew is never excused. */
        bool excused = false;
    } kTogether[] = {
        {{u"sourceType"}, {u"host", u"port", u"rtlSerial", u"airspy", u"freqMhz"}, true},
        {{u"sourceType", u"decodeFlag", u"bandwidthKhz"}, {u"decodeFlag", u"bandwidthKhz"}, false},
        {{u"decodeFlag", u"decryptionProfileUid"},
         {u"decodeFlag", u"bandwidthKhz", u"decryptionProfileUid", u"encKeyType", u"encKeyValue", u"encForceKey",
          u"keyCsvPath"},
         true},
    };

    for (const char16_t* const key :
         {u"name", u"rtlSerial", u"host", u"port", u"freqMhz", u"gainDb", u"ppm", u"hangtime", u"extraArgs"}) {
        const dsd_session::Message alone =
            draft.count(key) != 0 ? start_refusal(editor, sound_but_for(next, {key})) : dsd_session::Message();
        if (alone.id != MessageId::None) {
            return alone;
        }
    }
    for (const auto& rule : kTogether) {
        if (std::any_of(rule.changed.begin(), rule.changed.end(),
                        [&draft](const Text& key) { return draft.count(key) != 0; })) {
            const dsd_session::Message now = start_refusal(editor, sound_but_for(next, rule.with));
            if (now.id != MessageId::None
                && !(rule.excused && now.id == start_refusal(editor, sound_but_for(base, rule.with)).id)) {
                return now;
            }
        }
    }
    const dsd_session::Message whole = start_refusal(editor, next, editor.settings.extra_args);
    return start_refusal(editor, base, editor.settings.extra_args).id == MessageId::None ? whole
                                                                                         : dsd_session::Message();
}

/* Why the form is not saved as @p next, which @p whole makes of @p base; "" when it is. */
std::string
why_not(const dsd_app_editor& editor, const Fields& base, const Fields& whole, const Fields& next) {
    const std::vector<Text> changed = dsd_library::differing_fields(editor.store, base, next);
    Fields draft; /* what was wrong before, and is only said again, keeps nothing from being saved */
    std::copy_if(whole.begin(), whole.end(), std::inserter(draft, draft.end()),
                 [&changed](const Fields::value_type& field) {
                     return std::find(changed.begin(), changed.end(), field.first) != changed.end();
                 });
    if (editor.store == Store::Settings) {
        const dsd_session::AppReceiver receiver = dsd_library::read_settings(next).receiver;
        if (!receiver.damaged || draft.count(kReceiverForAll) == 0) {
            return std::string();
        }
        return wants_host(receiver) ? sentence(MessageId::EndpointHost) : "Choose the receiver first.";
    }
    const dsd_session::Message refusal = refusal_of(editor, base, draft, next);
    return c_text(dsd_session::message_text(dsd_session::message_source(refusal.id), refusal.args));
}

/* ---- Saving ---- */

std::vector<PickedFile>
marks_of(Store store, const Fields& record) {
    const std::vector<dsd_library::NamedFile> named = dsd_library::files_of(store, record);
    std::vector<PickedFile> files;
    std::transform(named.begin(), named.end(), std::back_inserter(files),
                   [](const dsd_library::NamedFile& file) { return dsd_library::pick_file(file.path, file.key); });
    return files;
}

/* The files of the whole form: those that were picked here, and the others as they were when it was opened. */
std::vector<PickedFile>
all_files(const dsd_app_editor& editor) {
    std::vector<PickedFile> files = editor.files;
    std::copy_if(editor.opened_files.begin(), editor.opened_files.end(), std::back_inserter(files),
                 [&editor](const PickedFile& file) {
                     return std::none_of(editor.files.begin(), editor.files.end(),
                                         [&file](const PickedFile& each) { return each.key == file.key; });
                 });
    return files;
}

/* What the form takes of the other stores. */
void
read_others(const Library& library, dsd_app_editor* editor) {
    editor->profiles = library.rows(Store::Profiles);
    editor->settings = library.state(Store::Settings) == StoredRows::State::Whole
                           ? dsd_library::read_settings(library.rows(Store::Settings).front().fields)
                           : StoredSettings();
}

/* Reads the lists again, and the record of the form in @p stored, null when it is gone for certain. */
Status
read_stored(dsd_app_editor* editor, const Row** stored) {
    Library& library = editor->library;
    const Status status = library.load();
    if (status != Status::Ok) {
        return status;
    }
    if (library.mark() != editor->opened.mark) {
        return Status::OtherLibrary;
    }
    *stored = library.find(editor->store, editor->opened.uid);
    const StoredRows::State state = library.state(editor->store);
    const bool is_told =
        *stored != nullptr ? state != StoredRows::State::CannotRead : state == StoredRows::State::Whole;
    return is_told ? Status::Ok : Status::CannotRead; /* it can be in what is damaged */
}

/* After a save of which nobody could tell whether it is stored: what of it is, counts as opened, and the form says all else
   anew. Any other value there is another program's, for the save to find. */
dsd_app_editor_outcome
settle_doubt(dsd_app_editor* editor) {
    const Row* stored = nullptr;
    Saved read;
    read.status = read_stored(editor, &stored);
    if (read.status != Status::Ok) {
        editor->said = dsd_library::said_of(read);
        return DSD_APP_EDITOR_REFUSED;
    }
    if (stored == nullptr) {
        return DSD_APP_EDITOR_GONE;
    }
    const Store store = editor->store;
    Fields& opened = editor->opened.fields;
    const Fields form = edited(store, opened, whole_edit(store, opened, opened, editor->edit));
    const std::vector<Text> others = dsd_library::differing_fields(store, editor->tried, stored->fields);
    const auto is_other = [&others](const Text& key) {
        return std::find(others.begin(), others.end(), key) != others.end();
    };
    /* The receiver and its power are there together or not at all. */
    const bool is_powered_so =
        std::none_of(editor->in_doubt.begin(), editor->in_doubt.end(), [&](const Fields::value_type& field) {
            return is_powered(store, field.first) && is_other(field.first);
        });
    for (const auto& field : editor->in_doubt) {
        const auto now = stored->fields.find(field.first);
        if (now == stored->fields.end() || is_other(field.first)
            || (is_powered(store, field.first) && !is_powered_so)) {
            continue;
        }
        opened[field.first] = now->second;
        const auto said = form.find(field.first);
        if (said != form.end()) {
            editor->edit.insert(*said);
        }
    }
    editor->in_doubt.clear();
    take(editor, Fields());
    return DSD_APP_EDITOR_SAVED;
}

dsd_app_editor_outcome
save(dsd_app_editor* editor, dsd_app_editor_how how) {
    if (how != DSD_APP_EDITOR_AS_NEW && !editor->in_doubt.empty()) {
        const dsd_app_editor_outcome settled = settle_doubt(editor);
        if (settled != DSD_APP_EDITOR_SAVED) {
            return settled;
        }
    }
    const Row base = how == DSD_APP_EDITOR_MINE ? editor->present : editor->opened;
    const Fields draft = whole_edit(editor->store, editor->opened.fields, base.fields, editor->edit);
    Row next = base;
    next.fields = edited(editor->store, base.fields, draft);
    editor->said = why_not(*editor, base.fields, draft, next.fields);
    if (!editor->said.empty()) {
        return DSD_APP_EDITOR_REFUSED;
    }
    const Saved saved = how == DSD_APP_EDITOR_AS_NEW
                            ? editor->library.add(Store::Systems, next, all_files(*editor))
                            : editor->library.save(editor->store, base, draft, editor->files, nullptr, true);
    if (saved.status == Status::Ok) {
        return DSD_APP_EDITOR_SAVED;
    }
    if (saved.status == Status::Clash && how != DSD_APP_EDITOR_AS_NEW) {
        read_others(editor->library, editor); /* as the save has just read them */
        refresh(editor);
        editor->said = clash_text(*editor, saved);
        editor->present = saved.present;
        editor->present_files = marks_of(editor->store, saved.present.fields);
        return DSD_APP_EDITOR_CLASH;
    }
    editor->said = dsd_library::said_of(saved);
    if (saved.status == Status::MaybeSaved) {
        editor->in_doubt = draft;
        editor->tried = next.fields;
        return DSD_APP_EDITOR_UNCERTAIN;
    }
    return saved.status == Status::Deleted ? DSD_APP_EDITOR_GONE : DSD_APP_EDITOR_REFUSED;
}

/* What @p work comes to; @p failed when there is too little memory. */
template <typename Result, typename Work>
Result
guarded_call(dsd_app_editor* editor, Result failed, const Work& work) {
    editor->said.clear();
    try {
        return work();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: the form of a saved system cannot go on: %s\n", error.what());
    }
    return failed;
}

/* Whether @p edit says of the receiver for all what a damaged choice in @p opened does, as far as that can be read. */
bool
is_damaged_choice(Store store, const Fields& opened, const Fields& edit) {
    if (store != Store::Settings || edit.count(kReceiverForAll) == 0) {
        return false;
    }
    const dsd_session::AppReceiver was = dsd_library::read_settings(opened).receiver;
    const dsd_session::AppReceiver is = dsd_library::read_settings(edit).receiver;
    return was.damaged && is.kind == was.kind && is.rtl_serial == was.rtl_serial && is.host == was.host
           && is.port == was.port;
}

/* Writes @p text into @p field of the form, unless that refuses it. */
int
write(dsd_app_editor* editor, const Field& field, const Text& text) {
    Fields edit;
    editor->said = field.writes(text, editor->now, &edit);
    if (!editor->said.empty()) {
        return 0;
    }
    const bool comes_back = is_damaged_choice(editor->store, editor->opened.fields, edit);
    take(editor, edit, comes_back ? std::vector<Text>{kReceiverForAll} : std::vector<Text>());
    return 1;
}

/* The form of @p store on @p row, with what the list read. */
dsd_app_editor*
new_editor(const dsd_app_systems& systems, Store store, const Row& row) {
    std::unique_ptr<dsd_app_editor> editor(new dsd_app_editor());
    editor->store = store;
    editor->opened = row;
    read_others(systems.library, editor.get());
    refresh(editor.get());
    return editor.release();
}

} // namespace

dsd_app_editor*
dsd_app_editor_new(const dsd_app_systems* systems, std::size_t index) {
    try {
        return new_editor(*systems, Store::Systems, systems->rows.at(index).row);
    } catch (const std::exception& error) {
        LOG_ERROR("Library: a saved system cannot be edited: %s\n", error.what());
    }
    return nullptr;
}

dsd_app_editor*
dsd_app_editor_new_for_all(const dsd_app_systems* systems) {
    if (systems->library.state(Store::Settings) != StoredRows::State::Whole) {
        return nullptr;
    }
    try {
        return new_editor(*systems, Store::Settings, systems->library.rows(Store::Settings).front());
    } catch (const std::exception& error) {
        LOG_ERROR("Library: what is set for all systems cannot be edited: %s\n", error.what());
    }
    return nullptr;
}

void
dsd_app_editor_free(dsd_app_editor* editor) {
    delete editor;
}

int
dsd_app_editor_look(dsd_app_editor* editor) {
    return guarded_call(editor, 0, [&]() {
        editor->opened_files = marks_of(editor->store, editor->opened.fields);
        return 1;
    });
}

std::size_t
dsd_app_editor_count(const dsd_app_editor* editor) {
    return editor->lines.size();
}

const dsd_app_editor_field*
dsd_app_editor_field_at(const dsd_app_editor* editor, std::size_t index) {
    return &editor->lines[index].shown;
}

std::size_t
dsd_app_editor_choices(dsd_app_editor* editor, int id, std::size_t* current) {
    return guarded_call(editor, std::size_t{0}, [&]() {
        const Field& field = field_of(*editor, id);
        editor->choices = offered(*editor, field);
        editor->chosen_keys = keys_of(field);
        const auto now = std::find_if(editor->choices.begin(), editor->choices.end(),
                                      [](const Choice& each) { return each.current; });
        *current = static_cast<std::size_t>(now - editor->choices.begin());
        for (Choice& each : editor->choices) {
            each.text += each.is_kept ? " (as it is)" : "";
        }
        return editor->choices.size();
    });
}

const char*
dsd_app_editor_choice(const dsd_app_editor* editor, std::size_t choice) {
    return editor->choices[choice].text.c_str();
}

int
dsd_app_editor_set(dsd_app_editor* editor, int id, const char* text) {
    return guarded_call(editor, 0, [&]() {
        const Field& field = field_of(*editor, id);
        const Text typed = from_c_text(text);
        const Text stored = field.reads(editor->now);
        const Text opened = field.reads(read_now(*editor, editor->opened.fields));
        const Text trimmed = dsd_session::trim(typed);
        if (trimmed.empty() && (field.says == say_options || is_withheld(field, stored, editor->now))) {
            return 1; /* that is no text in the place of one that is not shown */
        }
        if (!fits_prompt(typed)) {
            editor->said = "Only plain letters, digits and signs can be typed here.";
            return 0;
        }
        const Fields& record = editor->opened.fields;
        if (typed == stored && !is_withheld(field, stored, editor->now)) {
            return 1;
        }
        if (editor->in_doubt.count(field.key) != 0 && record.count(field.key) == 0) {
            return write(editor, field, typed); /* there can be another one by now, and no stored one to come back */
        }
        if ((editor->store == Store::Systems && typed == opened)
            || (field.writes == write_name && trimmed == dsd_session::trim(opened))) {
            take(editor, Fields(), {field.key});
            return 1;
        }
        return write(editor, field, typed);
    });
}

int
dsd_app_editor_take_away(dsd_app_editor* editor, int id) {
    return guarded_call(editor, 0, [&]() { return write(editor, field_of(*editor, id), Text()); });
}

int
dsd_app_editor_choose(dsd_app_editor* editor, std::size_t choice) {
    return guarded_call(editor, 0, [&]() {
        const Choice& chosen = editor->choices.at(choice);
        if (!chosen.current) {
            /* What is in doubt is said in full. */
            const std::vector<Text>& keys = editor->chosen_keys;
            const bool is_in_doubt = std::any_of(
                keys.begin(), keys.end(), [editor](const Text& key) { return editor->in_doubt.count(key) != 0; });
            const bool comes_back = chosen.is_opened && (!is_in_doubt || chosen.edit.empty());
            take(editor, chosen.edit, comes_back ? keys : std::vector<Text>());
        }
        return 1;
    });
}

int
dsd_app_editor_pick(dsd_app_editor* editor, int id, const dsd_app_import_entry* entry) {
    return guarded_call(editor, 0, [&]() {
        const Text key = field_of(*editor, id).key;
        PickedFile file;
        file.key = key;
        if (entry != nullptr) {
            file.path = dsd_library::shared_path(from_c_text(entry->path));
            file.mark = entry->seen.file;
            file.record = entry->seen.record;
        }
        std::vector<PickedFile>& files = editor->files;
        files.erase(
            std::remove_if(files.begin(), files.end(), [&key](const PickedFile& each) { return each.key == key; }),
            files.end());
        if (entry != nullptr) {
            files.push_back(file);
        }
        take(editor, one(key.c_str(), text_json(file.path)));
        return 1;
    });
}

int
dsd_app_editor_changed(const dsd_app_editor* editor) {
    return editor->edit.empty() ? 0 : 1;
}

dsd_app_editor_outcome
dsd_app_editor_save(dsd_app_editor* editor, dsd_app_editor_how how) {
    return guarded_call(editor, DSD_APP_EDITOR_REFUSED, [&]() { return save(editor, how); });
}

int
dsd_app_editor_take_theirs(dsd_app_editor* editor) {
    return guarded_call(editor, 0, [&]() {
        editor->opened = editor->present;
        editor->opened_files = editor->present_files;
        editor->edit.clear();
        editor->aside.clear();
        editor->in_doubt.clear();
        editor->files.clear();
        refresh(editor);
        return 1;
    });
}

const char*
dsd_app_editor_said(const dsd_app_editor* editor) {
    return editor->said.c_str();
}
