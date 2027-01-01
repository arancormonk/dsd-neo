// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <QList>
#include <QMap>
#include <QVariantMap>
#include <dsd-neo/app_control/p25_metrics.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/received_identity.h>
#include <stdint.h>
#include <utility>
#include "call_key_view.h"
#include "metrics_model.h"
#include "realtime_clock.h"
#include "shown_action_token.h"

#include <QStringList>
#include <algorithm>
#include <iterator>
#include <limits>
#include <tuple>

#include <QByteArray>
#include <QChar>
#include <QtGlobal>
#include <cmath>
#include <cstring>
#include <dsd-neo/app_control/analog_width_view.h>
#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/dmr_ras_view.h>
#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/receive_view.h>
#include <dsd-neo/app_control/rtl_gain_view.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/app_control/scan_avoid_view.h>
#include <dsd-neo/app_control/scan_list_view.h>
#include <dsd-neo/app_control/scan_row_view.h>
#include <dsd-neo/app_control/scan_state_view.h>
#include <dsd-neo/app_control/scan_timing_view.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/app_control/site_identity_view.h>
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/app_control/tetra_view.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/squelch.h>

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

namespace dsd_qt {

namespace {

/**
 * @brief "ALG 84 · KID 0001", "ALG 21" or "KID 0000": the algorithm and the key ID the call named, each only where it
 * names one (issue #995: a placeholder or a value nothing signalled is none), else empty. The algorithm is the one the
 * message naming the key ID named, else the one in use (issue #1063).
 *
 * What the terminal UI's slot line showed, so AES and RC4 traffic read differently at a
 * glance; the ENC tag alone covers "encrypted, alg unknown".
 */
QString
slot_enc_text(const dsd_app_slot_call& view) {
    QStringList parts;
    if (view.alg_known != 0U) {
        parts.append(QStringLiteral("ALG %1").arg(view.shown_alg, 2, 16, QLatin1Char('0')).toUpper());
    }
    if (view.kid_known != 0U) {
        parts.append(QStringLiteral("KID %1").arg(view.shown_kid, 4, 16, QLatin1Char('0')).toUpper());
    }
    return parts.join(QStringLiteral(" · "));
}

template <size_t N>
QString
siteText(const char (&text)[N]) {
    return QString::fromUtf8(text, static_cast<int>(std::find(text, text + N, '\0') - text));
}

bool
fecEquals(const dsd_app_fec_ratio& a, const dsd_app_fec_ratio& b) {
    return a.valid == b.valid && a.ok == b.ok && a.err == b.err && a.ok_pct == b.ok_pct;
}

bool
voiceEquals(const dsd_app_voice_errs& a, const dsd_app_voice_errs& b) {
    return a.valid == b.valid && a.samples == b.samples && a.errs_per_frame == b.errs_per_frame;
}

bool
frameEquals(const dsd_app_frame_errs& a, const dsd_app_frame_errs& b) {
    return a.valid == b.valid && a.errs == b.errs && a.errs2 == b.errs2;
}

} // namespace

/**
 * @brief Structured identity for one slot, display-ready for the hero panel.
 *
 * Thin adapter over the shared app-control view: it owns the ended-hold decay, the
 * identity-less-epoch rule (shown only for the protocols that name no party, and for a DMR
 * call whose IDs could not be read while its voice is fresh, on @p now_m, the refresh's one
 * decode-clock sample) and the staged CSV group name lookup, so this panel, the Android
 * notification and the terminal's TETRA call block cannot drift apart on any of them. (The
 * terminal's P25/DMR slot rows read the call-state snapshot directly.)
 */
MetricsModel::SlotCall
MetricsModel::slotCallView(const dsd_state* snapshot, quint8 slot, double now_m, bool plays_files) {
    MetricsModel::SlotCall out;
    dsd_app_slot_call view;
    dsd_app_slot_call_view(snapshot, slot, now_m, &view);
    if (plays_files) {
        dsd_app_slot_call_from_file(&view);
    }

    out.state = view.state;
    if (view.state != DSD_APP_CALL_LINE_ACTIVE && view.state != DSD_APP_CALL_LINE_ENDED) {
        return out;
    }

    out.tg_text = QString::fromUtf8(view.tg_text);
    out.tg_id = static_cast<qulonglong>(view.tg_id);
    out.hold_id = static_cast<qulonglong>(view.hold_id);
    out.skip_target = static_cast<qulonglong>(view.skip_target);
    out.lockout_target = static_cast<qulonglong>(view.lockout_target);
    out.skip_refusal = view.skip_refusal;
    out.lockout_refusal = view.lockout_refusal;
    out.src_text = QString::fromUtf8(view.src_text);
    out.tg_label = QString::fromUtf8(view.tg_label);
    out.src_label = QString::fromUtf8(view.src_label);
    out.protocol_label = QString::fromUtf8(view.protocol_label);
    out.kind = view.kind;
    out.name = QString::fromUtf8(view.name);
    out.channel = QString::fromUtf8(view.channel);
    out.enc = view.enc != 0U;
    out.emergency = view.emergency != 0U;
    out.priority = view.priority;
    if (out.enc) {
        out.enc_text = slot_enc_text(view);
    }
    out.seconds = static_cast<int>(view.elapsed_ms / 1000U);
    out.started_m = view.started_m;
    out.identityless = view.identityless != 0U;
    return out;
}

bool
MetricsModel::View::qualityEquals(const View& other) const {
    return quality.valid == other.quality.valid && fecEquals(quality.cc_fec, other.quality.cc_fec)
           && fecEquals(quality.voice_fec, other.quality.voice_fec) && fecEquals(quality.rs, other.quality.rs)
           && voiceEquals(quality.p1_voice, other.quality.p1_voice)
           && voiceEquals(quality.p2_voice[0], other.quality.p2_voice[0])
           && voiceEquals(quality.p2_voice[1], other.quality.p2_voice[1])
           && frameEquals(quality.last_frame[0], other.quality.last_frame[0])
           && frameEquals(quality.last_frame[1], other.quality.last_frame[1])
           && voiceEquals(voice_errs, other.voice_errs) && frameEquals(last_frame, other.last_frame);
}

bool
MetricsModel::SiteView::operator==(const SiteView& other) const {
    return std::tie(siteProtocol, p25NacValid, p25Nac, p25WacnValid, p25Wacn, p25SysIdValid, p25SysId, p25Rfss, p25Site,
                    p25LraValid, p25Lra, p25Phase2ParamsReady, p25Phase2Seed, p25Phase2SeedSet, dmrColorCode,
                    dmrSiteText, dmrRestLsn, dmrXptFreeLcn, nxdnRan, nxdnLocationCategory, nxdnSysCode, nxdnSiteCode,
                    edacsSiteText, edacsSystem, edacsArea, edacsCcLcn, dmrBrand, dmrT3Syscode, siteAccessCode,
                    tetraSiteMcc, tetraSiteMnc, tetraSiteLa, ccFreqHz, vcFreqHz, siteLine, siteConfirmed,
                    carrierIdentityTokens, carrierIdentityProtocol, carrierIdentityText, carrierIdentityLive,
                    dmrRasDetected, dmrRasUnverified, dmrRasNeedsRelaxed)
           == std::tie(other.siteProtocol, other.p25NacValid, other.p25Nac, other.p25WacnValid, other.p25Wacn,
                       other.p25SysIdValid, other.p25SysId, other.p25Rfss, other.p25Site, other.p25LraValid,
                       other.p25Lra, other.p25Phase2ParamsReady, other.p25Phase2Seed, other.p25Phase2SeedSet,
                       other.dmrColorCode, other.dmrSiteText, other.dmrRestLsn, other.dmrXptFreeLcn, other.nxdnRan,
                       other.nxdnLocationCategory, other.nxdnSysCode, other.nxdnSiteCode, other.edacsSiteText,
                       other.edacsSystem, other.edacsArea, other.edacsCcLcn, other.dmrBrand, other.dmrT3Syscode,
                       other.siteAccessCode, other.tetraSiteMcc, other.tetraSiteMnc, other.tetraSiteLa, other.ccFreqHz,
                       other.vcFreqHz, other.siteLine, other.siteConfirmed, other.carrierIdentityTokens,
                       other.carrierIdentityProtocol, other.carrierIdentityText, other.carrierIdentityLive,
                       other.dmrRasDetected, other.dmrRasUnverified, other.dmrRasNeedsRelaxed);
}

static bool
rxidHas(const dsd_received_identity& id, uint32_t part) {
    return (id.valid & part) != 0U;
}

/* The Phase 2 seed decoding runs on (p2_wacn/p2_sysid/p2_cc), whatever set it: configuration, never received
   identity. Ready under the terminal's zero/all-ones parameter gate. */
void
MetricsModel::fillPhase2Seed(SiteView& site, const dsd_state* snapshot) {
    const bool nac = snapshot->p2_cc > 0 && snapshot->p2_cc < 0xFFF;
    const bool wacn = snapshot->p2_wacn > 0 && snapshot->p2_wacn < 0xFFFFF;
    const bool sysid = snapshot->p2_sysid > 0 && snapshot->p2_sysid < 0xFFF;
    site.p25Phase2ParamsReady = nac && wacn && sysid;
    if (snapshot->p2_wacn != 0 || snapshot->p2_sysid != 0 || snapshot->p2_cc != 0) {
        site.p25Phase2Seed = QStringLiteral("%1.%2.%3")
                                 .arg(static_cast<qulonglong>(snapshot->p2_wacn & 0xFFFFFULL), 5, 16, QLatin1Char('0'))
                                 .arg(static_cast<qulonglong>(snapshot->p2_sysid & 0xFFFULL), 3, 16, QLatin1Char('0'))
                                 .arg(static_cast<qulonglong>(snapshot->p2_cc & 0xFFFULL), 3, 16, QLatin1Char('0'))
                                 .toUpper();
        site.p25Phase2SeedSet = snapshot->p2_hardset != 0U;
    }
}

/* The NAC, network, site and LRA this carrier sent: never the Phase 2 seed. */
void
MetricsModel::fillP25Site(SiteView& site, const dsd_received_identity& id) {
    site.p25NacValid = rxidHas(id, DSD_RXID_ACCESS);
    site.p25Nac = site.p25NacValid ? static_cast<int>(id.access) : 0;
    site.p25WacnValid = rxidHas(id, DSD_RXID_P25_WACN);
    site.p25Wacn = site.p25WacnValid ? static_cast<int>(id.p25_wacn) : 0;
    site.p25SysIdValid = rxidHas(id, DSD_RXID_P25_SYSID);
    site.p25SysId = site.p25SysIdValid ? static_cast<int>(id.p25_sysid) : 0;
    if (rxidHas(id, DSD_RXID_P25_SITE)) {
        site.p25Rfss = id.p25_rfss;
        site.p25Site = id.p25_site;
    }
    site.p25LraValid = rxidHas(id, DSD_RXID_P25_LRA);
    site.p25Lra = site.p25LraValid ? id.p25_lra : 0;
}

void
MetricsModel::fillDmrSite(SiteView& site, const dsd_received_identity& id) {
    site.dmrColorCode = rxidHas(id, DSD_RXID_ACCESS) ? static_cast<int>(id.access) : -1;
    if (rxidHas(id, DSD_RXID_DMR_SITE_TEXT)) {
        site.dmrSiteText = siteText(id.dmr_site_text);
    }
    site.dmrRestLsn = rxidHas(id, DSD_RXID_DMR_REST_LSN) ? static_cast<int>(id.dmr_rest_lsn) : 0;
    site.dmrXptFreeLcn = rxidHas(id, DSD_RXID_DMR_XPT_FREE_LCN) ? static_cast<int>(id.dmr_xpt_free_lcn) : -1;
    if (rxidHas(id, DSD_RXID_DMR_BRAND)) {
        site.dmrBrand = siteText(id.dmr_brand);
    }
    /* A Tier III site text names its system code itself, as the shared view's tokens do. */
    const bool syscode = rxidHas(id, DSD_RXID_DMR_T3_SYSCODE) && !rxidHas(id, DSD_RXID_DMR_SITE_TEXT);
    site.dmrT3Syscode = syscode ? static_cast<int>(id.dmr_t3_syscode) : -1;
}

/* Type-C: the RAN and a location ID. IDAS: the SCCH area, and its own site code and Type-D system ID, which no Type-C
   location category describes. */
void
MetricsModel::fillNxdnSite(SiteView& site, const dsd_received_identity& id, bool idas) {
    if (idas) {
        site.nxdnLocationCategory = QStringLiteral("Type-D");
        site.nxdnRan = rxidHas(id, DSD_RXID_NXDN_IDAS_AREA) ? static_cast<int>(id.nxdn_idas_area) : -1;
        if (rxidHas(id, DSD_RXID_NXDN_IDAS_SITE)) {
            site.nxdnSiteCode = id.nxdn_idas_site_code;
        } else if (rxidHas(id, DSD_RXID_NXDN_TYPED_SYSTEM)) {
            site.nxdnSiteCode = id.nxdn_typed_site;
        }
        site.nxdnSysCode = rxidHas(id, DSD_RXID_NXDN_TYPED_SYSTEM) ? static_cast<int>(id.nxdn_typed_sys) : 0;
        return;
    }
    static const char* const categories[] = {"Global", "Regional", "Local"};
    site.nxdnRan = rxidHas(id, DSD_RXID_ACCESS) ? static_cast<int>(id.access) : -1;
    if (rxidHas(id, DSD_RXID_NXDN_LOCATION)) {
        site.nxdnLocationCategory =
            id.nxdn_category < 3U ? QString::fromLatin1(categories[id.nxdn_category]) : QString();
        site.nxdnSysCode = static_cast<int>(id.nxdn_sys);
        site.nxdnSiteCode = id.nxdn_site;
    }
}

/* The network, the cell's colour code (the access code a trunk tune drops) and the location area. */
void
MetricsModel::fillTetraSite(SiteView& site, const dsd_received_identity& id) {
    site.siteAccessCode = rxidHas(id, DSD_RXID_ACCESS) ? static_cast<int>(id.access) : -1;
    if (rxidHas(id, DSD_RXID_TETRA_NET)) {
        site.tetraSiteMcc = id.tetra_mcc;
        site.tetraSiteMnc = id.tetra_mnc;
    }
    site.tetraSiteLa = rxidHas(id, DSD_RXID_TETRA_LA) ? static_cast<int>(id.tetra_la) : -1;
}

void
MetricsModel::fillEdacsSite(SiteView& site, const dsd_received_identity& id, const dsd_state* snapshot) {
    site.edacsSystem = rxidHas(id, DSD_RXID_EDACS_SYSTEM) ? static_cast<int>(id.edacs_system) : -1;
    site.edacsArea = rxidHas(id, DSD_RXID_EDACS_AREA) ? static_cast<int>(id.edacs_area) : -1;
    site.edacsCcLcn = rxidHas(id, DSD_RXID_EDACS_CC_LCN) ? static_cast<int>(id.edacs_cc_lcn) : -1;
    if (!rxidHas(id, DSD_RXID_EDACS_SITE)) {
        return;
    }
    site.edacsSiteText =
        QStringLiteral("SITE %1 [%2] · %3 · %4")
            .arg(id.edacs_site, 3, 10, QLatin1Char('0'))
            .arg(QStringLiteral("%1").arg(id.edacs_site, 2, 16, QLatin1Char('0')).toUpper())
            .arg(snapshot->ea_mode == 1 ? QStringLiteral("Extended Addressing") : QStringLiteral("Standard/Networked"))
            .arg(snapshot->esk_mask == 0xA0 ? QStringLiteral("ESK") : QStringLiteral("No ESK"));
}

/* The SiteSheet fields of the record's protocol family. */
void
MetricsModel::fillFamilySite(SiteView& site, uint8_t family, const dsd_state* snapshot) {
    const dsd_received_identity& id = snapshot->rx_id;
    switch (family) {
        case DSD_RXID_FAMILY_P25: fillP25Site(site, id); break;
        case DSD_RXID_FAMILY_DMR: fillDmrSite(site, id); break;
        case DSD_RXID_FAMILY_NXDN: fillNxdnSite(site, id, site.siteProtocol == QStringLiteral("IDAS")); break;
        case DSD_RXID_FAMILY_EDACS: fillEdacsSite(site, id, snapshot); break;
        case DSD_RXID_FAMILY_DPMR:
        case DSD_RXID_FAMILY_M17:
            /* An access code alone: the colour code or the CAN. */
            site.siteAccessCode = rxidHas(id, DSD_RXID_ACCESS) ? static_cast<int>(id.access) : -1;
            break;
        case DSD_RXID_FAMILY_TETRA: fillTetraSite(site, id); break;
        default: break;
    }
}

/* Everything here reads the received identity record (the shared view and its parts), never decoder state a seed, a
   preset, a control-channel anchor or another carrier wrote. There is no latch of its own: the record keeps the last
   heard values on the carrier (siteConfirmed false, carrierIdentityLive false) and is reset at every carrier
   boundary and trunk-scan target switch, so the next carrier shows only what it sent. */
void
MetricsModel::fillSiteView(View& next, const dsd_state* snapshot) {
    auto& site = next.site;
    site = SiteView{};
    fillPhase2Seed(site, snapshot);
    dsd_app_site_identity view;
    dsd_app_site_identity_view(snapshot, &view);
    if (view.protocol[0] == '\0') {
        return;
    }
    site.siteProtocol = QString::fromUtf8(view.protocol);
    fillFamilySite(site, view.family, snapshot);
    site.ccFreqHz = static_cast<double>(view.cc_freq_hz);
    site.vcFreqHz = qMax(0L, snapshot->trunk_vc_freq[0] != 0 ? snapshot->trunk_vc_freq[0] : snapshot->p25_vc_freq[0]);
    char text[512];
    if (dsd_app_site_identity_format(&view, DSD_APP_SITE_IDENTITY_FULL, 1, text, sizeof text) > 0U) {
        site.siteLine = QString::fromUtf8(text);
    }
    site.siteConfirmed = view.live != 0U && !site.siteLine.isEmpty();
    for (size_t i = 0; i < view.token_count && i < DSD_APP_SITE_IDENTITY_MAX_TOKENS; ++i) {
        if (view.tokens[i].compact != 0U) {
            site.carrierIdentityTokens << QString::fromUtf8(view.tokens[i].text);
        }
    }
    site.carrierIdentityProtocol = site.siteProtocol;
    site.carrierIdentityText = site.siteLine;
    site.carrierIdentityLive = site.siteConfirmed;
}

/* DMR RAS and the Relaxed CRC policy from the views the terminal reads (dmr_ras_view.h over crc_policy_view.h), so the
   site sheet's RAS hint and the Settings switch say what the terminal header and menu row say. */
void
MetricsModel::fillCrcPolicy(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_dmr_ras ras;
    dsd_app_dmr_ras_view(opts_snapshot, snapshot, &ras);
    next.site.dmrRasDetected = ras.detected != 0U;
    next.site.dmrRasUnverified = ras.unverified != 0U;
    next.site.dmrRasNeedsRelaxed = ras.needs_relaxed != 0U;
    next.relaxed_crc_configured = ras.crc.configured != 0U;
    next.relaxed_crc_effective = ras.crc.effective != 0U;
    next.relaxed_crc_row_override = ras.crc.row_override != 0U;
}

MetricsModel::MetricsModel(QObject* parent) : QObject(parent) {
    /* The tone policy is configuration, so it reads as configured ("off" before the first
       frame) too; the app-control view owns that text. */
    dsd_app_rx_tone policy;
    (void)dsd_app_rx_tone_view(nullptr, nullptr, 0.0, &policy);
    m_view.rx_tone_configured_text = QString::fromUtf8(policy.configured_text);
    m_messageTimer.setSingleShot(true);
    connect(&m_messageTimer, &QTimer::timeout, this, [this]() {
        View next = m_view;
        next.ui_message.clear();
        publish(next);
    });
}

MetricsModel::~MetricsModel() = default;

bool
MetricsModel::View::operator==(const View& other) const {
    return site == other.site && qualityEquals(other) && tunerEquals(other) && slotCallsEqual(other)
           && controlEquals(other) && scanReadingsEqual(other) && rxToneEquals(other)
           && rx_tone_configured_text == other.rx_tone_configured_text && toneFilterEquals(other)
           && toneFilterSettingEquals(other) && tetraEquals(other) && ui_message == other.ui_message
           && ui_message_seq == other.ui_message_seq && input_level == other.input_level;
}

void
MetricsModel::publish(const View& next) {
    if (next == m_view) {
        return;
    }
    const bool siteMoved = !(next.site == m_view.site);
    const bool qualityMoved = !next.qualityEquals(m_view);
    const bool tunerMoved = !next.tunerEquals(m_view);
    const bool slot1Moved = !(next.slot_call[0] == m_view.slot_call[0]);
    const bool slot2Moved = !(next.slot_call[1] == m_view.slot_call[1]);
    const bool leadMoved = next.lead_slot != m_view.lead_slot;
    const bool twoSlotMoved = next.two_slot_carrier != m_view.two_slot_carrier;
    const bool callBusyMoved = next.call_busy != m_view.call_busy;
    const bool controlMoved = !next.controlEquals(m_view);
    const bool scanTimingMoved = !next.scanTimingEquals(m_view);
    const bool scanAvoidsMoved = !next.scanAvoidsEquals(m_view);
    const bool rxToneMoved = !next.rxToneEquals(m_view);
    const bool rxToneConfiguredMoved = next.rx_tone_configured_text != m_view.rx_tone_configured_text;
    const bool toneFilterMoved = !next.toneFilterEquals(m_view);
    const bool toneFilterSettingMoved = !next.toneFilterSettingEquals(m_view);
    const bool tetraMoved = !next.tetraEquals(m_view);
    const bool messageMoved = next.ui_message != m_view.ui_message;
    const bool messageSeqMoved = next.ui_message_seq != m_view.ui_message_seq;
    const bool inputLevelMoved = next.input_level != m_view.input_level;
    m_view = next;
    if (siteMoved) {
        Q_EMIT siteChanged();
    }
    if (qualityMoved) {
        Q_EMIT qualityChanged();
    }
    if (tunerMoved) {
        Q_EMIT tunerChanged();
    }
    if (slot1Moved) {
        Q_EMIT slot1Changed();
    }
    if (slot2Moved) {
        Q_EMIT slot2Changed();
    }
    if (slot1Moved || slot2Moved || leadMoved) {
        Q_EMIT leadSlotChanged();
    }
    if (twoSlotMoved) {
        Q_EMIT twoSlotCarrierChanged();
    }
    if (callBusyMoved) {
        Q_EMIT callBusyChanged();
    }
    if (controlMoved) {
        Q_EMIT controlChanged();
    }
    emitScanSignals(scanTimingMoved, scanAvoidsMoved);
    emitRxToneSignals(rxToneMoved, rxToneConfiguredMoved, toneFilterMoved, toneFilterSettingMoved);
    if (tetraMoved) {
        Q_EMIT tetraChanged();
    }
    if (inputLevelMoved) {
        Q_EMIT inputLevelChanged();
    }
    emitMessageSignals(messageMoved, messageSeqMoved);
}

/* The text first, so a screen that reads it when the count moves reads the new one. */
void
MetricsModel::emitMessageSignals(bool text, bool seq) {
    if (text) {
        Q_EMIT uiMessageChanged();
    }
    if (seq) {
        Q_EMIT uiMessageSeqChanged();
    }
}

void
MetricsModel::emitScanSignals(bool timing, bool avoids) {
    if (timing) {
        Q_EMIT scanTimingChanged();
    }
    if (avoids) {
        Q_EMIT scanAvoidsChanged();
    }
}

/* The received tone, the policy, its verdict and the editor's setting each have their own signal: none of them
   announces another (#527). */
void
MetricsModel::emitRxToneSignals(bool received, bool configured, bool verdict, bool setting) {
    if (received) {
        Q_EMIT rxToneChanged();
    }
    if (configured) {
        Q_EMIT rxToneConfiguredTextChanged();
    }
    if (verdict) {
        Q_EMIT toneFilterChanged();
    }
    if (setting) {
        Q_EMIT toneFilterSettingChanged();
    }
}

void
MetricsModel::resetTargetLatches() {
    m_messageTimer.stop();
    /* The latch is per-session state, not part of the published frame: a stopped
     * session that starts again on the same frequency must not inherit the old
     * session's answer to "is there anything here", nor a new scan target the old
     * target's. */
    dsd_app_shown_sync_reset(&m_shown_sync);
}

void
MetricsModel::clear() {
    resetTargetLatches();
    View cleared;
    /* The configured tone policy is not session state: stopping leaves it as configured, for the text and the
       editor. */
    cleared.rx_tone_configured_text = m_view.rx_tone_configured_text;
    cleared.tone_filter_configured_mode = m_view.tone_filter_configured_mode;
    cleared.tone_filter_configured_list = m_view.tone_filter_configured_list;
    /* The avoid list goes with the session that had it; the next session's first refresh builds its own. */
    m_scanAvoidModel.clear();
    m_scanAvoidsBuilt = false;
    m_scanListModel.clear();
    m_scanEntryKey = dsd_app_scan_entry_summary{};
    m_scanTargetEligible.clear();
    m_inputLevel.reset();
    publish(cleared);
}

void
MetricsModel::setChannelNames(const QVariantMap& names) {
    m_channelNames.clear();
    for (auto it = names.constBegin(); it != names.constEnd(); ++it) {
        const QString name = it.value().toString();
        if (!it.key().isEmpty() && !name.isEmpty()) {
            m_channelNames.insert(it.key(), name);
        }
    }
    /* The avoid list names its trunk-scan targets by these too: label it again at the next refresh. */
    m_scanAvoidsBuilt = false;
}

/**
 * @brief Fill in what the decoder is doing and what it is set to.
 *
 * The settings are read from the options snapshot rather than remembered from the
 * last command, because a command can be refused and, on Android, the service
 * that owns them outlives this process.
 */
/* Issue #940: the capture the snapshot asks for; the decoder clears the request when it ends the capture early. */
void
MetricsModel::fillIqCapture(View& next, const dsd_opts* opts_snapshot) {
    next.iq_capture_active = opts_snapshot->iq_capture_requested != 0;
    next.iq_capture_max_bytes = static_cast<qint64>(std::min<uint64_t>(
        opts_snapshot->iq_capture_max_bytes, static_cast<uint64_t>(std::numeric_limits<qint64>::max())));
    // The path stays when the decoder ends the capture inside the session: it says which session's snapshot this is.
    next.iq_capture_path = QString::fromUtf8(
        opts_snapshot->iq_capture_path,
        static_cast<qsizetype>(strnlen(opts_snapshot->iq_capture_path, sizeof opts_snapshot->iq_capture_path)));
}

void
MetricsModel::fillListeningControlView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    fillIqCapture(next, opts_snapshot);
    next.audio_muted = opts_snapshot->audio_out == 0;
    next.held_tg = static_cast<qulonglong>(snapshot->tg_hold);
    next.enc_lockout_count = dsd_enc_lockout_active_count(snapshot);
    const dsd_ui_dmr_t3_view* t3 = dsd_app_dmr_t3_view(snapshot);
    const bool t3_present = t3 != nullptr && t3->present != 0U;
    /* A carrier that names another system (another DMR trunking system, or another protocol's) has that system's
       channel map, and a session a live mode change left without DMR reads no Tier III channel: no Tier III Channels
       route opens there, the saved system's channels file included. */
    const bool t3_here = t3_present && t3->other_system_here == 0U && t3->dmr_decoding != 0U;
    next.no_freq_count = t3_here ? static_cast<int>(dsd_app_dmr_t3_view_missing_shown(t3)) : 0;
    /* The saved system's channels file applied to this session: the engine leaves the path set when it skipped the
       file (a trunk scan, a session that does not decode DMR), so the path alone says nothing. */
    const bool saved_channels = t3_here && t3->overrides_applied != 0U;
    next.dmr_tier3 = t3_here && (t3->tier3 != 0U || saved_channels);
    next.dmr_user_channels = t3_here && t3->overlay_count > 0U;
    next.persist_tg_lockouts = opts_snapshot->persist_tg_lockouts != 0;
    next.temporary_tg_avoid_count = dsd_tg_policy_session_avoid_count(snapshot, 0, UINT32_MAX);
    next.call_skip_count = dsd_tg_policy_call_skip_count(snapshot, dsd_decode_now_mono_s());
    uint64_t tg_context = 0;
    dsd_tg_policy_table_version(snapshot, &tg_context, nullptr);
    next.tg_policy_context = QString::number(tg_context);
}

