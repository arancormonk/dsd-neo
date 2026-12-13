// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_UI_QT_CALL_KEY_VIEW_H_
#define DSD_NEO_SRC_UI_QT_CALL_KEY_VIEW_H_

/*
 * How the Qt models describe an encrypted call's key (issue #995): the one decision the key sheet
 * (MetricsModel::decryptionSlots) and the talkgroup edit sheet's last observation
 * (TalkgroupListModel::observedDecryption) both take, so the two never disagree on a call.
 *
 * The key ID is the one the call's own messages named or derived (dsd_call_snapshot_key_id()), never the decoder's
 * working value: a placeholder, an inherited value or nothing signalled shows none. The algorithm a key ID goes with is
 * the one its message named; the algorithm in use is the decoder's (a forced or inferred one included).
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/synctype_ids.h>

#include <QString>
#include <cstdint>

namespace dsd_qt {

struct CallKeyView {
    bool encrypted = false; /**< classification encrypted, pending or decryptable */
    bool dmr = false;
    bool keyed = false;       /**< a protocol whose keys the decryption profiles manage by key ID: P25, DMR, NXDN */
    bool hasKeyId = false;    /**< the call's own messages named a key ID (shown in keyId on a keyed protocol) */
    uint16_t kid = 0;         /**< that key ID */
    uint8_t keyAlgorithm = 0; /**< the algorithm the key ID's message named, else the one in use; 0 none */
    QString algorithmInUse;   /**< hex, the decoder's algorithm in use; empty when none */
    QString keyAlgorithmText; /**< hex keyAlgorithm; empty when none */
    QString keyId;            /**< hex key ID for matching; empty when none or not a keyed protocol's */
    QString protocol;         /**< "p25", "dmr", "nxdn", "m17", "dpmr", "dstar", "ysf", "unknown" */
    QString
        materialKind; /**< the key material keyAlgorithm needs ("scalar", "aes128", "tdea", "aes256", "scrambler"); empty: unknown */
};

inline QString
call_key_protocol_name(int protocol) {
    if (DSD_SYNC_IS_P25(protocol)) {
        return QStringLiteral("p25");
    }
    if (DSD_SYNC_IS_DMR(protocol)) {
        return QStringLiteral("dmr");
    }
    if (DSD_SYNC_IS_NXDN(protocol)) {
        return QStringLiteral("nxdn");
    }
    if (DSD_SYNC_IS_M17(protocol)) {
        return QStringLiteral("m17");
    }
    if (DSD_SYNC_IS_DPMR(protocol)) {
        return QStringLiteral("dpmr");
    }
    if (DSD_SYNC_IS_DSTAR(protocol)) {
        return QStringLiteral("dstar");
    }
    if (DSD_SYNC_IS_YSF(protocol)) {
        return QStringLiteral("ysf");
    }
    return QStringLiteral("unknown");
}

/* The key material @p algid needs on @p protocol, or empty when the decoder decrypts no such algorithm there (no
   algorithm, another protocol's number, a P25 Phase 1 only cipher on Phase 2): a matching entry is then found by key
   ID alone, with no format asserted. The algorithms are the ones the decoders decrypt: P25 p25_crypto.c
   p25_crypto_algorithm_supported(), DMR dsd_dmr_alg_key_need() (its DMR numbers), NXDN nxdn_vcall_has_key(). */
inline QString
call_key_material_kind_p25(int protocol, uint8_t algid) {
    const bool phase1 = DSD_SYNC_IS_P25P1(protocol);
    switch (algid) {
        case 0x81U:
        case 0xAAU: return QStringLiteral("scalar");
        case 0x9FU: return phase1 ? QStringLiteral("scalar") : QString();
        case 0x89U: return QStringLiteral("aes128");
        case 0x83U: return phase1 ? QStringLiteral("tdea") : QString();
        case 0x84U: return QStringLiteral("aes256");
        default: return QString();
    }
}

/* A DMR call's: the DMR numbers, and on a recording replayed (@p recorded) also the AES numbers SDRTrunk writes for a
   DMR call, 0x89 and 0x84, whose keystreams replay builds (sdrtrunk_build_voice_keystream_bytes()). */
inline QString
call_key_material_kind_dmr(uint8_t algid, bool recorded) {
    switch (algid) {
        case 0x02U:
        case 0x21U:
        case 0x22U: return QStringLiteral("scalar");
        case 0x24U: return QStringLiteral("aes128");
        case 0x25U:
        case 0x36U:
        case 0x37U: return QStringLiteral("aes256");
        case 0x89U: return recorded ? QStringLiteral("aes128") : QString();
        case 0x84U: return recorded ? QStringLiteral("aes256") : QString();
        default: return QString();
    }
}

