// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The protocols a scan list can scan: one table for every place that names, converts or measures one.
 *
 * The window reads it through src/ui/qt/scan_protocol_catalog.h.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_SCAN_PROTOCOLS_H
#define DSD_NEO_APP_CONTROL_SESSION_SCAN_PROTOCOLS_H

#include <array>
#include <dsd-neo/app_control/session_input.h>

namespace dsd_session {

/** Which keys a target of a protocol takes in its own row. */
enum class ScanProtocolKeys {
    /** Profiles, direct keys, key files and forcing (P25, DMR, NXDN). */
    Full,
    /** A scrambler key alone (dPMR). */
    Scrambler,
    /** None of its own: the session's keys apply (M17), and a system that has some is refused. */
    Session,
    /** None at all: the protocol decrypts nothing. What a system still has is left out. */
    None,
};

/** The key and force options a target's row can hold, one bit each. */
enum ScanKeySwitch : unsigned {
    ScanKeyBasic = 1U << 0,         /**< -b: a Motorola Basic Privacy key. */
    ScanKeyHex = 1U << 1,           /**< -H: a Hytera or AES key. */
    ScanKeyRc4 = 1U << 2,           /**< -1: an RC4 or DES key. */
    ScanKeyScrambler = 1U << 3,     /**< -R: a scrambler key. */
    ScanKeyHexFile = 1U << 4,       /**< -K, or the keys_hex_csv column. */
    ScanKeyDecFile = 1U << 5,       /**< -k, or the keys_dec_csv column. */
    ScanKeyDmrMap = 1U << 6,        /**< --dmr-tg-key-csv: a DMR talkgroup key map. */
    ScanKeyDmrMapClear = 1U << 7,   /**< --dmr-tg-key-clear: no such map. */
    ScanKeyClear = 1U << 8,         /**< --no-decryption-keys. */
    ScanKeyProfileRef = 1U << 9,    /**< --key-profile-ref. */
    ScanKeyForcePrivacy = 1U << 10, /**< -4. */
    ScanKeyForceBasic = 1U << 11,   /**< -0: the Basic Privacy fallback. */
    ScanKeyForceAlgid = 1U << 12,   /**< --dmr-force-algid. */
    ScanKeyNoForce = 1U << 13,      /**< --no-force-key. */
    ScanKeyGroup = 1U << 14,        /**< -G: the talkgroup file. */
    /** Past the last switch: a new one goes before it, so kScanKeyAllSwitches takes it in. */
    ScanKeySwitchEnd = 1U << 15,
};

/** Every ScanKeySwitch bit. */
constexpr unsigned kScanKeyAllSwitches = ScanKeySwitchEnd - 1U;

/** One protocol. Every text is ASCII. */
struct ScanProtocol {
    /** The name a frequency entry stores ("p25", "tetra_dmo"). */
    const char16_t* id;
    /** What it is called on a screen. */
    const char16_t* label;
    /** The decode flag that selects it. Case counts: -fm is dPMR and -fM is AM. */
    const char16_t* decode_flag;
    /** The engine's target type without its ending (scan_protocol_type()). */
    const char16_t* type_prefix;
    /** What a channel map's mode column calls it. */
    const char16_t* scan_class;
    /** The protocol of the decryption profiles it takes; empty for none. */
    const char16_t* profile_protocol;
    /** The channel the receiver runs, in Hz. */
    int width_hz;
    /** Whether it has a trunked type. */
    bool trunking;
    /** Whether a target of it takes a modulation; else it always runs its own. */
    bool modulation;
    /** The dsd_analog_demod it runs, -1 for a digital one. An analog target has a carrier squelch and no keys. */
    int analog_kind;
    ScanProtocolKeys keys;
    /** The ScanKeySwitch bits its row takes: what the engine's scoped options give its class. */
    unsigned key_switches;
};

/** @brief All of them, in the order a picker shows them. */
const std::array<ScanProtocol, 11>& scan_protocols();

/** @brief The protocol a frequency entry names by @p id, or null. */
const ScanProtocol* scan_protocol_by_id(const Text& id);

/** @brief The protocol a saved system's @p decode_flag selects, however its words are spaced, or null: its own flag, or
 * one of P25's other spellings (-f1, -mq, -^ and the pairs with -^). */
const ScanProtocol* scan_protocol_for_flag(const Text& decode_flag);

/** @brief The protocol the engine's target type @p type names, in any case, or null. */
const ScanProtocol* scan_protocol_for_type(const Text& type);

/** @brief The protocol @p mode names wherever the mode of a channel is written, or null: a decode flag, else in any case
 * a target type, a scan class, an id or "d-star". */
const ScanProtocol* scan_protocol_for_mode(const Text& mode);

/** @brief The engine's target type for @p protocol: "<prefix>-trunk" or "<prefix>-conventional". */
Text scan_protocol_type(const ScanProtocol& protocol, bool trunk);

/** @brief Whether the decryption an entry chooses for itself applies to @p protocol. Yes for null, which no list takes. */
bool scan_protocol_takes_keys(const ScanProtocol* protocol);

/** What an entry of a scan list decrypts with. */
enum class EntryDecryption {
    /** As its saved system does, with the profile of that. */
    AsSaved,
    /** Its protocol decrypts nothing: no profile is asked for. */
    Nothing,
    /** The profile that it names. */
    OwnProfile,
    NoKeys,
    /** It has a mode that is none: ScanEntryDecryption. */
    Unknown,
};

/** @brief What an entry with the decryption @p mode ("inherit", "profile", "none") and a target of @p protocol, null
 * for none that a list takes, decrypts with. The mode counts only for a protocol with keys of its own. */
EntryDecryption entry_decryption(const Text& mode, const ScanProtocol* protocol);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_SCAN_PROTOCOLS_H */