/*
 * Scan hold (#380) reads whichever rotation owns the tuner: the coordinator's
 * publication under --trunk-scan, the scan-list flags under -Y. Plain trunking is not
 * a rotation, so the controls have nothing to act on and the gate stays false.
 *
 * Which scan the session has, and whether it runs or the operator paused it (issue #671),
 * is the app-control scan-state view's answer, the one the terminal and the API read: a
 * paused --trunk-scan keeps trunk_scan_enabled (its configured setting), so reading that
 * flag here would keep the tuner gate, the scan controls and the target live through the
 * pause. Only a running scan owns the tuner or has a target on air; a paused one keeps its
 * list, so its size is still published for the paused header.
 */
void
MetricsModel::fillScanControlView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_scan_state_view scan{};
    (void)dsd_app_scan_state_view_get(opts_snapshot, snapshot, &scan);
    const bool trunk_scan = scan.kind == DSD_APP_SCAN_KIND_TRUNK;
    const bool running = scan.running != 0U;
    /* MBE playback trunks, scans and holds nothing, whatever the options configure. */
    const bool plays_files = dsd_app_input_plays_files(opts_snapshot) != 0;
    next.trunking_enabled = dsd_app_input_trunking(opts_snapshot) != 0;
    next.scanner_mode = !plays_files && opts_snapshot->scanner_mode != 0;
    next.scan_kind = scan.kind;
    next.scan_paused = scan.paused != 0U;
    /* A -Y resume waiting on its row's tune reads paused until it lands; asking again changes nothing. */
    next.scan_resumable = next.scan_paused && scan.resume_pending == 0U;
    next.operator_tuned = scan.operator_tuned != 0U;
    next.scan_entry_count = scan.target_count;
    if (trunk_scan) {
        if (running) {
            next.scan_target_id = QString::fromUtf8(snapshot->trunk_scan_active_id);
            next.scan_target_label = QString::fromUtf8(snapshot->trunk_scan_active_label);
            next.scan_target_ordinal = snapshot->trunk_scan_active_ordinal;
        }
        next.scan_target_count = snapshot->trunk_scan_target_count;
    }
    next.scan_rotation_active = running;
    /* Scanner mode counts alongside trunking: it owns the tuner too, stepping the channel map once the hangtime
     * expires. A running trunk scan is a third owner even though it has no reading of its own: it steps targets from
     * the engine loop, so an affordance gated only on the other two offers a tune the scan then undoes. */
    next.tuner_controlled = next.trunking_enabled || next.scanner_mode || running;
    next.scan_hold = !plays_files && (trunk_scan ? (snapshot->trunk_scan_hold != 0) : (snapshot->lcn_scan_hold != 0));
    /* Issue #644: the view's mark of a hold a frequency entry set, read with the hold it marks, as the API reads it. */
    next.scan_entry_hold = next.scan_hold && scan.entry_hold != 0U;
    next.scan_target_avoided = trunk_scan && running && snapshot->trunk_scan_active_avoided != 0;
}