inline QString
call_key_material_kind(int protocol, uint8_t algid, bool recorded) {
    if (DSD_SYNC_IS_NXDN(protocol)) {
        return algid == 1U   ? QStringLiteral("scrambler")
               : algid == 2U ? QStringLiteral("scalar")
               : algid == 3U ? QStringLiteral("aes256")
                             : QString();
    }
    if (DSD_SYNC_IS_P25(protocol)) {
        return call_key_material_kind_p25(protocol, algid);
    }
    return DSD_SYNC_IS_DMR(protocol) ? call_key_material_kind_dmr(algid, recorded) : QString();
}

inline CallKeyView
call_key_view(const dsd_call_snapshot& call) {
    CallKeyView view;
    view.encrypted = call.crypto >= DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    view.dmr = DSD_SYNC_IS_DMR(call.protocol);
    view.keyed = DSD_SYNC_IS_P25(call.protocol) || view.dmr || DSD_SYNC_IS_NXDN(call.protocol);
    view.protocol = call_key_protocol_name(call.protocol);
    uint8_t in_use = 0;
    const bool has_alg = view.encrypted && dsd_call_snapshot_algorithm(&call, &in_use) != 0;
    if (has_alg) {
        view.algorithmInUse = QString::number(in_use, 16).toUpper();
    }
    uint16_t kid = 0;
    // A key ID a message of the call named shows unless the call is clear, also before its classification is known (a
    // checksum-valid vendor LC names it without a crypto update).
    view.hasKeyId = call.crypto != DSD_CALL_CRYPTO_CLEAR && dsd_call_snapshot_key_id(&call, &kid) != 0;
    view.kid = kid;
    view.keyAlgorithm = view.hasKeyId && call.evidence_alg != 0U ? call.evidence_alg : (has_alg ? in_use : 0U);
    if (view.keyAlgorithm != 0U) {
        view.keyAlgorithmText = QString::number(view.keyAlgorithm, 16).toUpper();
    }
    if (view.keyed && view.hasKeyId && (!view.dmr || kid <= 255U)) {
        view.keyId = QString::number(kid, 16).toUpper();
    }
    view.materialKind =
        call_key_material_kind(call.protocol, view.keyAlgorithm, call.kid_evidence == DSD_CALL_KID_EVIDENCE_METADATA);
    return view;
}

/* What the call's recorded key choice (dsd_call_snapshot::key_selection) is to the sheets (issue #995). */
enum class KeyChoice {
    None,        /**< no choice recorded */
    Applies,     /**< the choice describes the call's key now */
    Stale,       /**< made under another key generation, working pair or cipher: one to reevaluate */
    Placeholder, /**< a choice by the received key ID for a call that named none (a placeholder the keyloader tried) */
};

/* A choice applies while it is for the current key generation (@p key_epoch) and the call's working pair; while the call
   named a key ID under another algorithm than the one in use (a late-entry identifier for another cipher), no choice
   describes it yet; a choice by the received key ID applies only to the key ID the call named, and with none it is a
   placeholder's, ignored. */
inline KeyChoice
call_key_choice(const dsd_call_snapshot& call, const CallKeyView& key, uint64_t key_epoch) {
    const dsd_call_key_selection& selected = call.key_selection;
    if (!selected.valid) {
        return KeyChoice::None;
    }
    if (selected.source == DSD_CALL_KEY_SIGNALED && !key.hasKeyId) {
        return KeyChoice::Placeholder;
    }
    if (selected.key_epoch != key_epoch || selected.signaled_id != call.kid || selected.algorithm != call.algid) {
        return KeyChoice::Stale;
    }
    if (key.hasKeyId && call.evidence_alg != 0U && call.evidence_alg != call.algid) {
        return KeyChoice::Stale;
    }
    if (selected.source == DSD_CALL_KEY_SIGNALED && selected.signaled_id != key.kid) {
        return KeyChoice::Stale;
    }
    return KeyChoice::Applies;
}

/* The decryption profile the call's key is managed in: the applicable choice's, else the session's (@p runtime_ref). */
inline QString
call_key_profile_ref(const dsd_call_snapshot& call, KeyChoice choice, const char* runtime_ref) {
    const bool vendor = call.vendor_key != DSD_CALL_VENDOR_KEY_NONE && call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE;
    return choice == KeyChoice::Applies && !vendor ? QString::fromUtf8(call.key_selection.profile_ref)
                                                   : QString::fromUtf8(runtime_ref);
}

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CALL_KEY_VIEW_H_ */
