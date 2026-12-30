// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <array>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <iterator>
#include <string>

#include "text_rules.h"

namespace dsd_session {

namespace {

/* The engine's class masks (src/runtime/scan_options.c). */
constexpr unsigned kEveryKeyed = ScanKeyClear | ScanKeyProfileRef | ScanKeyNoForce | ScanKeyGroup;
constexpr unsigned kKeyFiles = ScanKeyHexFile | ScanKeyDecFile;
constexpr unsigned kP25 = ScanKeyHex | ScanKeyRc4 | kKeyFiles | kEveryKeyed;
constexpr unsigned kDmr = ScanKeyBasic | ScanKeyHex | ScanKeyRc4 | kKeyFiles | ScanKeyDmrMap | ScanKeyDmrMapClear
                          | ScanKeyForcePrivacy | ScanKeyForceBasic | ScanKeyForceAlgid | kEveryKeyed;
constexpr unsigned kNxdn = ScanKeyHex | ScanKeyRc4 | ScanKeyScrambler | kKeyFiles | ScanKeyForcePrivacy | kEveryKeyed;
constexpr unsigned kDpmr = ScanKeyScrambler | ScanKeyForcePrivacy | kEveryKeyed;

using Keys = ScanProtocolKeys;

constexpr int kDigital = -1;

/* The widths: NXDN48, dPMR and D-STAR run a 6.25 kHz channel, TETRA a 25 kHz carrier (EN 300 392-2 4.5.1, EN 300 396-2
   4.5 and 6.2), AM its 6 kHz default and the others 12.5 kHz. */
constexpr std::array<ScanProtocol, 11> kProtocols{{
    {u"p25", u"P25", u"-ft", u"p25", u"p25", u"p25", 12500, true, true, kDigital, Keys::Full, kP25},
    {u"dmr", u"DMR", u"-fs", u"dmr", u"dmr", u"dmr", 12500, true, true, kDigital, Keys::Full, kDmr},
    {u"nxdn", u"NXDN96", u"-fn", u"nxdn", u"nxdn96", u"nxdn", 12500, true, true, kDigital, Keys::Full, kNxdn},
    {u"nxdn48", u"NXDN48", u"-fi", u"nxdn48", u"nxdn48", u"nxdn", 6250, true, true, kDigital, Keys::Full, kNxdn},
    {u"dpmr", u"dPMR", u"-fm", u"dpmr", u"dpmr", u"dpmr", 6250, false, false, kDigital, Keys::Scrambler, kDpmr},
    {u"dstar", u"D-STAR", u"-fd", u"dstar", u"dstar", u"", 6250, false, false, kDigital, Keys::None, ScanKeyGroup},
    {u"ysf", u"YSF (C4FM)", u"-fy", u"ysf", u"ysf", u"", 12500, false, false, kDigital, Keys::None, ScanKeyGroup},
    {u"m17", u"M17", u"-fz", u"m17", u"m17", u"", 12500, false, false, kDigital, Keys::Session, ScanKeyGroup},
    {u"tetra_dmo", u"TETRA DMO", u"-fT", u"tetra-dmo", u"tetra-dmo", u"", 25000, false, false, kDigital, Keys::None,
     ScanKeyGroup},
    {u"nfm", u"NFM (analog)", u"-fA", u"nfm", u"nfm", u"", 12500, false, false, DSD_ANALOG_DEMOD_FM, Keys::None, 0U},
    {u"am", u"AM (analog)", u"-fM", u"am", u"am", u"", 6000, false, false, DSD_ANALOG_DEMOD_AM, Keys::None, 0U},
}};

template <typename Match>
const ScanProtocol*
find(Match matches) {
    const auto* const found = std::find_if(kProtocols.data(), kProtocols.data() + kProtocols.size(), matches);
    return found == kProtocols.data() + kProtocols.size() ? nullptr : found;
}

/* @p text in lower case as far as an ASCII name can tell: the long s and the kelvin sign are an s and a k in another
   case too. */
Text
folded(const Text& text) {
    Text out = lower_ascii(text);
    std::replace(out.begin(), out.end(), u'\u017F', u's');
    std::replace(out.begin(), out.end(), u'\u212A', u'k');
    return out;
}

} // namespace

const std::array<ScanProtocol, 11>&
scan_protocols() {
    return kProtocols;
}

const ScanProtocol*
scan_protocol_by_id(const Text& id) {
    return find([&id](const ScanProtocol& p) { return id == p.id; });
}

const ScanProtocol*
scan_protocol_for_flag(const Text& decode_flag) {
    static const char16_t* const kP25Flags[] = {u"-f1", u"-mq", u"-^", u"-ft -^", u"-mq -^", u"-^ -ft", u"-^ -mq"};
    const Text flag = simplify(decode_flag);
    if (std::any_of(std::begin(kP25Flags), std::end(kP25Flags), [&flag](const char16_t* p25) { return flag == p25; })) {
        return kProtocols.data();
    }
    return find([&flag](const ScanProtocol& p) { return flag == p.decode_flag; });
}

const ScanProtocol*
scan_protocol_for_type(const Text& type) {
    const Text name = folded(type);
    return find([&name](const ScanProtocol& p) {
        return name == scan_protocol_type(p, false) || (p.trunking && name == scan_protocol_type(p, true));
    });
}

const ScanProtocol*
scan_protocol_for_mode(const Text& mode) {
    if (const ScanProtocol* flag = scan_protocol_for_flag(mode)) {
        return flag;
    }
    if (const ScanProtocol* type = scan_protocol_for_type(mode)) {
        return type;
    }
    const Text name = folded(mode);
    if (name == u"d-star") {
        return scan_protocol_by_id(u"dstar");
    }
    return find([&name](const ScanProtocol& p) { return name == p.scan_class || name == p.id; });
}

Text
scan_protocol_type(const ScanProtocol& protocol, bool trunk) {
    return Text(protocol.type_prefix) + (trunk ? u"-trunk" : u"-conventional");
}

bool
scan_protocol_takes_keys(const ScanProtocol* protocol) {
    return protocol == nullptr || protocol->keys == Keys::Full || protocol->keys == Keys::Scrambler;
}

} // namespace dsd_session