/**
 * @brief Why the rotation is staying on the row on air, and how long is left (#508).
 *
 * Every decision behind the row -- the phrase, whether a window is counting down,
 * which of the dwell/hold/hang budgets is worth printing -- is made once in
 * app-control, from a publication whose deadlines the decoder owns. A frontend only
 * copies and formats, so this panel, the terminal row and Android cannot drift apart
 * on what "suspended" means or on when a trunked row may show a conventional hold.
 *
 * The withheld budgets are zeroed rather than carried: QML gates each group on its
 * own reading being positive, so a value the view declined to show must not arrive
 * as a number the row could print.
 */
void
MetricsModel::fillScanTimingView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot,
                                 double now_m) const {
    dsd_app_scan_timing view;
    if (dsd_app_scan_timing_view(opts_snapshot, snapshot, now_m, &view) != 1) {
        return;
    }
    next.scan_timing_visible = view.active != 0U;
    next.scan_stay_reason = view.reason;
    /* A static English label out of a fixed set, translated at run time. lupdate
     * cannot extract through the pointer; the set is small enough that a catalogue
     * lists it beside the terminal's own wording rather than duplicating it here. */
    next.scan_stay_phrase = view.phrase != nullptr ? tr(view.phrase) : QString();
    next.scan_timer_live = view.timer_live != 0U;
    /* Tenths, truncated: see scanTimerRemainingDs(). */
    next.scan_timer_remaining_ds = static_cast<int>(view.remaining_ms / 100U);
    next.scan_timer_span_ms = view.span_ms;
    next.scan_dwell_ms = view.show_dwell != 0U ? static_cast<int>(view.dwell_ms) : 0;
    next.scan_dwell_state = view.dwell_state;
    next.scan_hold_ms = view.show_hold != 0U ? static_cast<int>(view.hold_ms) : 0;
    next.scan_hang_ms = view.show_hang != 0U ? view.hang_ms : 0U;
    /* The cap on the whole visit (#507), withheld the same way when none applies. */
    next.scan_visit_ms = view.show_visit != 0U ? static_cast<int>(view.visit_ms) : 0;
    next.scan_visit_live = view.visit_live != 0U;
    next.scan_visit_remaining_ds = static_cast<int>(view.visit_remaining_ms / 100U);
    /* #834: the phrase above already carries the status; the sentence is the full reason, for a screen reader. */
    next.scan_quiet.status = view.quiet_status;
    next.scan_quiet.reason = view.quiet_reason;
    next.scan_quiet.text = view.quiet_text != nullptr ? tr(view.quiet_text) : QString();
}

/**
 * @brief The TETRA rows: the shared app-control view's text, as the terminal's Call Info lines read it.
 *
 * Read from the held snapshot's publication alone, never from the decoder's TETRA state. The view decides when the
 * rows show (the TETRA preset, once a block has decoded) and spells every value; only the row labels are translated,
 * in QML.
 */
void
MetricsModel::fillTetraView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_tetra view;
    if (dsd_app_tetra_view(opts_snapshot, snapshot, 0U, &view) != 1) {
        return;
    }
    next.tetra_visible = true;
    next.tetra_mode_text = QString::fromUtf8(view.mode_text);
    next.tetra_encrypted = view.encrypted != 0U;
    next.tetra_network_text = QString::fromUtf8(view.network_text);
    next.tetra_security_text = QString::fromUtf8(view.security_text);
    next.tetra_trunk_text = QString::fromUtf8(view.trunk_text);
    next.tetra_on_traffic = view.on_traffic != 0U;
    next.tetra_control_text = QString::fromUtf8(view.control_text);
    next.tetra_traffic_text = QString::fromUtf8(view.traffic_text);
    next.tetra_mm_status_text = QString::fromUtf8(view.mm_status_text);
    next.tetra_codec_text = QString::fromUtf8(view.codec_text);
    next.tetra_codec_fault = view.codec_fault != 0U;
}

/**
 * @brief The received sub-audible tone or code, and the configured policy beside it (#522, #523).
 *
 * The phrase and the visibility rule are app-control's (rx_tone_view), shared with the
 * terminal. Only the words are translated here; a tone or code is a value and stays as the
 * view wrote it ("CTCSS 100.0 Hz", "DCS D023N / D047I"). The configured text comes from its
 * own field of the view and nothing received is ever copied into it. @p now_m is real monotonic
 * seconds (dsd_realtime_mono_s()), which ages the publication of an input that has gone quiet
 * against the real-time deadline the tap stamped.
 */
void
MetricsModel::fillRxToneView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m) const {
    dsd_app_rx_tone view;
    const int shown = dsd_app_rx_tone_view(opts_snapshot, snapshot, now_m, &view);
    next.rx_tone_configured_text = QString::fromUtf8(view.configured_text);
    fillToneFilterView(next, view.policy_visible != 0U, view.gate, view.gate_no_tone != 0U);
    next.tone_filter_editable = view.policy_editable != 0U;
    fillToneFilterSetting(next, opts_snapshot, snapshot);
    if (shown != 1) {
        return;
    }
    next.rx_tone_visible = view.visible != 0U;
    next.rx_tone_status = view.status;
    next.rx_tone_kind = view.kind;
    next.rx_tone_tenths_hz = view.ctcss_tenths_hz;
    next.rx_tone_dcs_code = view.dcs_code;
    next.rx_tone_dcs_inverted = view.dcs_inverted != 0U;
    next.rx_tone_dcs_alias_code = view.dcs_alias_code;
    next.rx_tone_dcs_alias_inverted = view.dcs_alias_inverted != 0U;
    next.rx_tone_carrier = view.carrier_open != 0U;
    switch (view.status) {
        case DSD_APP_RX_TONE_DETECTING: next.rx_tone_text = tr("detecting"); break;
        case DSD_APP_RX_TONE_NONE: next.rx_tone_text = tr("none"); break;
        default: next.rx_tone_text = QString::fromUtf8(view.text); break;
    }
}

/**
 * @brief The tone policy's row (#527): whether it is on screen, and its verdict on the carrier on air in translated
 * words. The policy text itself is the configured reading above; neither is ever derived from the received tone.
 */
void
MetricsModel::fillToneFilterView(View& next, bool visible, int gate, bool no_tone) {
    next.tone_filter_visible = visible;
    next.tone_filter_gate = gate;
    switch (gate) {
        case DSD_ANALOG_TONE_GATE_PENDING: next.tone_filter_status_text = tr("muted: checking tone"); break;
        case DSD_ANALOG_TONE_GATE_ALLOWED: next.tone_filter_status_text = tr("passing"); break;
        case DSD_ANALOG_TONE_GATE_REJECTED:
            next.tone_filter_status_text = no_tone ? tr("muted: no tone") : tr("muted: not allowed");
            break;
        default: next.tone_filter_status_text.clear(); break;
    }
}

/**
 * @brief What the live tone-filter editor (#527) opens on: the configured policy from app-control
 * (dsd_app_tone_filter_setting_get()), never a scan row's own, and whether a row's own shadows an edit.
 */
void
MetricsModel::fillToneFilterSetting(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_tone_filter_setting setting;
    if (dsd_app_tone_filter_setting_get(opts_snapshot, snapshot, &setting) != 0) {
        return;
    }
    next.tone_filter_configured_mode = setting.mode;
    next.tone_filter_configured_list = QString::fromUtf8(setting.list);
    next.tone_filter_row_override = setting.row_override != 0U;
}

namespace {
bool
direct_keys_present(const dsd_state* state) {
    return dsd_key_basic_present(state) || dsd_key_scalar_present(state, 0) || dsd_key_scalar_present(state, 1)
           || dsd_key_hytera_present(state) || state->aes_key_loaded[0] || state->aes_key_loaded[1];
}

/* The talkgroup a group call's block label judges: the one its audio follows. A P25 call on a patch's supergroup takes
   the patch's keep-or-resolve media target (dsd_p25_patch_media_target(), as the audio gate does), so the label never
   reads blocked while a listened member plays; any other call its @p effective target. */
uint32_t
block_label_group_target(const dsd_call_snapshot& call, uint32_t effective, const dsd_opts* opts,
                         const dsd_state* state) {
    if (!DSD_SYNC_IS_P25(call.protocol) || call.ota_target_id == 0U || call.ota_target_id > UINT32_MAX) {
        return effective;
    }
    return dsd_p25_patch_media_target(opts, state, static_cast<uint32_t>(call.ota_target_id),
                                      static_cast<uint32_t>(call.policy_target_id),
                                      static_cast<uint32_t>(call.ota_source_id));
}

struct DecryptionView {
    const dsd_call_snapshot& call;
    const dsd_call_key_selection& selected;
    const dsd_opts* opts;
    const dsd_state* state;
    const CallKeyView key;
    /* The -9 Kenwood scrambler key decrypts the call, as its LC's record says (issue #995): no keyring choice describes
       it; vendorCurrent: under the key generation the verdict was recorded with. */
    const bool vendorKey, vendorCurrent;
    const KeyChoice choice;
    /* current: the recorded key choice describes the call (call_key_choice()); stale: it is one to reevaluate;
       placeholder: a choice for a call that named no key ID, ignored. */
    bool current, stale, placeholder, encrypted, dmr;

    DecryptionView(const dsd_call_snapshot& c, const dsd_opts* o, const dsd_state* s)
        : call(c), selected(c.key_selection), opts(o), state(s), key(call_key_view(c)),
          vendorKey(c.vendor_key == DSD_CALL_VENDOR_KEY_KENWOOD_SCRAMBLER && c.crypto == DSD_CALL_CRYPTO_DECRYPTABLE),
          vendorCurrent(vendorKey && c.vendor_key_epoch == s->enc_lockout_key_epoch),
          choice(call_key_choice(c, key, s->enc_lockout_key_epoch)),
          current(!vendorKey && choice == KeyChoice::Applies), stale(!vendorKey && choice == KeyChoice::Stale),
          placeholder(!vendorKey && choice == KeyChoice::Placeholder), encrypted(key.encrypted), dmr(key.dmr) {}

    /* A current choice by the received key ID, labelled by what named that key ID. */
    QString
    signaledSource() const {
        if (call.kid_evidence == DSD_CALL_KID_EVIDENCE_DERIVED) {
            return QStringLiteral("Derived key index");
        }
        if (call.kid_evidence == DSD_CALL_KID_EVIDENCE_METADATA) {
            return QStringLiteral("Key ID from the recording");
        }
        return QStringLiteral("Received key ID");
    }

    QString
    source() const {
        if (vendorKey) {
            return QStringLiteral("Kenwood scrambler key (-9)");
        }
        if (current && selected.source == DSD_CALL_KEY_SIGNALED) {
            return signaledSource();
        }
        if (placeholder) {
            return QStringLiteral("No key ID received");
        }
        // A recording's key ID decrypts its call by that ID with no key choice recorded (SDRTrunk playback).
        if (!current && key.hasKeyId && call.kid_evidence == DSD_CALL_KID_EVIDENCE_METADATA) {
            return QStringLiteral("Key ID from the recording");
        }
        const QStringList sources{QStringLiteral("Source not reported"), QStringLiteral("Direct key override"),
                                  QStringLiteral("Received key ID"),     QStringLiteral("Talkgroup override"),
                                  QStringLiteral("Destination lookup"),  QStringLiteral("Default / existing material")};
        const QString source = current && selected.source < sources.size() ? sources[selected.source]
                               : state->keyloader ? QStringLiteral("Automatic key collection")
                                                  : QStringLiteral("Direct / existing material");
        return source;
    }

    /* What the keys can do is not known until the call's next evaluation: a choice to reevaluate; a classification a
       retired vendor key verdict left (dsd_call_snapshot::crypto_reevaluate); a key ID the call now names under another
       algorithm than the one its classification was judged for (a late-entry identifier), with or without a choice; a
       placeholder's choice made under an earlier key generation. */
    bool
    awaitsReevaluation() const {
        const bool cipher_superseded = key.hasKeyId && call.evidence_alg != 0U && call.evidence_alg != call.algid;
        const bool placeholder_stale = placeholder && selected.key_epoch != state->enc_lockout_key_epoch;
        // The reevaluation mark stands until a crypto update or a key choice clears it, a choice recorded before it too.
        return stale || call.crypto_reevaluate != 0U || (!current && (cipher_superseded || placeholder_stale));
    }

    QString
    availability() const {
        if (call.crypto == DSD_CALL_CRYPTO_CLEAR) {
            return QStringLiteral("No decryption needed");
        }
        if (vendorKey) {
            return vendorCurrent ? QStringLiteral("Key material available")
                                 : QStringLiteral("Waiting for key reevaluation");
        }
        if (awaitsReevaluation()) {
            return QStringLiteral("Waiting for key reevaluation");
        }
        if (current && selected.available >= 0) {
            return selected.available == 1 ? QStringLiteral("Key material available")
                                           : QStringLiteral("No usable key material");
        }
        return call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE ? QStringLiteral("Key material available")
                                                          : QStringLiteral("Key availability not yet known");
    }

    QString
    fallback() const {
        QString fallback;
        if (current && selected.fallback == DSD_CALL_KEY_FALLBACK_MAPPED_MISSING) {
            fallback = key.hasKeyId ? QStringLiteral("Mapped key is absent; using the call's key ID.")
                                    : QStringLiteral("Mapped key is absent.");
        }
        if (current && selected.fallback == DSD_CALL_KEY_FALLBACK_MAPPED_INCOMPATIBLE) {
            fallback = key.hasKeyId ? QStringLiteral("Mapped material is incompatible; using the call's key ID.")
                                    : QStringLiteral("Mapped material is incompatible.");
        }
        if (current && selected.fallback == DSD_CALL_KEY_FALLBACK_UNKNOWN_ALGORITHM) {
            fallback = QStringLiteral("This algorithm does not use the standard keyring mapping.");
        }
        return fallback;
    }

    // The target the policy judges, as the audio gate takes it (dsd_audio_call_target()): the call's policy target, or
    // the over-the-air one while nothing resolved another.
    uint64_t
    effectiveTarget() const {
        return call.policy_target_id != 0U ? call.policy_target_id : call.ota_target_id;
    }

    // The policy's decision on a voice call whose target is known, or left out of the file it plays from, as its
    // protocol's gates judge it.
    dsd_tg_policy_decision
    blockPolicy() const {
        dsd_tg_policy_decision policy = {};
        const int needs_key = encrypted && call.crypto != DSD_CALL_CRYPTO_DECRYPTABLE;
        if (call.kind == DSD_CALL_KIND_PRIVATE_VOICE) {
            dsd_tg_policy_evaluate_private_call(opts, state, static_cast<uint32_t>(call.ota_source_id),
                                                static_cast<uint32_t>(effectiveTarget()), needs_key, 0, &policy);
        } else if (dsd_call_snapshot_played_target_left_out(&call)) {
            dsd_tg_policy_evaluate_unlisted_group_call(opts, state, static_cast<uint32_t>(call.ota_source_id),
                                                       needs_key, 0, &policy);
        } else {
            const uint32_t target =
                block_label_group_target(call, static_cast<uint32_t>(effectiveTarget()), opts, state);
            dsd_tg_policy_evaluate_group_call(opts, state, target, static_cast<uint32_t>(call.ota_source_id), needs_key,
                                              0, &policy);
            if (call.ota_target_id <= UINT32_MAX) {
                // A patched call also carries its supergroup's own final blocks.
                (void)dsd_tg_policy_apply_ota_final_blocks(opts, state, static_cast<uint32_t>(call.ota_target_id),
                                                           target, static_cast<uint32_t>(call.ota_source_id), &policy);
            }
        }
        if (dsd_call_snapshot_is_edacs_all_call(&call)) {
            // It names no talkgroup (issue #1009): judged on group 0, and the allow list does not refuse it.
            dsd_tg_policy_lift_allow_list(&policy);
        }
        if (dsd_call_snapshot_source_zero_checked(&call)) {
            // Its source was checked as the literal 0 (issue #1036): the radio list's exact 0 row judges it.
            (void)dsd_tg_policy_apply_checked_zero_source(state, &policy);
        }
        return policy;
    }

    QString
    block() const {
        // A played recording's missing target is no longer to be decoded, so its call is judged as the gates judge it,
        // a YSF one's too, which is of no kind but voice.
        const bool target_left_out = dsd_call_snapshot_played_target_left_out(&call) != 0;
        if (call.kind != DSD_CALL_KIND_GROUP_VOICE && call.kind != DSD_CALL_KIND_PRIVATE_VOICE && !target_left_out) {
            return QString();
        }
        uint32_t reasons = 0U;
        if ((dsd_call_snapshot_target_is_known(&call) || target_left_out) && effectiveTarget() <= UINT32_MAX
            && call.ota_source_id <= UINT32_MAX) {
            reasons = blockPolicy().block_reasons;
        } else if (sourceBlocked()) {
            // Its target is not known yet, but its radio is: the radio list's block applies once the radio is known.
            reasons = DSD_TG_POLICY_BLOCK_SOURCE;
        }
        return reasons != 0U ? QString::fromUtf8(dsd_tg_policy_block_reason_label(reasons)) : QString();
    }

    // Whether the radio list blocks the call's known source: a radio by its row, a source checked as the literal 0
    // (issue #1036) by the exact 0 row.
    bool
    sourceBlocked() const {
        if (dsd_call_snapshot_source_zero_checked(&call)) {
            return dsd_tg_policy_checked_zero_source_blocked(state) != 0;
        }
        return call.ota_source_id > 0 && call.ota_source_id <= UINT32_MAX
               && dsd_tg_policy_radio_blocked(state, static_cast<uint32_t>(call.ota_source_id));
    }

    QString
    materialKind() const {
        return key.materialKind;
    }

    /* The key ID the call's own messages named (call_key_view()): never the decoder's working value, and never a
       destination lookup's number, which is the effective ID. */
    QString
    kid() const {
        return key.keyId;
    }

    /* The key the current choice used (a placeholder's choice is none: call_key_choice()). */
    QString
    effective() const {
        const QString effective =
            current && selected.effective_id >= 0
                    && (selected.source == DSD_CALL_KEY_DESTINATION || !dmr || selected.effective_id <= 255)
                ? QString::number(selected.effective_id, selected.source == DSD_CALL_KEY_DESTINATION ? 10 : 16)
                      .toUpper()
                : QString();
        return effective;
    }

    QString
    protocol() const {
        return key.protocol;
    }

    QString
    status() const {
        if (call.crypto == DSD_CALL_CRYPTO_CLEAR) {
            return QStringLiteral("Unencrypted");
        }
        if (call.crypto == DSD_CALL_CRYPTO_UNKNOWN) {
            return QStringLiteral("Unknown / waiting for signaling");
        }
        return QStringLiteral("Encrypted");
    }
};
} // namespace

static QVariantList
decryption_slot_views(const dsd_opts* opts, const dsd_state* state) {
    QVariantList result;
    for (uint8_t slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; ++slot) {
        dsd_call_snapshot call = {};
        // A call the receive policy withholds is on no display, as its call line reads idle.
        if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase == DSD_CALL_PHASE_IDLE
            || dsd_app_call_withheld(&call) != 0) {
            continue;
        }
        const DecryptionView view(call, opts, state);
        result.append(QVariantMap{{"slot", slot + 1},
                                  {"status", view.status()},
                                  {"protocol", view.protocol()},
                                  {"lastObserved", call.phase == DSD_CALL_PHASE_ENDED},
                                  {"algorithm", view.key.algorithmInUse},
                                  {"keyId", view.kid()},
                                  {"effectiveId", view.effective()},
                                  {"source", view.source()},
                                  {"availability", view.availability()},
                                  {"fallback", view.fallback()},
                                  {"blockReason", view.block()},
                                  {"materialKind", view.materialKind()},
                                  {"targetId", QString::number(call.ota_target_id)},
                                  {"group", call.kind == DSD_CALL_KIND_GROUP_VOICE},
                                  {"privateCall", call.kind == DSD_CALL_KIND_PRIVATE_VOICE},
                                  {"dmr", view.dmr},
                                  {"profileRef", call_key_profile_ref(call, view.choice, state->key_profile_ref)}});
    }
    return result;
}

void
MetricsModel::fillDecoderView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m) {
    next.played_input = dsd_opts_input_is_live(opts_snapshot) == 0;
    const auto* configured = dsd_scan_mode_configured_view(snapshot);
    next.configured_force = configured ? configured->force_key : snapshot->M;
    next.effective_force = snapshot->M;
    next.key_profile_ref = QString::fromUtf8(snapshot->key_profile_ref);
    next.key_epoch = snapshot->enc_lockout_key_epoch;
    next.automatic_keys = snapshot->keyloader == 1;
    // Presence flags include valid zero-valued direct keys. Automatic slot
    // activation also sets these flags, but does not constitute an override.
    next.direct_keys = !next.automatic_keys && direct_keys_present(snapshot);
    next.decryption_slots = decryption_slot_views(opts_snapshot, snapshot);
    next.scan_mode = QString::fromLatin1(dsd_scan_mode_name(dsd_scan_mode_active(snapshot)));
    next.decode_mode = static_cast<int>(dsd_scan_mode_configured_preset(opts_snapshot, snapshot));

    /* Held for a moment after the last live sync, rather than latched until
     * something explicitly clears it.
     *
     * A hold is needed at all because sync comes and goes between the 250 ms
     * polls, so an instantaneous reading flickers. But it has to expire on its
     * own: the first version cleared the latch on a retune or a decode-mode
     * change, and any such one-shot reset is a race against whatever the poll
     * happens to read on that same frame -- observed as the strip still naming
     * P25 minutes after being told to decode DMR, with no P25 sync in the log at
     * all. Decay answers the question the reader is actually asking ("is it
     * locked now") and cannot get stuck on an answer to a question they stopped
     * asking. lastsynctype is deliberately not consulted: it holds the previous
     * lock until the engine's no-carrier path gets round to clearing it. */
    const int plays_files = dsd_app_input_plays_files(opts_snapshot);
    dsd_app_shown_sync_update(&m_shown_sync, snapshot->synctype, plays_files, now_m);
    next.synced_here = m_shown_sync.type != DSD_SYNC_NONE;
    if (next.synced_here) {
        next.sync_label = QString::fromUtf8(dsd_synctype_to_string(m_shown_sync.type));
    }
    /* Rides the same decayed reading as synced_here rather than the raw snapshot:
     * a control offered on one frame of sync and withdrawn on the next would
     * flicker under the finger. A file being played is no system to follow. */
    next.trunkable_sync = next.synced_here && plays_files == 0 && DSD_SYNC_IS_TRUNKABLE(m_shown_sync.type);
    /* Three states, not two: GFSK is what the DMR and EDACS/ProVoice presets
     * select, and folding it into C4FM made a control bound to this reading show
     * C4FM as already-selected on a session that was never on it. Through the
     * shared helper so this and ui_handle_mod_set()'s skip test cannot drift. */
    next.modulation = configured
                          ? dsd_modulation_from_flags(configured->mod_c4fm, configured->mod_qpsk, configured->mod_gfsk)
                          : dsd_opts_modulation(opts_snapshot);
    /* Gated on radio_input like center_freq_hz above, and for the same reason:
     * on a WAV, UDP, TCP or symbol-file session these are options the front end
     * never applied, and publishing them would put three plausible tuner
     * readings on screen for a session that has no tuner. */
    next.tuner_gain_db = next.radio_input ? opts_snapshot->rtl_gain_value : 0;
    fillTunerGain(next, opts_snapshot, snapshot);
    /* rtl_squelch_level is a mean-power threshold, not decibels — the same
     * conversion the engine's own status line uses. Publishing the raw value
     * would put "0" on screen for a squelch of -120 dB. A level that gates
     * nothing is published separately, because pwr_to_dB() renders it as -120
     * too and the panel would otherwise show a threshold that is not in force. */
    const bool squelch_input = next.radio_input || next.squelch_audio_input;
    next.squelch_db = squelch_input ? pwr_to_dB(opts_snapshot->rtl_squelch_level) : 0.0;
    next.squelch_off = squelch_input && dsd_squelch_is_off(opts_snapshot->rtl_squelch_level);
    next.ppm = next.radio_input ? opts_snapshot->rtlsdr_ppm_error : 0;
    fillSquelchOverride(next, opts_snapshot, snapshot);
    fillScanRow(next, opts_snapshot, snapshot);
}

/* Issue #518: the scan row on air as every frontend's "this channel" editor sees it (the app-control scan row view). */
void
MetricsModel::fillScanRow(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_scan_row_view row{};
    (void)dsd_app_scan_row_view_get(opts_snapshot, snapshot, &row);
    char receive_status[192];
    dsd_app_receive_status_text(opts_snapshot, snapshot, receive_status, sizeof receive_status);
    next.receive_status = QString::fromUtf8(receive_status);
    next.scan_row_active = row.active != 0;
    next.scan_row_label = row.active ? QString::fromUtf8(row.label) : QString();
    next.scan_row_key =
        row.active ? QStringLiteral("%1:%2:%3").arg(row.scanner).arg(row.session).arg(row.row) : QString();
    next.scan_row_editable = row.active ? static_cast<int>(row.editable) : 0;
    next.scan_row_edited = row.active ? static_cast<int>(row.edited) : 0;
    next.scan_row_listed = row.active ? static_cast<int>(row.listed) : 0;
    next.scan_row_synced = row.active && row.opts_match != 0;
}

/* Under --trunk-scan the buttons edit the configured gain beneath a target's own rtl_gain, as the terminal's Gain... row
 * does, from the same app_control view (issue #518 follow-up). */
void
MetricsModel::fillTunerGain(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_rtl_gain_view gain{};
    const bool gain_view = next.radio_input && dsd_app_rtl_gain_view_get(opts_snapshot, snapshot, &gain) == 0;
    next.tuner_gain_configured_db = gain_view ? gain.configured_gain : next.tuner_gain_db;
    next.tuner_gain_row_override = gain_view && gain.row_override != 0U;
}

/* Issue #521: the configured/effective pair, the off decisions, the row badge and the readout
 * text all come from the same app_control view the terminal's SQL readout uses, so the two
 * frontends cannot disagree about a row. On radio and audio input alike (issue #628). */
void
MetricsModel::fillSquelchOverride(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    /* Issue #899: the decoder's answer to the last tagged squelch request, from the state snapshot it publishes with
     * the scan scope's configured squelch, read whatever the input so an answer is never lost to an input that shows no
     * squelch. Whether it was applied comes with the tag, so a frontend confirms or drops the request from one
     * publication, whichever scope the request edited. */
    next.configured_squelch_request_answered =
        snapshot != nullptr ? static_cast<int>(snapshot->squelch_request_answered & 0x7fffffffU) : 0;
    next.configured_squelch_request_applied = snapshot != nullptr && snapshot->squelch_request_applied != 0U;
    dsd_app_squelch_view squelch{};
    if ((!next.radio_input && !next.squelch_audio_input)
        || dsd_app_squelch_view_get(opts_snapshot, snapshot, &squelch) != 0) {
        next.configured_squelch_db = 0.0;
        next.effective_squelch_db = 0.0;
        next.configured_squelch_off = false;
        next.effective_squelch_off = false;
        next.squelch_row_override = false;
        next.squelch_analog_default = false;
        next.squelch_readout.clear();
        next.configured_squelch_auto = false;
        next.effective_squelch_auto = false;
        next.configured_squelch_noise = false;
        next.effective_squelch_noise = false;
        next.squelch_noise_offered = false;
        next.configured_squelch_margin_db = 0;
        next.effective_squelch_margin_db = 0;
        next.configured_squelch_level_off = false;
        next.configured_squelch_level_whole = false;
        next.configured_squelch_level_whole_db = 0;
        next.squelch_auto_status.clear();
        next.squelch_gate_open = false;
        return;
    }
    next.configured_squelch_db = dsd_app_squelch_db_or_off(squelch.configured_level);
    next.effective_squelch_db = dsd_app_squelch_db_or_off(squelch.effective_level);
    next.configured_squelch_off = squelch.configured_off != 0U;
    next.effective_squelch_off = squelch.effective_off != 0U;
    next.squelch_row_override = squelch.row_override != 0U;
    next.squelch_analog_default = squelch.analog_default != 0U;
    char readout[96];
    (void)dsd_app_squelch_view_format(&squelch, readout, sizeof readout);
    next.squelch_readout = QString::fromUtf8(readout);
    next.configured_squelch_auto = squelch.configured_auto != 0U;
    next.effective_squelch_auto = squelch.effective_auto != 0U;
    next.configured_squelch_noise = squelch.configured_noise != 0U;
    next.effective_squelch_noise = squelch.effective_noise != 0U;
    /* Issue #899 D4: a radio input's AM monitor runs a noise setting as auto, so only audio input refuses it there. */
    next.squelch_noise_offered = dsd_squelch_noise_has_no_fm(opts_snapshot, snapshot) == 0
                                 || dsd_squelch_input_kind(opts_snapshot) == DSD_SQUELCH_INPUT_RADIO;
    /* A level setting keeps the margin it had, which Auto or Noise starts from again. */
    next.configured_squelch_margin_db = squelch.configured_margin_db;
    next.effective_squelch_margin_db = squelch.effective_margin_db;
    next.configured_squelch_level_off = dsd_squelch_is_off(squelch.configured_level);
    int whole_db = 0;
    next.configured_squelch_level_whole = dsd_squelch_level_is_whole_db(squelch.configured_level, &whole_db) == 1;
    next.configured_squelch_level_whole_db = next.configured_squelch_level_whole ? whole_db : 0;
    char status[40];
    (void)dsd_app_squelch_view_dynamic_status(&squelch, status, sizeof status);
    next.squelch_auto_status = QString::fromUtf8(status);
    next.squelch_gate_open = squelch.auto_gate_open != 0U || squelch.noise_gate_open != 0U;
}

/* Issue #525: the analog width the Radio sheet shows and the configured one its control edits, as app_control's analog
 * width view decides them for every frontend (the terminal's "Analog:" status field too). Issue #526: an analog scan
 * row on air shows its width on any session, and one that sets its own flags the row override the sheet badges.
 * Issue #621: on audio input with a rigctl peer the same readings are the peer's passband, which the monitor's
 * Passband sheet edits. */
void
MetricsModel::fillAnalogChannel(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot,
                                const dsd_frontend_metrics& metrics) {
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(opts_snapshot, snapshot, &metrics, &view);
    /* The view leaves the width and the flag at 0 outside the analog preset, with no analog scan row on air, and the
     * bound at 0 off a radio. */
    next.analog_bandwidth_configured_hz = view.configured_hz;
    next.analog_bandwidth_setting_hz = opts_snapshot ? dsd_opts_analog_width_hz(opts_snapshot) : 0;
    next.nfm_bandwidth_configured_hz =
        dsd_scan_mode_configured_analog_width(opts_snapshot, snapshot, DSD_ANALOG_DEMOD_FM);
    next.am_bandwidth_configured_hz =
        dsd_scan_mode_configured_analog_width(opts_snapshot, snapshot, DSD_ANALOG_DEMOD_AM);
    next.analog_bandwidth_hz = view.width_hz;
    next.analog_bandwidth_max_hz = view.max_hz;
    next.analog_bandwidth_dsp_limited = view.dsp_limited != 0U;
    next.analog_bandwidth_row_active = view.row_analog != 0U;
    next.analog_bandwidth_row_override = view.row_override != 0U;
    next.analog_bandwidth_am = view.kind == DSD_ANALOG_DEMOD_AM;
    next.nfm_bandwidth_offered = dsd_app_analog_width_offered(opts_snapshot, snapshot, &view, DSD_ANALOG_DEMOD_FM) != 0;
    next.am_bandwidth_offered = dsd_app_analog_width_offered(opts_snapshot, snapshot, &view, DSD_ANALOG_DEMOD_AM) != 0;
    char reading[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_app_analog_width_view_format(&view, reading, sizeof reading);
    next.analog_bandwidth_reading = QString::fromUtf8(reading);
    /* Issue #621: on audio input with a rigctl peer the width is the passband the peer is asked for, and an unset NFM
     * setting stands for -B (or the peer's own passband), which the Passband sheet shows and steps an unset width
     * from. Both kinds from the one snapshot, as the view decides them. */
    next.peer_passband = view.peer_passband != 0U;
    next.passband_in_force = view.passband_in_force != 0U;
    char unset[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_app_analog_width_setting_text(&view, DSD_ANALOG_DEMOD_FM, 0, unset, sizeof unset);
    next.nfm_bandwidth_unset_text = QString::fromUtf8(unset);
    (void)dsd_app_analog_width_setting_text(&view, DSD_ANALOG_DEMOD_AM, 0, unset, sizeof unset);
    next.am_bandwidth_unset_text = QString::fromUtf8(unset);
    next.nfm_bandwidth_unset_hz = dsd_app_analog_width_unset_hz(&view, DSD_ANALOG_DEMOD_FM);
    next.am_bandwidth_unset_hz = dsd_app_analog_width_unset_hz(&view, DSD_ANALOG_DEMOD_AM);
}

void
MetricsModel::fillShownActions(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    for (quint8 slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; ++slot) {
        dsd_app_call_action_payload shown;
        dsd_app_shown_call_action(opts_snapshot, snapshot, slot, DSD_APP_CMD_SKIP_SLOT, &shown);
        next.slot_call[slot].skip_action = shownActionToken(shown);
        dsd_app_shown_call_action(opts_snapshot, snapshot, slot, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
        next.slot_call[slot].lockout_action = shownActionToken(shown);
    }
    dsd_app_scan_action_payload scan;
    dsd_app_shown_scan_action(opts_snapshot, snapshot, &scan);
    /* The screen's button says which hold it asks for, and a press held while the hold changes is the same press. */
    scan.hold = 0U;
    next.scan_action = shownActionToken(scan);
}

void
MetricsModel::fillSlotCalls(View& next, const dsd_state* snapshot, double now_m, bool plays_files) const {
    int line_states[DSD_CALL_STATE_SLOT_COUNT];
    double started[DSD_CALL_STATE_SLOT_COUNT];
    uint8_t identityless[DSD_CALL_STATE_SLOT_COUNT];
    for (quint8 slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; ++slot) {
        next.slot_call[slot] = slotCallView(snapshot, slot, now_m, plays_files);
        SlotCall& call = next.slot_call[slot];
        const QString channelName = m_channelNames.value(call.channel);
        if (!channelName.isEmpty()) {
            if (call.name == call.channel) {
                call.name = channelName;
            }
            call.channel = channelName;
        }
        line_states[slot] = next.slot_call[slot].state;
        started[slot] = next.slot_call[slot].started_m;
        identityless[slot] = next.slot_call[slot].identityless ? 1U : 0U;
    }
    next.lead_slot = dsd_app_lead_slot(line_states, started, identityless, DSD_CALL_STATE_SLOT_COUNT);
    /* The decoder's verdict as published, in the same snapshot as the slots it frames. */
    next.two_slot_carrier = snapshot->tdma_carrier != 0U;
}

/* Issue #786: busy is the engine's follow of a voice channel (dsd_opts_trunk_vc_followed()). A Hytera XPT site has no
   control channel: calls start on the very repeater the receiver is parked on, where nothing is followed. So while
   the trunk machine is parked on one (dsd_state::dmr_xpt_parked) a slot's open call is busy too. */
void
MetricsModel::fillCallBusy(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    next.call_busy = dsd_opts_trunk_vc_followed(opts_snapshot) != 0 && dsd_app_input_plays_files(opts_snapshot) == 0;
    if (next.call_busy || opts_snapshot == nullptr || opts_snapshot->trunk_enable != 1
        || dsd_app_input_plays_files(opts_snapshot) != 0 || snapshot->dmr_xpt_parked == 0U) {
        return;
    }
    for (uint8_t slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_call_snapshot call = {};
        if (next.slot_call[slot].state == DSD_APP_CALL_LINE_ACTIVE && dsd_call_state_get(snapshot, slot, &call) > 0
            && DSD_SYNC_IS_DMR(call.protocol)) {
            next.call_busy = true; // another protocol heard after an operator's move is no XPT site's call
        }
    }
}

void
MetricsModel::fillQualityView(View& next, const dsd_state* snapshot, double now_m) {
    // The refresh's one decode-clock sample, so the readout and the call lines agree on a DMR call's freshness.
    dsd_app_p25_quality_from_state_at(snapshot, now_m, &next.quality);
    // Filled by refresh() before this call: the quality row must headline the same slot as the hero.
    next.voice_errs = next.quality.p1_voice;
    if (next.lead_slot >= 0) {
        if (!next.voice_errs.valid) {
            next.voice_errs = next.quality.p2_voice[next.lead_slot];
        }
        next.last_frame = next.quality.last_frame[next.lead_slot];
    } else {
        // Late-entry media may precede any decoded identity. The facade already
        // limits these readings to active non-P25 media; keep the first valid
        // slot until the call view can supply its usual identity-based lead.
        const auto& frames = next.quality.last_frame;
        const auto* frame = std::find_if(std::begin(frames), std::end(frames),
                                         [](const dsd_app_frame_errs& item) { return item.valid != 0; });
        if (frame != std::end(frames)) {
            next.last_frame = *frame;
        }
    }
}

QVariantMap
MetricsModel::airspyView(const dsd_opts* opts_snapshot) {
    QVariantMap native;
    if (dsd_app_input_is_radio(opts_snapshot) != 0
        && dsd_opts_audio_in_dev_is_airspy_spec(opts_snapshot->audio_in_dev)) {
        const auto& c = opts_snapshot->airspy;
        const char* modes[] = {"sensitivity", "linearity", "manual"};
        native.insert(QStringLiteral("gain_mode"), QString::fromLatin1(modes[std::max(0, std::min(2, c.gain_mode))]));
        native.insert(QStringLiteral("serial"), QString::fromLatin1(c.serial));
        native.insert(QStringLiteral("sample_rate"), c.sample_rate);
        native.insert(QStringLiteral("sensitivity_gain"), c.sensitivity_gain);
        native.insert(QStringLiteral("linearity_gain"), c.linearity_gain);
        native.insert(QStringLiteral("lna_gain"), c.lna_gain);
        native.insert(QStringLiteral("mixer_gain"), c.mixer_gain);
        native.insert(QStringLiteral("vga_gain"), c.vga_gain);
        native.insert(QStringLiteral("lna_agc"), c.lna_agc);
        native.insert(QStringLiteral("mixer_agc"), c.mixer_agc);
        native.insert(QStringLiteral("bias_tee"), c.bias_tee);
        QVariantList rates;
        for (uint32_t i = 0; i < opts_snapshot->airspy_info.rate_count && i < DSD_AIRSPY_MAX_RATES; ++i) {
            rates.append(opts_snapshot->airspy_info.rates[i]);
        }
        native.insert(QStringLiteral("rates"), rates);
        native.insert(QStringLiteral("actual_rate"), opts_snapshot->airspy_info.sample_rate);
        native.insert(QStringLiteral("actual_serial"), QString::fromLatin1(opts_snapshot->airspy_info.serial));
    }
    return native;
}

/* The source vocabulary is session_args' append_input_args(): "usb" builds an rtl spec, "airspy" an airspy spec,
   "rtltcp" an rtltcp spec. The rtl_tcp server is the one the engine parsed from that spec. An I/Q replay or I/Q stream
   (issue #743) is no source a saved system starts, so it maps to no sourceType: a view keyed on one offers nothing
   to tune it with. */
QVariantMap
MetricsModel::radioSourceView(const dsd_opts* opts_snapshot) {
    QVariantMap source;
    if (dsd_app_input_is_radio(opts_snapshot) == 0) {
        return source;
    }
    const char* dev = opts_snapshot->audio_in_dev;
    if (dsd_opts_audio_in_dev_is_airspy_spec(dev) != 0) {
        source.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
    } else if (dsd_opts_audio_in_dev_is_rtltcp_spec(dev) != 0) {
        source.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
        source.insert(QStringLiteral("host"), QString::fromUtf8(opts_snapshot->rtltcp_hostname));
        source.insert(QStringLiteral("port"), opts_snapshot->rtltcp_portno);
    } else if (dsd_opts_audio_in_dev_is_rtl_spec(dev) != 0) {
        source.insert(QStringLiteral("sourceType"), QStringLiteral("usb"));
    }
    return source;
}

QString
MetricsModel::tunerGainText(const dsd_frontend_metrics& metrics) {
    if (metrics.tuner_gain_is_auto != 0) {
        return QStringLiteral("auto");
    }
    if (metrics.tuner_gain_valid != 0) {
        return QStringLiteral("%1 dB").arg(metrics.tuner_gain_tenth_db / 10.0, 0, 'f', 1);
    }
    return QStringLiteral("—");
}

void
MetricsModel::fillUiMessage(View& next, const dsd_state* snapshot) {
    /* The engine's command acknowledgement, shown until its own expiry stamp. The
     * timer takes an expired message down without waiting for another publish —
     * an idle engine may not raise the redraw flag again for minutes. */
    const qint64 message_remaining_s = static_cast<qint64>(snapshot->ui_msg_expire) - realtimeSecsSinceEpoch();
    next.ui_message_seq = snapshot->ui_msg_seq;
    if (snapshot->ui_msg[0] != '\0' && message_remaining_s > 0) {
        next.ui_message = QString::fromUtf8(snapshot->ui_msg);
        m_messageTimer.start(static_cast<int>(qMin<qint64>(message_remaining_s, 30) * 1000) + 100);
    }
}

void
MetricsModel::refresh(const dsd_opts* opts_snapshot, const dsd_state* snapshot, bool new_target,
                      quint64 command_session) {
    if (new_target) {
        resetTargetLatches();
    }
    dsd_frontend_metrics metrics;
    /* A missing snapshot is the real "nothing to show" case, and it has to be tested
     * for here: the fetch fills defaults for a NULL snapshot rather than failing, so
     * its result alone never distinguishes no data from a healthy decoder reporting
     * zeros. Keeping the last readings would render either as a live one — a locked
     * carrier and a plausible SNR for something that is not reporting. 0 is success
     * below, negative is failure; it is not a count. */
    if (opts_snapshot == nullptr || snapshot == nullptr
        || dsd_app_frontend_get_metrics_for_snapshot(opts_snapshot, snapshot, &metrics, DSD_FRONTEND_SNR_FALLBACK_ALL)
               != 0) {
        clear();
        return;
    }

    /* Built whole, then published in one step, so a frame that reads identically to
     * the last one costs no binding re-evaluation. See MetricsModel::View. */
    View next;
    next.airspy = airspyView(opts_snapshot);
    next.radio_source = radioSourceView(opts_snapshot);

    // Published atomically with the scan flags. Until this first valid snapshot,
    // a cleared model cannot prove that a new session is not scanning.
    next.options_known = true;

    /* Drives whether the tuner-facing rows are shown at all. Taken from the options
     * the running session was configured with, which is the same authority the
     * metrics fetch above uses: MBE playback has no tuner (input_view.h). */
    next.radio_input = dsd_app_input_is_radio(opts_snapshot) != 0;
    /* Audio input (Pulse, a file, stdin, TCP, UDP) takes a squelch too: a level, or the noise squelch it learns from
     * the input itself (issue #628). MBE playback reads none of them. */
    next.squelch_audio_input = dsd_app_input_plays_files(opts_snapshot) == 0
                               && dsd_squelch_input_kind(opts_snapshot) == DSD_SQUELCH_INPUT_AUDIO;

    next.carrier_lock = metrics.carrier_lock != 0;
    next.cfo_hz = metrics.cfo_hz;
    next.stream_active = metrics.stream_active != 0;
    /* Where the front end is pointed, and whether something other than the user
     * is pointing it. Both come from the same options snapshot as radio_input,
     * so a frame never mixes a center from one generation with a gate from
     * another. Scanner mode counts alongside trunking: it owns the tuner too,
     * stepping the channel map once the hangtime expires. The centre follows an
     * I/Q replay's recorded retunes (issue #575), and reads 0 off a radio input,
     * as radio_input does (dsd_app_input_tuned_freq_hz()). */
    next.center_freq_hz = static_cast<double>(dsd_app_input_tuned_freq_hz(opts_snapshot));
    next.channel_bandwidth_hz = next.radio_input ? metrics.channel_bandwidth_hz : 0;
    fillAnalogChannel(next, opts_snapshot, snapshot, metrics);
    /* fillScanControlView() reads trunking and scanner mode, and joins them with the running scan as tuner_controlled. */
    /* An I/Q replay refuses every tune and the tuner release (issue #575): the predicate app-control refuses on, read
     * from the same snapshot as radio_input, so a view never offers a tune the command queue then turns down. */
    next.replay_input = dsd_app_input_is_iq_replay(opts_snapshot) != 0;
    /* An I/Q stream refuses them too, and its sending program sets the gain (issue #743): the tuner predicate. */
    next.tunable = dsd_app_input_radio_can_tune(opts_snapshot) != 0;

    /* Sync is held for a moment after the last synced frame rather than sampled;
     * the hold decays on its own rather than being cleared on a retune (a new scan
     * target starts it over: refresh() with new_target). See
     * fillDecoderView(), which documents why a one-shot reset was a race. The hold
     * smooths what this poll sees, so it runs on real time: it has to decay while a
     * stalled input leaves the decode clock where it stopped. */
    fillDecoderView(next, opts_snapshot, snapshot, dsd_realtime_mono_s());

    /* Selected by modulation, not by cqpsk_enable: the C4FM estimator reads nothing on
     * a GFSK stream. Nothing reads at all on an input with no demodulator behind it
     * (UDP, TCP, a file) -- rtl_tcp does have one, since it is an RTL input like any
     * other. Publishing the estimator's no-reading sentinel would put "-100.0 dB" on
     * screen as though it were a measurement. */
    const dsd_frontend_snr_readout snr = dsd_app_frontend_snr_for_mod(&metrics, snapshot->rf_mod);
    next.snr_valid = snr.valid != 0;
    next.snr_db = next.snr_valid ? snr.snr_db : 0.0;

    next.tuner_gain_text = tunerGainText(metrics);

    /* Decode time: the call lines and the scan countdown age stamps the decoder took
     * from the decode clock. */
    const double now_m = dsd_decode_now_mono_s();
    fillSlotCalls(next, snapshot, now_m, dsd_app_input_plays_files(opts_snapshot) != 0);
    fillShownActions(next, opts_snapshot, snapshot);
    fillCallBusy(next, opts_snapshot, snapshot);
    fillQualityView(next, snapshot, now_m);
    fillSiteView(next, snapshot);
    fillCrcPolicy(next, opts_snapshot, snapshot);

    fillControlViews(next, opts_snapshot, snapshot, now_m);
    refreshScanAvoids(next, opts_snapshot, snapshot);
    refreshScanLists(next, opts_snapshot, snapshot);

    fillUiMessage(next, snapshot);
    /* Issue #936: from the stream level the fetch above read (no second read of the stream's copy), on real time:
       the level's freshness and the warning's hold are the receiver's, which a stalled decode clock must not stop. */
    next.input_level = m_inputLevel.update(opts_snapshot, snapshot, &metrics.input_level,
                                           metrics.stream_session_generation, command_session, dsd_realtime_mono_ms());

    publish(next);
    notifyDecodeNow();
}

void
MetricsModel::fillControlViews(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot,
                               double now_m) const {
    /* Engine truth for the monitor's toggle buttons. The engine owns both states
     * — commands only enqueue a request — and on Android the service outlives the
     * Activity, so a relaunched UI must read where they actually stand rather than
     * assume a fresh session's defaults. */
    fillListeningControlView(next, opts_snapshot, snapshot);
    fillScanControlView(next, opts_snapshot, snapshot);
    /* The same decode reading the call lines were aged against, not a second clock
     * read: one frame has to describe one instant, or the countdown and the call
     * durations beside it would come from moments either side of the poll. The
     * received tone is aged against its input-pause deadline, which the tap stamps
     * in real time. */
    fillScanTimingView(next, opts_snapshot, snapshot, now_m);
    fillRxToneView(next, opts_snapshot, snapshot, dsd_realtime_mono_s());
    fillTetraView(next, opts_snapshot, snapshot);
}

/*
 * The session's trunk-scan lists (issue #697), from the app-control scan list view over the held pair (a few loads,
 * no walk of the targets): the readings the header names the list on air with, and the rows the Scan lists sheet
 * switches, which also take the switch results published since the last refresh. The rotation's "n/m" is the
 * coordinator's: the place among the distinct targets of the lists that are on, 0 while every list holding the target
 * on air is off.
 */
void
MetricsModel::refreshScanLists(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_scan_list_view lists{};
    (void)dsd_app_scan_list_view_get(opts_snapshot, snapshot, &lists);
    next.scan_list_count = lists.list_count;
    next.scan_active_list = lists.active_list;
    next.scan_active_list_off = lists.active_list_off != 0U;
    if (next.scan_rotation_active && next.scan_kind == DSD_APP_SCAN_KIND_TRUNK) {
        next.scan_rotation_ordinal = snapshot->trunk_scan_rotation_ordinal;
        next.scan_rotation_count = snapshot->trunk_scan_rotation_count;
    }
    m_scanListModel.refresh(lists);
    /* Issue #644: the engine's own answer to which target a frequency typed by hand picks, rebuilt only when the
       coordinator republished it (a rate, an edit, an avoid or a list switched). */
    dsd_app_scan_entry_summary entries{};
    (void)dsd_app_scan_entry_summary_get(opts_snapshot, snapshot, &entries);
    if (entries.revision != m_scanEntryKey.revision || entries.count != m_scanEntryKey.count) {
        m_scanEntryKey = entries;
        QVariantList eligible;
        eligible.reserve(static_cast<qsizetype>(entries.count));
        for (size_t i = 0; i < entries.count; ++i) {
            eligible.append(dsd_app_scan_entry_eligible(opts_snapshot, snapshot, i) == 1);
        }
        m_scanTargetEligible = eligible;
    }
    next.scan_target_eligible = m_scanTargetEligible;
    next.scan_target_on_air = static_cast<int>(entries.on_air);
}

/*
 * The avoided -Y rows or trunk-scan targets (issue #672), from the app-control scan avoid view over the held pair: the
 * summary costs a few loads, and the list is built only when its key (store, instance, revision, availability) moved
 * since the last build that succeeded. A hop, a call or a pause moves none of it, so the list model sees nothing then.
 * A build that fails leaves no rows to act on and reads unavailable (Clear stays offered) until a later refresh builds
 * it at the same key; an incomplete snapshot builds no rows and reads unavailable the same way.
 */
void
MetricsModel::refreshScanAvoids(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot) {
    dsd_app_scan_avoid_summary summary{};
    (void)dsd_app_scan_avoid_summary_get(opts_snapshot, snapshot, &summary);
    if (!m_scanAvoidsBuilt || dsd_app_scan_avoid_summary_same_key(&summary, &m_scanAvoidsBuiltKey) == 0) {
        m_scanAvoidsBuilt = buildScanAvoids(opts_snapshot, snapshot, &m_scanAvoidsBuiltKey);
    }
    const bool listed = m_scanAvoidsBuilt && summary.available != 0U;
    next.scan_avoids_available = listed;
    next.scan_avoids_total_known = listed;
    next.scan_avoid_count = listed ? m_scanAvoidModel.rowCount() : 0;
    next.scan_avoids_manageable = summary.can_manage != 0U;
}

bool
MetricsModel::buildScanAvoids(const dsd_opts* opts_snapshot, const dsd_state* snapshot,
                              dsd_app_scan_avoid_summary* built) {
#ifdef DSD_NEO_TEST_HOOKS
    if (m_failScanAvoidBuilds > 0) {
        --m_failScanAvoidBuilds;
        m_scanAvoidModel.clear();
        return false;
    }
#endif
    dsd_app_scan_avoid_raw raw{};
    /* A count past what a list model can index is refused like a failed allocation. */
    if (dsd_app_scan_avoid_raw_collect(opts_snapshot, snapshot, &raw) != 0
        || raw.count > static_cast<size_t>(std::numeric_limits<int>::max())) {
        dsd_app_scan_avoid_raw_free(&raw);
        m_scanAvoidModel.clear();
        return false;
    }
    QList<ScanAvoidListModel::Entry> entries;
    entries.reserve(static_cast<qsizetype>(raw.count));
    for (size_t i = 0; i < raw.count; ++i) {
        const dsd_app_scan_avoid_raw_entry& entry = raw.entries[i];
        entries.append({ScanAvoidListModel::keyOf(entry.identity), scanAvoidLabel(entry), entry.identity});
    }
    *built = raw.summary;
    dsd_app_scan_avoid_raw_free(&raw);
    m_scanAvoidModel.apply(std::move(entries));
    return true;
}

/*
 * An entry as the view labels it, but a trunk-scan target named the way the app names its scan channels (issue #671):
 * the app writes each target's uid as its id, which is no name a person recognises, so the channel name Main hands
 * setChannelNames() goes in its place, else the target's label column; the id stays only for a target with neither.
 * The 1-based position still leads, so two targets of one name read apart.
 */
QString
MetricsModel::scanAvoidLabel(const dsd_app_scan_avoid_raw_entry& entry) const {
    dsd_app_scan_avoid_raw_entry shown = entry;
    if (entry.identity.kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN) {
        const QString channel = m_channelNames.value(
            ScanAvoidListModel::fieldText(entry.identity.target_id, sizeof entry.identity.target_id));
        QByteArray name =
            (channel.isEmpty() ? ScanAvoidListModel::fieldText(entry.name, sizeof entry.name) : channel).toUtf8();
        /* A name longer than the id field holds is cut before the character that does not fit, not inside it. */
        qsizetype fits = qMin(name.size(), static_cast<qsizetype>(sizeof shown.identity.target_id) - 1);
        while (fits > 0 && fits < name.size() && (static_cast<unsigned char>(name.at(fits)) & 0xC0U) == 0x80U) {
            --fits;
        }
        name.truncate(fits);
        if (!name.isEmpty()) {
            DSD_SNPRINTF(shown.identity.target_id, sizeof shown.identity.target_id, "%s", name.constData());
            shown.name[0] = '\0';
        }
    }
    char label[DSD_APP_SCAN_AVOID_LABEL_SIZE] = "";
    (void)dsd_app_scan_avoid_raw_label(&shown, label, sizeof label);
    return QString::fromUtf8(label);
}

qlonglong
MetricsModel::decodeNowMs() const {
    return static_cast<qlonglong>(std::floor(dsd_decode_now_realtime_s() * 1000.0));
}

void
MetricsModel::notifyDecodeNow() {
    const qlonglong now_s = decodeNowMs() / 1000;
    if (now_s != m_decode_now_notified_s) {
        m_decode_now_notified_s = now_s;
        Q_EMIT decodeNowMsChanged();
    }
}

} // namespace dsd_qt
