// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Metrics and per-slot call summary exposed to QML.
 *
 * Reads only the app-control boundary: live metrics through the frontend API and
 * call identity through the published state snapshot. Refreshed from the single UI
 * poll tick (see ui_controller.h) — never from another thread.
 */

#ifndef DSD_NEO_SRC_UI_QT_METRICS_MODEL_H_
#define DSD_NEO_SRC_UI_QT_METRICS_MODEL_H_

// Complete types are needed by inline Qt container and metatype instantiations.
#include <QHash>
#include <QList> // IWYU pragma: keep
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant> // IWYU pragma: keep
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cmath>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/p25_metrics.h>
#include <dsd-neo/app_control/scan_avoid_view.h>
#include <dsd-neo/app_control/scan_list_view.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stdint.h>
#include <tuple>
#include "input_level_readout.h"
#include "scan_avoid_list_model.h"
#include "scan_list_toggle_model.h"

namespace dsd_qt {

class MetricsModel : public QObject {
    Q_OBJECT
    // WP-F1: the identity received on the carrier (the received identity record, through the shared
    // site identity view), with one notification group. A part shows only once this carrier sent it;
    // the record keeps it, dimmed by siteConfirmed, until the next carrier.
    Q_PROPERTY(QString siteProtocol READ siteProtocol NOTIFY siteChanged)
    Q_PROPERTY(bool p25NacValid READ p25NacValid NOTIFY siteChanged)
    Q_PROPERTY(int p25Nac READ p25Nac NOTIFY siteChanged)
    Q_PROPERTY(bool p25WacnValid READ p25WacnValid NOTIFY siteChanged)
    Q_PROPERTY(int p25Wacn READ p25Wacn NOTIFY siteChanged)
    Q_PROPERTY(bool p25SysIdValid READ p25SysIdValid NOTIFY siteChanged)
    Q_PROPERTY(int p25SysId READ p25SysId NOTIFY siteChanged)
    Q_PROPERTY(int p25Rfss READ p25Rfss NOTIFY siteChanged)
    Q_PROPERTY(int p25Site READ p25Site NOTIFY siteChanged)
    Q_PROPERTY(bool p25LraValid READ p25LraValid NOTIFY siteChanged)
    Q_PROPERTY(int p25Lra READ p25Lra NOTIFY siteChanged)
    // The Phase 2 seed decoding runs on: configuration (-X, the menu) or learned, never shown as received.
    Q_PROPERTY(bool p25Phase2ParamsReady READ p25Phase2ParamsReady NOTIFY siteChanged)
    Q_PROPERTY(QString p25Phase2Seed READ p25Phase2Seed NOTIFY siteChanged)
    Q_PROPERTY(bool p25Phase2SeedSet READ p25Phase2SeedSet NOTIFY siteChanged)
    Q_PROPERTY(int dmrColorCode READ dmrColorCode NOTIFY siteChanged)
    Q_PROPERTY(QString dmrSiteText READ dmrSiteText NOTIFY siteChanged)
    Q_PROPERTY(int dmrRestLsn READ dmrRestLsn NOTIFY siteChanged)
    Q_PROPERTY(int dmrXptFreeLcn READ dmrXptFreeLcn NOTIFY siteChanged)
    Q_PROPERTY(int nxdnRan READ nxdnRan NOTIFY siteChanged)
    Q_PROPERTY(QString nxdnLocationCategory READ nxdnLocationCategory NOTIFY siteChanged)
    Q_PROPERTY(int nxdnSysCode READ nxdnSysCode NOTIFY siteChanged)
    Q_PROPERTY(int nxdnSiteCode READ nxdnSiteCode NOTIFY siteChanged)
    Q_PROPERTY(QString edacsSiteText READ edacsSiteText NOTIFY siteChanged)
    Q_PROPERTY(int edacsSystem READ edacsSystem NOTIFY siteChanged)
    Q_PROPERTY(int edacsArea READ edacsArea NOTIFY siteChanged)
    Q_PROPERTY(int edacsCcLcn READ edacsCcLcn NOTIFY siteChanged)
    Q_PROPERTY(QString dmrBrand READ dmrBrand NOTIFY siteChanged)
    Q_PROPERTY(int dmrT3Syscode READ dmrT3Syscode NOTIFY siteChanged)
    Q_PROPERTY(int siteAccessCode READ siteAccessCode NOTIFY siteChanged)
    Q_PROPERTY(int tetraSiteMcc READ tetraSiteMcc NOTIFY siteChanged)
    Q_PROPERTY(int tetraSiteMnc READ tetraSiteMnc NOTIFY siteChanged)
    Q_PROPERTY(int tetraSiteLa READ tetraSiteLa NOTIFY siteChanged)
    Q_PROPERTY(double ccFreqHz READ ccFreqHz NOTIFY siteChanged)
    Q_PROPERTY(double vcFreqHz READ vcFreqHz NOTIFY siteChanged)
    Q_PROPERTY(QString siteLine READ siteLine NOTIFY siteChanged)
    Q_PROPERTY(bool siteConfirmed READ siteConfirmed NOTIFY siteChanged)
    // The same identity for the Spectrum strip: the compact tokens, the protocol they belong to, the full form
    // with its protocol (for accessibility), and whether it is live or last heard.
    Q_PROPERTY(QStringList carrierIdentityTokens READ carrierIdentityTokens NOTIFY siteChanged)
    Q_PROPERTY(QString carrierIdentityProtocol READ carrierIdentityProtocol NOTIFY siteChanged)
    Q_PROPERTY(QString carrierIdentityText READ carrierIdentityText NOTIFY siteChanged)
    Q_PROPERTY(bool carrierIdentityLive READ carrierIdentityLive NOTIFY siteChanged)
    /* DMR RAS confirmed on the carrier, whether it also sent RAS bursts that do not verify under the default access key,
       and whether Relaxed CRC is needed to decode them, from the app-control RAS view (app_control/dmr_ras_view.h) the
       terminal header reads too. */
    Q_PROPERTY(bool dmrRasDetected READ dmrRasDetected NOTIFY siteChanged)
    Q_PROPERTY(bool dmrRasUnverified READ dmrRasUnverified NOTIFY siteChanged)
    Q_PROPERTY(bool dmrRasNeedsRelaxed READ dmrRasNeedsRelaxed NOTIFY siteChanged)

    /* WP-F3: one notification group for copied decode-quality readings. */
    Q_PROPERTY(bool qualityValid READ qualityValid NOTIFY qualityChanged)
    Q_PROPERTY(bool voiceErrsValid READ voiceErrsValid NOTIFY qualityChanged)
    Q_PROPERTY(double voiceErrsPerFrame READ voiceErrsPerFrame NOTIFY qualityChanged)
    Q_PROPERTY(int voiceErrsSamples READ voiceErrsSamples NOTIFY qualityChanged)
    Q_PROPERTY(bool slot1VoiceErrsValid READ slot1VoiceErrsValid NOTIFY qualityChanged)
    Q_PROPERTY(double slot1VoiceErrsPerFrame READ slot1VoiceErrsPerFrame NOTIFY qualityChanged)
    Q_PROPERTY(int slot1VoiceErrsSamples READ slot1VoiceErrsSamples NOTIFY qualityChanged)
    Q_PROPERTY(bool slot2VoiceErrsValid READ slot2VoiceErrsValid NOTIFY qualityChanged)
    Q_PROPERTY(double slot2VoiceErrsPerFrame READ slot2VoiceErrsPerFrame NOTIFY qualityChanged)
    Q_PROPERTY(int slot2VoiceErrsSamples READ slot2VoiceErrsSamples NOTIFY qualityChanged)
    Q_PROPERTY(bool ccFecValid READ ccFecValid NOTIFY qualityChanged)
    Q_PROPERTY(double ccFecOkPct READ ccFecOkPct NOTIFY qualityChanged)
    Q_PROPERTY(bool voiceFecValid READ voiceFecValid NOTIFY qualityChanged)
    Q_PROPERTY(double voiceFecOkPct READ voiceFecOkPct NOTIFY qualityChanged)
    Q_PROPERTY(bool rsValid READ rsValid NOTIFY qualityChanged)
    Q_PROPERTY(double rsOkPct READ rsOkPct NOTIFY qualityChanged)
    Q_PROPERTY(qulonglong ccFecOk READ ccFecOk NOTIFY qualityChanged)
    Q_PROPERTY(qulonglong ccFecErr READ ccFecErr NOTIFY qualityChanged)
    Q_PROPERTY(bool lastFrameErrsValid READ lastFrameErrsValid NOTIFY qualityChanged)
    Q_PROPERTY(int lastFrameErrs READ lastFrameErrs NOTIFY qualityChanged)
    Q_PROPERTY(int lastFrameErrs2 READ lastFrameErrs2 NOTIFY qualityChanged)

    /* NOTIFY is grouped by what moves together, not one shared signal: the
     * per-second call timer and SNR jitter would otherwise re-evaluate every
     * binding in the status card on every poll tick. A signal-strip change must
     * not repaint the hero canvas, and a ticking call must not re-lay-out the
     * signal strip. */
    /* Issue #936: the receiver's input level (InputLevelReadout): the live reading, the recent radio warning, and
     * the speech events for it. One group: the readings move together, and nothing else re-evaluates with them. */
    Q_PROPERTY(QString inputLevelState READ inputLevelState NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelLabel READ inputLevelLabel NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelStatus READ inputLevelStatus NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelRms READ inputLevelRms NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelPeak READ inputLevelPeak NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelClip READ inputLevelClip NOTIFY inputLevelChanged)
    Q_PROPERTY(bool inputLevelAlert READ inputLevelAlert NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelAdvice READ inputLevelAdvice NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelAdviceKind READ inputLevelAdviceKind NOTIFY inputLevelChanged)
    Q_PROPERTY(bool inputLevelSeen READ inputLevelSeen NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarning READ inputLevelWarning NOTIFY inputLevelChanged)
    Q_PROPERTY(bool inputLevelWarningCurrent READ inputLevelWarningCurrent NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarningClip READ inputLevelWarningClip NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarningPeak READ inputLevelWarningPeak NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarningAdvice READ inputLevelWarningAdvice NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarningAdviceKind READ inputLevelWarningAdviceKind NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelWarningText READ inputLevelWarningText NOTIFY inputLevelChanged)
    Q_PROPERTY(quint32 inputLevelSpeechSeq READ inputLevelSpeechSeq NOTIFY inputLevelChanged)
    Q_PROPERTY(QString inputLevelSpeech READ inputLevelSpeech NOTIFY inputLevelChanged)

    Q_PROPERTY(double snrDb READ snrDb NOTIFY tunerChanged)
    Q_PROPERTY(bool snrValid READ snrValid NOTIFY tunerChanged)
    Q_PROPERTY(bool carrierLock READ carrierLock NOTIFY tunerChanged)
    Q_PROPERTY(double cfoHz READ cfoHz NOTIFY tunerChanged)
    Q_PROPERTY(QString tunerGainText READ tunerGainText NOTIFY tunerChanged)
    Q_PROPERTY(bool radioInput READ radioInput NOTIFY tunerChanged)
    Q_PROPERTY(bool streamActive READ streamActive NOTIFY tunerChanged)
    Q_PROPERTY(double centerFreqHz READ centerFreqHz NOTIFY tunerChanged)
    Q_PROPERTY(int channelBandwidthHz READ channelBandwidthHz NOTIFY tunerChanged)
    Q_PROPERTY(int analogBandwidthHz READ analogBandwidthHz NOTIFY tunerChanged)
    Q_PROPERTY(bool analogBandwidthDspLimited READ analogBandwidthDspLimited NOTIFY tunerChanged)
    Q_PROPERTY(int analogBandwidthMaxHz READ analogBandwidthMaxHz NOTIFY tunerChanged)
    Q_PROPERTY(int analogBandwidthConfiguredHz READ analogBandwidthConfiguredHz NOTIFY controlChanged)
    Q_PROPERTY(int analogBandwidthSettingHz READ analogBandwidthSettingHz NOTIFY controlChanged)
    Q_PROPERTY(int nfmBandwidthConfiguredHz READ nfmBandwidthConfiguredHz NOTIFY controlChanged)
    Q_PROPERTY(int amBandwidthConfiguredHz READ amBandwidthConfiguredHz NOTIFY controlChanged)
    Q_PROPERTY(bool nfmBandwidthOffered READ nfmBandwidthOffered NOTIFY tunerChanged)
    Q_PROPERTY(bool amBandwidthOffered READ amBandwidthOffered NOTIFY tunerChanged)
    Q_PROPERTY(QString analogBandwidthReading READ analogBandwidthReading NOTIFY tunerChanged)
    /* Issue #526: an analog scan row on air, and whether it sets its own width over the configured one. */
    Q_PROPERTY(bool analogBandwidthRowActive READ analogBandwidthRowActive NOTIFY tunerChanged)
    Q_PROPERTY(bool analogBandwidthRowOverride READ analogBandwidthRowOverride NOTIFY tunerChanged)
    /* Issue #524: whether the width analogBandwidth* describe is AM's (the preset's kind, or a scan row's on air). */
    Q_PROPERTY(bool analogBandwidthAm READ analogBandwidthAm NOTIFY tunerChanged)
    /* Issue #621: audio input with a rigctl peer that demodulates it, where the width is the peer's passband, and what
       an unset setting of each kind stands for there. */
    Q_PROPERTY(bool peerPassband READ peerPassband NOTIFY tunerChanged)
    Q_PROPERTY(bool passbandInForce READ passbandInForce NOTIFY tunerChanged)
    Q_PROPERTY(QString nfmBandwidthUnsetText READ nfmBandwidthUnsetText NOTIFY controlChanged)
    Q_PROPERTY(QString amBandwidthUnsetText READ amBandwidthUnsetText NOTIFY controlChanged)
    Q_PROPERTY(int nfmBandwidthUnsetHz READ nfmBandwidthUnsetHz NOTIFY controlChanged)
    Q_PROPERTY(int amBandwidthUnsetHz READ amBandwidthUnsetHz NOTIFY controlChanged)
    Q_PROPERTY(int slot1CallState READ slot1CallState NOTIFY slot1Changed)
    Q_PROPERTY(int slot2CallState READ slot2CallState NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1CallName READ slot1CallName NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2CallName READ slot2CallName NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1Channel READ slot1Channel NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2Channel READ slot2Channel NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1TgText READ slot1TgText NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2TgText READ slot2TgText NOTIFY slot2Changed)
    Q_PROPERTY(qulonglong slot1TgId READ slot1TgId NOTIFY slot1Changed)
    Q_PROPERTY(qulonglong slot2TgId READ slot2TgId NOTIFY slot2Changed)
    Q_PROPERTY(qulonglong slot1HoldId READ slot1HoldId NOTIFY slot1Changed)
    Q_PROPERTY(qulonglong slot2HoldId READ slot2HoldId NOTIFY slot2Changed)
    /* What Skip and Lock out act on, and why they cannot (dsd_app_call_action_refusal) when the target is 0. */
    Q_PROPERTY(qulonglong slot1SkipTarget READ slot1SkipTarget NOTIFY slot1Changed)
    Q_PROPERTY(qulonglong slot2SkipTarget READ slot2SkipTarget NOTIFY slot2Changed)
    Q_PROPERTY(qulonglong slot1LockoutTarget READ slot1LockoutTarget NOTIFY slot1Changed)
    Q_PROPERTY(qulonglong slot2LockoutTarget READ slot2LockoutTarget NOTIFY slot2Changed)
    Q_PROPERTY(int slot1SkipRefusal READ slot1SkipRefusal NOTIFY slot1Changed)
    Q_PROPERTY(int slot2SkipRefusal READ slot2SkipRefusal NOTIFY slot2Changed)
    Q_PROPERTY(int slot1LockoutRefusal READ slot1LockoutRefusal NOTIFY slot1Changed)
    Q_PROPERTY(int slot2LockoutRefusal READ slot2LockoutRefusal NOTIFY slot2Changed)
    /* Issue #1086: the call a Skip or a Lock out of the slot is aimed at, for CommandBridge::skipCall() and lockoutCall()
       to name to the decoder, which acts only while the slot still holds it. Opaque; empty before the first reading. */
    Q_PROPERTY(QString slot1SkipAction READ slot1SkipAction NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2SkipAction READ slot2SkipAction NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1LockoutAction READ slot1LockoutAction NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2LockoutAction READ slot2LockoutAction NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1SrcText READ slot1SrcText NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2SrcText READ slot2SrcText NOTIFY slot2Changed)
    /* Issue #773 (D10): what the hero and the strip word a private call and a call no party named with. */
    Q_PROPERTY(int slot1CallKind READ slot1CallKind NOTIFY slot1Changed)
    Q_PROPERTY(int slot2CallKind READ slot2CallKind NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1TgLabel READ slot1TgLabel NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2TgLabel READ slot2TgLabel NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1SrcLabel READ slot1SrcLabel NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2SrcLabel READ slot2SrcLabel NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1ProtocolLabel READ slot1ProtocolLabel NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2ProtocolLabel READ slot2ProtocolLabel NOTIFY slot2Changed)
    Q_PROPERTY(bool slot1CallEmergency READ slot1CallEmergency NOTIFY slot1Changed)
    Q_PROPERTY(int slot1CallPriority READ slot1CallPriority NOTIFY slot1Changed)
    Q_PROPERTY(bool slot2CallEmergency READ slot2CallEmergency NOTIFY slot2Changed)
    Q_PROPERTY(int slot2CallPriority READ slot2CallPriority NOTIFY slot2Changed)
    Q_PROPERTY(bool slot1CallEnc READ slot1CallEnc NOTIFY slot1Changed)
    Q_PROPERTY(bool slot2CallEnc READ slot2CallEnc NOTIFY slot2Changed)
    Q_PROPERTY(QString slot1EncText READ slot1EncText NOTIFY slot1Changed)
    Q_PROPERTY(QString slot2EncText READ slot2EncText NOTIFY slot2Changed)
    Q_PROPERTY(int slot1CallSeconds READ slot1CallSeconds NOTIFY slot1Changed)
    Q_PROPERTY(int slot2CallSeconds READ slot2CallSeconds NOTIFY slot2Changed)
    /* Its own signal rather than slot1Changed: it reads both slots, and Q_PROPERTY takes
       only one NOTIFY -- bound to either slot alone it would go stale when the other moved. */
    Q_PROPERTY(int leadSlot READ leadSlot NOTIFY leadSlotChanged)
    /* The carrier on air is two-slot TDMA, as the decoder decided it (dsd_state::tdma_carrier): the Monitor keeps
       the second slot's strip in place while it holds, so the other slot's calls do not move the screen. */
    Q_PROPERTY(bool twoSlotCarrier READ twoSlotCarrier NOTIFY twoSlotCarrierChanged)
    /* Issue #786: site roaming waits while the engine follows a trunked voice channel. */
    Q_PROPERTY(bool callBusy READ callBusy NOTIFY callBusyChanged)
    Q_PROPERTY(bool audioMuted READ audioMuted NOTIFY controlChanged)
    Q_PROPERTY(qulonglong heldTg READ heldTg NOTIFY controlChanged)
    Q_PROPERTY(int encLockoutCount READ encLockoutCount NOTIFY controlChanged)
    /* Discussion #900 F3: the Monitor's NO FREQ count, the DMR Tier III channels granted without a frequency (the
       app-control Tier III view's ledger, the channels past its details included), and whether the session is a Tier
       III one the Channels sheet edits: an identity checked messages named Tier III (never a RAS-only one), or a
       session a saved system's Tier III channels applied to (--dmr-chan-overrides; the view's overrides_applied, not
       the path, which stays set when the engine skipped the file). All three read none while the carrier names
       another system (dsd_ui_dmr_t3_view::other_system_here): its channel map is that system's; and while the session
       does not decode DMR (dmr_decoding 0, after a live mode change), when no Tier III lookup reads the channels. */
    Q_PROPERTY(int noFreqCount READ noFreqCount NOTIFY controlChanged)
    Q_PROPERTY(bool dmrTier3 READ dmrTier3 NOTIFY controlChanged)
    /* Discussion #900 F3: the session's live channel list holds channels of the user's (set or hidden), whatever
       named the site Tier III: the Channels sheet stays reachable from the Site sheet after the last channel without
       a frequency that only RAS evidence named was given one. Says nothing of the site's identity (dmrTier3). */
    Q_PROPERTY(bool dmrUserChannels READ dmrUserChannels NOTIFY controlChanged)
    Q_PROPERTY(bool persistTgLockouts READ persistTgLockouts NOTIFY controlChanged)
    Q_PROPERTY(qulonglong temporaryTgAvoidCount READ temporaryTgAvoidCount NOTIFY controlChanged)
    Q_PROPERTY(qulonglong callSkipCount READ callSkipCount NOTIFY controlChanged)
    Q_PROPERTY(QString tgPolicyContext READ tgPolicyContext NOTIFY controlChanged)
    Q_PROPERTY(bool tunerControlled READ tunerControlled NOTIFY controlChanged)
    /* Issue #575: an I/Q replay refuses every tune, as an owner of the tuner does; it rides the same group. */
    Q_PROPERTY(bool replayInput READ replayInput NOTIFY controlChanged)
    /* What is heard was recorded, or its source cannot tell that it was not (dsd_opts_input_is_live()); false while
       there is no options snapshot. Same group. */
    Q_PROPERTY(bool playedInput READ playedInput NOTIFY controlChanged)
    /* Issue #940: the I/Q capture the options snapshot asks for, and its path; same group. */
    Q_PROPERTY(bool iqCaptureActive READ iqCaptureActive NOTIFY controlChanged)
    Q_PROPERTY(QString iqCapturePath READ iqCapturePath NOTIFY controlChanged)
    Q_PROPERTY(qint64 iqCaptureMaxBytes READ iqCaptureMaxBytes NOTIFY controlChanged)
    /* Issue #743: whether DSD-neo can tune the radio feeding it; an I/Q replay or stream cannot. Same group. */
    Q_PROPERTY(bool tunable READ tunable NOTIFY controlChanged)
    Q_PROPERTY(bool trunkingEnabled READ trunkingEnabled NOTIFY controlChanged)
    Q_PROPERTY(bool scannerMode READ scannerMode NOTIFY controlChanged)
    Q_PROPERTY(bool optionsKnown READ optionsKnown NOTIFY controlChanged)
    Q_PROPERTY(bool scanRotationActive READ scanRotationActive NOTIFY controlChanged)
    /* Issue #671: the session's scan and whether the operator paused it, from the app-control scan-state view. */
    Q_PROPERTY(int scanKind READ scanKind NOTIFY controlChanged)
    Q_PROPERTY(bool scanPaused READ scanPaused NOTIFY controlChanged)
    Q_PROPERTY(bool scanResumable READ scanResumable NOTIFY controlChanged)
    Q_PROPERTY(int scanEntryCount READ scanEntryCount NOTIFY controlChanged)
    Q_PROPERTY(bool operatorTuned READ operatorTuned NOTIFY controlChanged)
    Q_PROPERTY(int configuredForce READ configuredForce NOTIFY controlChanged)
    Q_PROPERTY(int effectiveForce READ effectiveForce NOTIFY controlChanged)
    Q_PROPERTY(QString keyProfileRef READ keyProfileRef NOTIFY controlChanged)
    Q_PROPERTY(QString keyEpoch READ keyEpoch NOTIFY controlChanged)
    Q_PROPERTY(bool automaticKeys READ automaticKeys NOTIFY controlChanged)
    Q_PROPERTY(bool directKeys READ directKeys NOTIFY controlChanged)
    Q_PROPERTY(QVariantList decryptionSlots READ decryptionSlots NOTIFY controlChanged)
    // WP-S1: copied from the tick's held snapshot.
    Q_PROPERTY(QString scanTargetId READ scanTargetId NOTIFY controlChanged)
    /* Issue #782: the parked target's `label` column, "" when it has none: the name its calls are given. */
    Q_PROPERTY(QString scanTargetLabel READ scanTargetLabel NOTIFY controlChanged)
    Q_PROPERTY(int scanTargetOrdinal READ scanTargetOrdinal NOTIFY controlChanged)
    Q_PROPERTY(int scanTargetCount READ scanTargetCount NOTIFY controlChanged)
    Q_PROPERTY(bool scanHold READ scanHold NOTIFY controlChanged)
    /* Issue #1086: the channel or target on air, for CommandBridge::setScanHold() and avoidScanChannel() to name to the
       decoder. Opaque, as slot1SkipAction is; it does not carry the hold. */
    Q_PROPERTY(QString scanAction READ scanAction NOTIFY controlChanged)
    /* Issue #644: the hold is the one a frequency entry set (`y` continues the scan); always with scanHold. */
    Q_PROPERTY(bool scanEntryHold READ scanEntryHold NOTIFY controlChanged)
    Q_PROPERTY(bool scanTargetAvoided READ scanTargetAvoided NOTIFY controlChanged)
    /* Issue #697: the session's trunk-scan lists (the app-control scan list view over the held snapshot). The count of
       lists, the list that names the target on air (1-based, 0 for none: the lowest-numbered list holding it that is
       on, else the lowest holding it) and whether every list holding it is switched off, and the target's place among
       the targets of the lists that are on (0 while its lists are off) and how many those are, each counted once: the
       header's "n/m" with more than one list. The rows to switch are the toggle model's. */
    Q_PROPERTY(int scanListCount READ scanListCount NOTIFY controlChanged)
    Q_PROPERTY(int scanActiveList READ scanActiveList NOTIFY controlChanged)
    Q_PROPERTY(bool scanActiveListOff READ scanActiveListOff NOTIFY controlChanged)
    /* Issue #644: whether a frequency typed by hand could pick each --trunk-scan target now, one bool per target in the
       coordinator's order (the lists in order, each in its file's order), as the engine publishes it
       (dsd_app_scan_entry_eligible()); empty with no trunk scan or before it publishes. */
    Q_PROPERTY(QVariantList scanTargetEligible READ scanTargetEligible NOTIFY controlChanged)
    /* Issue #644: the target, in the same order, the entry match would take as on air (parked, its park landed, not
       paused), -1 for none. */
    Q_PROPERTY(int scanTargetOnAir READ scanTargetOnAir NOTIFY controlChanged)
    Q_PROPERTY(int scanRotationOrdinal READ scanRotationOrdinal NOTIFY controlChanged)
    Q_PROPERTY(int scanRotationCount READ scanRotationCount NOTIFY controlChanged)
    Q_PROPERTY(dsd_qt::ScanListToggleModel* scanListModel READ scanListModel CONSTANT)
    /* Issue #672: the avoided -Y rows or trunk-scan targets, from the app-control scan avoid view over the held
       snapshot, on their own signal so a call or a hop re-reads none of them. The list is a model of its own, rebuilt
       by key only when the view's key moves (ScanAvoidListModel); the count is its rows. */
    Q_PROPERTY(dsd_qt::ScanAvoidListModel* scanAvoidModel READ scanAvoidModel CONSTANT)
    Q_PROPERTY(int scanAvoidCount READ scanAvoidCount NOTIFY scanAvoidsChanged)
    Q_PROPERTY(bool scanAvoidsAvailable READ scanAvoidsAvailable NOTIFY scanAvoidsChanged)
    Q_PROPERTY(bool scanAvoidsTotalKnown READ scanAvoidsTotalKnown NOTIFY scanAvoidsChanged)
    Q_PROPERTY(bool scanAvoidsManageable READ scanAvoidsManageable NOTIFY scanAvoidsChanged)
    /* #508: why the rotation is staying on the row on air, and how long is left.
       One group, one signal: they are read together by one row. */
    Q_PROPERTY(bool scanTimingVisible READ scanTimingVisible NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanStayReason READ scanStayReason NOTIFY scanTimingChanged)
    Q_PROPERTY(QString scanStayPhrase READ scanStayPhrase NOTIFY scanTimingChanged)
    Q_PROPERTY(bool scanTimerLive READ scanTimerLive NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanTimerRemainingDs READ scanTimerRemainingDs NOTIFY scanTimingChanged)
    Q_PROPERTY(quint32 scanTimerSpanMs READ scanTimerSpanMs NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanDwellMs READ scanDwellMs NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanDwellState READ scanDwellState NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanHoldMs READ scanHoldMs NOTIFY scanTimingChanged)
    Q_PROPERTY(quint32 scanHangMs READ scanHangMs NOTIFY scanTimingChanged)
    /* #507: the ceiling on the whole visit, which rides the same row. */
    Q_PROPERTY(int scanVisitMs READ scanVisitMs NOTIFY scanTimingChanged)
    Q_PROPERTY(bool scanVisitLive READ scanVisitLive NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanVisitRemainingDs READ scanVisitRemainingDs NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanQuietStatus READ scanQuietStatus NOTIFY scanTimingChanged)
    Q_PROPERTY(int scanQuietReason READ scanQuietReason NOTIFY scanTimingChanged)
    Q_PROPERTY(QString scanQuietText READ scanQuietText NOTIFY scanTimingChanged)
    /* #522/#523: the sub-audible tone or code the analog FM monitor hears, from the shared
       app-control view, and the configured tone policy beside it -- never derived from each
       other. */
    Q_PROPERTY(bool rxToneVisible READ rxToneVisible NOTIFY rxToneChanged)
    Q_PROPERTY(int rxToneStatus READ rxToneStatus NOTIFY rxToneChanged)
    Q_PROPERTY(QString rxToneText READ rxToneText NOTIFY rxToneChanged)
    Q_PROPERTY(int rxToneKind READ rxToneKind NOTIFY rxToneChanged)
    Q_PROPERTY(int rxToneTenthsHz READ rxToneTenthsHz NOTIFY rxToneChanged)
    Q_PROPERTY(int rxToneDcsCode READ rxToneDcsCode NOTIFY rxToneChanged)
    Q_PROPERTY(bool rxToneDcsInverted READ rxToneDcsInverted NOTIFY rxToneChanged)
    Q_PROPERTY(int rxToneDcsAliasCode READ rxToneDcsAliasCode NOTIFY rxToneChanged)
    Q_PROPERTY(bool rxToneDcsAliasInverted READ rxToneDcsAliasInverted NOTIFY rxToneChanged)
    Q_PROPERTY(bool rxToneCarrier READ rxToneCarrier NOTIFY rxToneChanged)
    /* Its own signal: configuration, not something received, so a received-tone change never
       announces it and a policy change (#527) never announces the received tone. */
    Q_PROPERTY(QString rxToneConfiguredText READ rxToneConfiguredText NOTIFY rxToneConfiguredTextChanged)
    /* #527: whether the Tone filter row belongs on screen (a policy in force where detection runs), and what the
       policy does with the carrier on air (dsd_analog_tone_gate and its words), from the same view. */
    Q_PROPERTY(bool toneFilterVisible READ toneFilterVisible NOTIFY toneFilterChanged)
    Q_PROPERTY(int toneFilterGate READ toneFilterGate NOTIFY toneFilterChanged)
    Q_PROPERTY(QString toneFilterStatusText READ toneFilterStatusText NOTIFY toneFilterChanged)
    /* The live tone-filter editor (#527): reachable wherever detection runs, a policy in force or none, and whether a
       scan row's own policy on air shadows an edit; both session state, on the row's signal. */
    Q_PROPERTY(bool toneFilterEditable READ toneFilterEditable NOTIFY toneFilterChanged)
    Q_PROPERTY(bool toneFilterRowOverride READ toneFilterRowOverride NOTIFY toneFilterChanged)
    /* What the editor opens on: the configured policy's mode (dsd_tone_filter_mode) and list as the parser reads it
       back, never a row's. Configuration, so its own signal, and kept across a stop like rxToneConfiguredText. */
    Q_PROPERTY(int toneFilterConfiguredMode READ toneFilterConfiguredMode NOTIFY toneFilterSettingChanged)
    Q_PROPERTY(QString toneFilterConfiguredList READ toneFilterConfiguredList NOTIFY toneFilterSettingChanged)
    /* The TETRA rows, from the shared app-control view (app_control/tetra_view.h), which the terminal's Call Info
       lines share: on screen only under the TETRA preset once a block has decoded. Every text is "" when its row has
       nothing to show. */
    Q_PROPERTY(bool tetraVisible READ tetraVisible NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraModeText READ tetraModeText NOTIFY tetraChanged)
    Q_PROPERTY(bool tetraEncrypted READ tetraEncrypted NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraNetworkText READ tetraNetworkText NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraSecurityText READ tetraSecurityText NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraTrunkText READ tetraTrunkText NOTIFY tetraChanged)
    Q_PROPERTY(bool tetraOnTraffic READ tetraOnTraffic NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraControlText READ tetraControlText NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraTrafficText READ tetraTrafficText NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraMmStatusText READ tetraMmStatusText NOTIFY tetraChanged)
    Q_PROPERTY(QString tetraCodecText READ tetraCodecText NOTIFY tetraChanged)
    Q_PROPERTY(bool tetraCodecFault READ tetraCodecFault NOTIFY tetraChanged)
    Q_PROPERTY(bool syncedHere READ syncedHere NOTIFY tunerChanged)
    Q_PROPERTY(QString syncLabel READ syncLabel NOTIFY tunerChanged)
    Q_PROPERTY(bool trunkableSync READ trunkableSync NOTIFY tunerChanged)
    Q_PROPERTY(int decodeMode READ decodeMode NOTIFY controlChanged)
    Q_PROPERTY(QString scanMode READ scanMode NOTIFY controlChanged)
    Q_PROPERTY(int modulation READ modulation NOTIFY controlChanged)
    Q_PROPERTY(QVariantMap airspy READ airspy NOTIFY controlChanged)
    Q_PROPERTY(QVariantMap radioSource READ radioSource NOTIFY controlChanged)
    Q_PROPERTY(int tunerGainDb READ tunerGainDb NOTIFY controlChanged)
    Q_PROPERTY(int configuredTunerGainDb READ configuredTunerGainDb NOTIFY controlChanged)
    Q_PROPERTY(bool tunerGainRowOverride READ tunerGainRowOverride NOTIFY controlChanged)
    Q_PROPERTY(double squelchDb READ squelchDb NOTIFY controlChanged)
    Q_PROPERTY(bool squelchOff READ squelchOff NOTIFY controlChanged)
    /* #521: a scan row's --squelch-db. rtl_sql convention: 0 is off, otherwise dB; the off
     * flags and the readout text come from the app-control squelch view. */
    Q_PROPERTY(double configuredSquelchDb READ configuredSquelchDb NOTIFY controlChanged)
    Q_PROPERTY(double effectiveSquelchDb READ effectiveSquelchDb NOTIFY controlChanged)
    Q_PROPERTY(bool configuredSquelchOff READ configuredSquelchOff NOTIFY controlChanged)
    Q_PROPERTY(bool effectiveSquelchOff READ effectiveSquelchOff NOTIFY controlChanged)
    Q_PROPERTY(bool squelchRowOverride READ squelchRowOverride NOTIFY controlChanged)
    /* Issue #899: the squelch in force is the session's analog default (--squelch-analog-default), which the configured
     * fields above show; the readout marks it "(default)". */
    Q_PROPERTY(bool squelchAnalogDefault READ squelchAnalogDefault NOTIFY controlChanged)
    Q_PROPERTY(QString squelchReadout READ squelchReadout NOTIFY controlChanged)
    /* The auto squelch (issue #518 follow-up): whether each setting is AUTO, its margin over the learned floor, and
     * what the one in force shows ("floor -78.3 dB", "learning", "off on digital"), from the same squelch view. */
    Q_PROPERTY(bool configuredSquelchAuto READ configuredSquelchAuto NOTIFY controlChanged)
    Q_PROPERTY(int configuredSquelchMarginDb READ configuredSquelchMarginDb NOTIFY controlChanged)
    Q_PROPERTY(bool effectiveSquelchAuto READ effectiveSquelchAuto NOTIFY controlChanged)
    Q_PROPERTY(bool configuredSquelchNoise READ configuredSquelchNoise NOTIFY controlChanged)
    Q_PROPERTY(bool effectiveSquelchNoise READ effectiveSquelchNoise NOTIFY controlChanged)
    Q_PROPERTY(bool squelchNoiseOffered READ squelchNoiseOffered NOTIFY controlChanged)
    Q_PROPERTY(int effectiveSquelchMarginDb READ effectiveSquelchMarginDb NOTIFY controlChanged)
    Q_PROPERTY(QString squelchAutoStatus READ squelchAutoStatus NOTIFY controlChanged)
    /* Issue #782: whether the dynamic squelch in force has its gate open (auto or noise; false for a level, whose gate
     * the view does not report). A screen reader hears a moving squelch reading at once when this changes. */
    Q_PROPERTY(bool squelchGateOpen READ squelchGateOpen NOTIFY controlChanged)
    /* Whether the level the configured default keeps (beneath an auto squelch too) gates nothing. */
    Q_PROPERTY(bool configuredSquelchLevelOff READ configuredSquelchLevelOff NOTIFY controlChanged)
    /* Issue #899 (B15): whether that level is one the app's own controls make, Off or a whole dB from -120 to -1
     * (dsd_squelch_level_is_whole_db()), and that whole dB (0 for Off or another level). Only such a level is saved. */
    Q_PROPERTY(bool configuredSquelchLevelWhole READ configuredSquelchLevelWhole NOTIFY controlChanged)
    Q_PROPERTY(int configuredSquelchLevelWholeDb READ configuredSquelchLevelWholeDb NOTIFY controlChanged)
    /* Issue #899: the tag of the last tagged squelch request the decoder handled (CommandBridge's squelch setters and
     * restoreSquelchLevel()), 0 for none, and whether the decoder applied it (false: refused). Both come from the
     * state snapshot, one publication with the scan scope's configured squelch, so an applied request is the
     * configured setting of whatever scope it edited (beneath a row's own squelch too), and a refused one changed
     * nothing, even when it asked for the setting already in force. */
    Q_PROPERTY(int configuredSquelchRequestAnswered READ configuredSquelchRequestAnswered NOTIFY controlChanged)
    Q_PROPERTY(bool configuredSquelchRequestApplied READ configuredSquelchRequestApplied NOTIFY controlChanged)
    /* Whether the input is audio (issue #628): the squelch above is a level or the noise squelch, edited from the
     * monitor's Squelch row rather than the Radio sheet. */
    Q_PROPERTY(bool squelchAudioInput READ squelchAudioInput NOTIFY controlChanged)
    /* Issue #637: the receive policy's verdict on what is received now ("Allowed", "Checking received identifier",
     * "Slot 1: ...; slot 2: ..." on a two-slot carrier, "Filters off"), from the app-control receive view. */
    Q_PROPERTY(QString receiveStatus READ receiveStatus NOTIFY controlChanged)
    /* Issue #518: the scan row on air for the "this channel" editors -- whether there is one, its name, and the
     * session-edit fields (DSD_SCAN_ROW_FIELD_*) it can take, runs an edit of and sets in its list, from the
     * app-control scan row view. */
    Q_PROPERTY(bool scanRowActive READ scanRowActive NOTIFY controlChanged)
    Q_PROPERTY(QString scanRowLabel READ scanRowLabel NOTIFY controlChanged)
    /* Which row it is ("scanner:session:row"), for a sheet that must notice another row coming on air: two rows can
     * share a name. Empty with none. */
    Q_PROPERTY(QString scanRowKey READ scanRowKey NOTIFY controlChanged)
    Q_PROPERTY(int scanRowEditable READ scanRowEditable NOTIFY controlChanged)
    Q_PROPERTY(int scanRowEdited READ scanRowEdited NOTIFY controlChanged)
    Q_PROPERTY(int scanRowListed READ scanRowListed NOTIFY controlChanged)
    /* Whether the values read alongside the row on air (gain, squelch, width) are that row's: the options and state
     * snapshots were taken under the same row scope (dsd_app_scan_row_view::opts_match). */
    Q_PROPERTY(bool scanRowSynced READ scanRowSynced NOTIFY controlChanged)
    Q_PROPERTY(int ppm READ ppm NOTIFY controlChanged)
    /* Relaxed CRC (-F) from the app-control policy view (app_control/crc_policy_view.h): the configured value a
       command edits, the value in force, and whether the scan row on air sets its own and so decides it. */
    Q_PROPERTY(bool relaxedCrcConfigured READ relaxedCrcConfigured NOTIFY controlChanged)
    Q_PROPERTY(bool relaxedCrcEffective READ relaxedCrcEffective NOTIFY controlChanged)
    Q_PROPERTY(bool relaxedCrcRowOverride READ relaxedCrcRowOverride NOTIFY controlChanged)
    Q_PROPERTY(QString uiMessage READ uiMessage NOTIFY uiMessageChanged)
    /* Moves with each acknowledgement the engine publishes, the same text set again included. */
    Q_PROPERTY(quint32 uiMessageSeq READ uiMessageSeq NOTIFY uiMessageSeqChanged)
    /* The decode clock's wall-clock now, for QML that ages or cuts off decoded stamps. */
    Q_PROPERTY(qlonglong decodeNowMs READ decodeNowMs NOTIFY decodeNowMsChanged)

  public:
    QString
    siteProtocol() const {
        return m_view.site.siteProtocol;
    }

    bool
    p25NacValid() const {
        return m_view.site.p25NacValid;
    }

    int
    p25Nac() const {
        return m_view.site.p25Nac;
    }

    bool
    p25WacnValid() const {
        return m_view.site.p25WacnValid;
    }

    int
    p25Wacn() const {
        return m_view.site.p25Wacn;
    }

    bool
    p25SysIdValid() const {
        return m_view.site.p25SysIdValid;
    }

    int
    p25SysId() const {
        return m_view.site.p25SysId;
    }

    int
    p25Rfss() const {
        return m_view.site.p25Rfss;
    }

    int
    p25Site() const {
        return m_view.site.p25Site;
    }

    bool
    p25LraValid() const {
        return m_view.site.p25LraValid;
    }

    int
    p25Lra() const {
        return m_view.site.p25Lra;
    }

    bool
    p25Phase2ParamsReady() const {
        return m_view.site.p25Phase2ParamsReady;
    }

    QString
    p25Phase2Seed() const {
        return m_view.site.p25Phase2Seed;
    }

    bool
    p25Phase2SeedSet() const {
        return m_view.site.p25Phase2SeedSet;
    }

    int
    dmrColorCode() const {
        return m_view.site.dmrColorCode;
    }

    QString
    dmrSiteText() const {
        return m_view.site.dmrSiteText;
    }

    int
    dmrRestLsn() const {
        return m_view.site.dmrRestLsn;
    }

    /* The Hytera XPT site's free channel as received (0..15), or -1 before one. */
    int
    dmrXptFreeLcn() const {
        return m_view.site.dmrXptFreeLcn;
    }

    int
    nxdnRan() const {
        return m_view.site.nxdnRan;
    }

    QString
    nxdnLocationCategory() const {
        return m_view.site.nxdnLocationCategory;
    }

    int
    nxdnSysCode() const {
        return m_view.site.nxdnSysCode;
    }

    int
    nxdnSiteCode() const {
        return m_view.site.nxdnSiteCode;
    }

    QString
    edacsSiteText() const {
        return m_view.site.edacsSiteText;
    }

    /* The record's EDACS system, area and control channel LCN, each -1 until received. */
    int
    edacsSystem() const {
        return m_view.site.edacsSystem;
    }

    int
    edacsArea() const {
        return m_view.site.edacsArea;
    }

    int
    edacsCcLcn() const {
        return m_view.site.edacsCcLcn;
    }

    /* The DMR trunking brand a checked message named ("Capacity Plus", "Connect Plus", "Hytera XPT"), or empty. */
    QString
    dmrBrand() const {
        return m_view.site.dmrBrand;
    }

    /* The Tier III system code when no site text carries it, or -1. */
    int
    dmrT3Syscode() const {
        return m_view.site.dmrT3Syscode;
    }

    /* The access code of a dPMR (colour code), M17 (CAN) or TETRA (the cell's colour code) carrier, or -1. */
    int
    siteAccessCode() const {
        return m_view.site.siteAccessCode;
    }

    /* The TETRA network (MCC, MNC) and location area the carrier sent, each -1 until received. */
    int
    tetraSiteMcc() const {
        return m_view.site.tetraSiteMcc;
    }

    int
    tetraSiteMnc() const {
        return m_view.site.tetraSiteMnc;
    }

    int
    tetraSiteLa() const {
        return m_view.site.tetraSiteLa;
    }

    double
    ccFreqHz() const {
        return m_view.site.ccFreqHz;
    }

    double
    vcFreqHz() const {
        return m_view.site.vcFreqHz;
    }

    QString
    siteLine() const {
        return m_view.site.siteLine;
    }

    bool
    siteConfirmed() const {
        return m_view.site.siteConfirmed;
    }

    QStringList
    carrierIdentityTokens() const {
        return m_view.site.carrierIdentityTokens;
    }

    QString
    carrierIdentityProtocol() const {
        return m_view.site.carrierIdentityProtocol;
    }

    QString
    carrierIdentityText() const {
        return m_view.site.carrierIdentityText;
    }

    bool
    carrierIdentityLive() const {
        return m_view.site.carrierIdentityLive;
    }

    bool
    dmrRasDetected() const {
        return m_view.site.dmrRasDetected;
    }

    bool
    dmrRasUnverified() const {
        return m_view.site.dmrRasUnverified;
    }

    bool
    dmrRasNeedsRelaxed() const {
        return m_view.site.dmrRasNeedsRelaxed;
    }

    bool
    relaxedCrcConfigured() const {
        return m_view.relaxed_crc_configured;
    }

    bool
    relaxedCrcEffective() const {
        return m_view.relaxed_crc_effective;
    }

    bool
    relaxedCrcRowOverride() const {
        return m_view.relaxed_crc_row_override;
    }

    explicit MetricsModel(QObject* parent = nullptr);
    ~MetricsModel() override;

    double
    snrDb() const {
        return m_view.snr_db;
    }

    /** @brief Whether an estimator has reported; @c snrDb means nothing when false. */
    bool
    snrValid() const {
        return m_view.snr_valid;
    }

    bool
    carrierLock() const {
        return m_view.carrier_lock;
    }

    double
    cfoHz() const {
        return m_view.cfo_hz;
    }

    const QString&
    tunerGainText() const {
        return m_view.tuner_gain_text;
    }

    QString
    inputLevelState() const {
        return m_view.input_level.state;
    }

    QString
    inputLevelLabel() const {
        return m_view.input_level.label;
    }

    QString
    inputLevelStatus() const {
        return m_view.input_level.status;
    }

    QString
    inputLevelRms() const {
        return m_view.input_level.rms;
    }

    QString
    inputLevelPeak() const {
        return m_view.input_level.peak;
    }

    QString
    inputLevelClip() const {
        return m_view.input_level.clip;
    }

    bool
    inputLevelAlert() const {
        return m_view.input_level.alert;
    }

    QString
    inputLevelAdvice() const {
        return m_view.input_level.advice;
    }

    QString
    inputLevelAdviceKind() const {
        return m_view.input_level.adviceKind;
    }

    bool
    inputLevelSeen() const {
        return m_view.input_level.seen;
    }

    QString
    inputLevelWarning() const {
        return m_view.input_level.warning;
    }

    bool
    inputLevelWarningCurrent() const {
        return m_view.input_level.warningCurrent;
    }

    QString
    inputLevelWarningClip() const {
        return m_view.input_level.warningClip;
    }

    QString
    inputLevelWarningPeak() const {
        return m_view.input_level.warningPeak;
    }

    QString
    inputLevelWarningAdvice() const {
        return m_view.input_level.warningAdvice;
    }

    QString
    inputLevelWarningAdviceKind() const {
        return m_view.input_level.warningAdviceKind;
    }

    QString
    inputLevelWarningText() const {
        return m_view.input_level.warningText;
    }

    quint32
    inputLevelSpeechSeq() const {
        return m_view.input_level.speechSeq;
    }

    QString
    inputLevelSpeech() const {
        return m_view.input_level.speech;
    }

    /**
     * @brief Whether a tuner sits under this session.
     *
     * SNR, carrier lock, frequency offset and tuner gain only mean
     * something when one does. For a PCM feed, a file or MBE playback there is no estimator and no
     * tuner to report, so a frontend should leave those rows out rather than render
     * a row of dashes that reads as a fault.
     */
    bool
    radioInput() const {
        return m_view.radio_input;
    }

    /** @brief Whether the RTL sample stream is delivering right now (RTL inputs only). */
    bool
    streamActive() const {
        return m_view.stream_active;
    }

    /**
     * @brief The frequency the front end is tuned to, in Hz; 0 when there is none.
     *
     * A double rather than an integer because QML has no 64-bit integer type, and
     * every frequency a tuner reaches is exact in a double. Good for a readout and
     * for deciding what to ask for next — but a spectrum axis must use the center
     * carried inside the spectrum frame itself, which is the one that provably
     * matches those bins.
     */
    double
    centerFreqHz() const {
        return m_view.center_freq_hz;
    }

    /**
     * @brief Full width in Hz of the channel the demodulator is filtering.
     *
     * 12500 for the 12.5 kHz modes, 6250 for the narrow ones, 16000 wide — a
     * profile the demodulator has not yet narrowed reads as wide, not as zero.
     * 0 means there is nothing to draw at all: the input is not a radio, or no
     * metrics frame has been read yet. The channel, not the filter: see
     * dsd_channel_lpf_protected_edge_hz().
     */
    int
    channelBandwidthHz() const {
        return m_view.channel_bandwidth_hz;
    }

    /**
     * @brief The analog channel width in force, in Hz (issue #525); 0 outside the configured analog preset with no
     * analog scan row on air, and on PCM input without a rigctl peer, where no channel filter runs.
     *
     * While a running stream runs the analog monitor, the width it reports (the configured width while its channel
     * filter runs, otherwise the width the DSP rate leaves: see analogBandwidthDspLimited()). Otherwise -- a stream not
     * running, a typed digital scan row filtering with its own profile -- the configured width, the kind's default when
     * none is set. On audio input with a rigctl peer (peerPassband(), issue #621) it is the passband the peer is asked
     * for, whenever a width is offered (shown or not): 0 for the peer's own passband, and with no width offered.
     * App-control's analog width view decides it, for the terminal's "Analog:" and "Passband:" status fields too.
     */
    int
    analogBandwidthHz() const {
        return m_view.analog_bandwidth_hz;
    }

    /** @brief Whether the DSP rate, not the channel filter, bounds analogBandwidthHz(). */
    bool
    analogBandwidthDspLimited() const {
        return m_view.analog_bandwidth_dsp_limited;
    }

    /**
     * @brief The widest analog channel width the DSP rate filters, in Hz; 0 when unknown.
     *
     * Published on a radio input under any preset, from the demod rate a running stream reports
     * (dsd_analog_width_max_for_rate()), so the width controls offer only steps the engine would take. With no
     * stream it is the rate an RTL-SDR or rtl_tcp input's DSP bandwidth gives the next start, which the engine holds
     * a width to; 0 on an input whose device or capture sets the rate.
     */
    int
    analogBandwidthMaxHz() const {
        return m_view.analog_bandwidth_max_hz;
    }

    /**
     * @brief The configured analog channel width in Hz, 0 for the default: what the width control edits.
     *
     * Configuration, not a reading, so it is published for any input. The Radio sheet's control is only enabled on a
     * radio; on audio input with a rigctl peer (peerPassband(), issue #621) it is the passband the peer is asked for,
     * which the monitor's Passband sheet edits.
     */
    int
    analogBandwidthConfiguredHz() const {
        return m_view.analog_bandwidth_configured_hz;
    }

    /**
     * @brief The channel width setting in force in the options snapshot (dsd_opts_analog_width_hz()), 0 for the kind's
     * default: a scan row's own while one is on air. Issue #518: what a "this channel" width step starts from, read
     * from the same snapshots as the row's identity (scanRowSynced), never from the live front-end reading, which can
     * already be the next row's.
     */
    int
    analogBandwidthSettingHz() const {
        return m_view.analog_bandwidth_setting_hz;
    }

    /**
     * @brief The configured NFM channel width in Hz, 0 for the default, whichever preset runs
     * (dsd_app_analog_width_setting_hz()).
     *
     * With amBandwidthConfiguredHz(), what lets the Radio sheet offer the width of the analog kind the configured
     * preset does not run while an explicit one is set: a switch to that kind is held to it, and where the device or
     * the capture forces a DSP rate that cannot filter it, the refusal says to narrow it before the switch.
     */
    int
    nfmBandwidthConfiguredHz() const {
        return m_view.nfm_bandwidth_configured_hz;
    }

    /** @brief The configured AM channel width in Hz, 0 for the default, whichever preset runs (issue #524). */
    int
    amBandwidthConfiguredHz() const {
        return m_view.am_bandwidth_configured_hz;
    }

    /**
     * @brief Whether the controls offer the NFM channel width for editing (dsd_app_analog_width_offered()).
     *
     * On a radio input (the Radio sheet), and on audio input with a rigctl peer (peerPassband(); the monitor's Passband
     * sheet, issue #621): under the NFM preset, while an nfm scan row is on air, or under another preset while an
     * explicit NFM width is set.
     */
    bool
    nfmBandwidthOffered() const {
        return m_view.nfm_bandwidth_offered;
    }

    /**
     * @brief Whether the controls offer the AM channel width for editing (dsd_app_analog_width_offered()).
     *
     * On a radio input (the Radio sheet): under the AM preset or while an am scan row is on air; under another preset
     * while an explicit AM width is set, or while the DSP rate cannot filter the 6 kHz AM default but filters a
     * narrower AM width, where a switch to AM is refused with word to narrow the width (issue #524). On audio input
     * with a rigctl peer (peerPassband(); the monitor's Passband sheet, issue #621) the same, less the DSP rate, which
     * bounds no passband.
     */
    bool
    amBandwidthOffered() const {
        return m_view.am_bandwidth_offered;
    }

    /**
     * @brief The analog width reading, as every frontend spells it: "12.5 kHz", "16 kHz (default)",
     * "12 kHz (DSP-limited)", "12.5 kHz (row; default 16 kHz)" while a scan row sets its own width, or "not used on PCM
     * input" without a rigctl peer (dsd_app_analog_width_view_format()); empty outside the configured analog preset
     * with no analog scan row on air.
     *
     * On audio input with a rigctl peer (peerPassband(), issue #621) it is the passband the peer is asked for, named by
     * its source -- "12.5 kHz", "6 kHz (default)", "12.5 kHz (-B)", "peer's own", or
     * "12.5 kHz (row; default -B 12.5 kHz)" -- whenever a width is offered, a digital session with an explicit width
     * included (-B there, which every tune asks for), and empty when none is.
     */
    QString
    analogBandwidthReading() const {
        return m_view.analog_bandwidth_reading;
    }

    /**
     * @brief Whether an analog (nfm or am) scan row is on air (issue #526): it runs the analog family, and so a width,
     * whatever the configured preset, digital sessions included.
     */
    bool
    analogBandwidthRowActive() const {
        return m_view.analog_bandwidth_row_active;
    }

    /**
     * @brief Whether the scan row on air sets its own width (an nfm row's --nfm-bandwidth-hz, an am row's
     * --am-bandwidth-hz, issue #526): analogBandwidthHz() is then the row's, in force until it leaves, while
     * analogBandwidthConfiguredHz() stays what the width control edits.
     */
    bool
    analogBandwidthRowOverride() const {
        return m_view.analog_bandwidth_row_override;
    }

    /**
     * @brief Whether the width analogBandwidthHz(), analogBandwidthConfiguredHz() and analogBandwidthReading() describe
     * is the AM demodulator's (issue #524): the configured preset's kind, or while an analog scan row is on air the kind
     * that row runs (an nfm row runs FM on an AM session too).
     */
    bool
    analogBandwidthAm() const {
        return m_view.analog_bandwidth_am;
    }

    /**
     * @brief Whether the session runs on audio input with a rigctl peer (-U) that demodulates it (issue #621): the
     * analog width is then the passband the peer is asked for, which the monitor's Passband row edits, and no DSP rate
     * bounds it (dsd_app_analog_width_view::peer_passband).
     */
    bool
    peerPassband() const {
        return m_view.peer_passband;
    }

    /**
     * @brief Whether, on a rigctl peer session, the analog monitor of the kind analogBandwidthAm() names runs now
     * (dsd_app_analog_width_view::passband_in_force, issue #621): analogBandwidthReading() is then the passband asked
     * for that kind's setting, and an edit of it is asked of the peer at once. False while a typed digital scan row on
     * air keeps the peer following at -B, whose reading is not that setting's, and on any other session.
     */
    bool
    passbandInForce() const {
        return m_view.passband_in_force;
    }

    /**
     * @brief An unset NFM width as the session reads it (dsd_app_analog_width_setting_text()): with a rigctl peer, what
     * stands in for it ("-B 12.5 kHz", or "peer's own" without -B); elsewhere "default".
     */
    QString
    nfmBandwidthUnsetText() const {
        return m_view.nfm_bandwidth_unset_text;
    }

    /** @brief An unset AM width as the session reads it: "default" (dsd_app_analog_width_setting_text()). */
    QString
    amBandwidthUnsetText() const {
        return m_view.am_bandwidth_unset_text;
    }

    /**
     * @brief The width, in Hz, an unset NFM setting stands for (dsd_app_analog_width_unset_hz()): with a rigctl peer
     * -B, 0 for the peer's own passband; elsewhere the 16 kHz default. Where an "All channels" step of an unset NFM
     * width starts, never from a scan row's own width.
     */
    int
    nfmBandwidthUnsetHz() const {
        return m_view.nfm_bandwidth_unset_hz;
    }

    /** @brief The width, in Hz, an unset AM setting stands for: the 6 kHz default (dsd_app_analog_width_unset_hz()). */
    int
    amBandwidthUnsetHz() const {
        return m_view.am_bandwidth_unset_hz;
    }

    /**
     * @brief Whether an automatic controller owns the tuner.
     *
     * True under trunking and under conventional scanner mode alike: both move
     * the front end on their own, and the engine refuses manual retunes under
     * either. Deliberately not named for trunking — a view that gated only on
     * that would offer a control which appears to work and is then undone by
     * the scanner's next step. A running --trunk-scan owns it too; a paused scan
     * owns nothing (scanPaused(), issue #671).
     */
    bool
    tunerControlled() const {
        return m_view.tuner_controlled;
    }

    /**
     * @brief Whether the input in force is an I/Q replay (issue #575).
     *
     * A replay plays the tuning its capture recorded and app-control refuses every manual tune and the tuner release
     * during one, so a view offers no tuning at all while this holds. Unlike tunerControlled() there is no way out to
     * offer: nothing can be released. Read from the same options snapshot as radioInput(), through the core predicate
     * app-control refuses on (dsd_opts_input_is_iq_replay()), so the two never disagree; false while MBE files play.
     */
    bool
    replayInput() const {
        return m_view.replay_input;
    }

    bool
    playedInput() const {
        return m_view.played_input;
    }

    /**
     * @brief Whether the session's options snapshot asks for an I/Q capture (issue #940): dsd_opts::iq_capture_requested,
     * which the decoder clears when it ends the capture inside the session (a rate seal, an internal stream restart).
     * The capture file is only final once the stream stops, so a frontend still protects it until the session ends.
     */
    bool
    iqCaptureActive() const {
        return m_view.iq_capture_active;
    }

    /** @brief The capture path the session was started with (dsd_opts::iq_capture_path), active or not: a capture the
     *  decoder ended inside the session keeps it, so a frontend can tell the session's snapshot from an earlier one's. */
    QString
    iqCapturePath() const {
        return m_view.iq_capture_path;
    }

    /** @brief The capture's limit in bytes the session runs with (dsd_opts::iq_capture_max_bytes), 0 for none. */
    qint64
    iqCaptureMaxBytes() const {
        return m_view.iq_capture_max_bytes;
    }

    /**
     * @brief Whether DSD-neo can tune the radio that feeds the session (issue #743): a live RTL-SDR, rtl_tcp, SoapySDR
     * or Airspy input. False on a radio input with fixed tuning, an I/Q replay (replayInput()) or an I/Q stream, whose
     * sending program picks the channel, on audio input and while MBE files play. Read through the predicate
     * app-control refuses every tuner command on (dsd_opts_radio_can_tune()), from the same options snapshot as
     * radioInput(), so a view that hides its tuner controls while radioInput() && !tunable() never offers one the
     * command queue turns down.
     */
    bool
    tunable() const {
        return m_view.tunable;
    }

    /**
     * @brief Which owner is holding the tuner. For wording a message, never for gating.
     *
     * A control that is unavailable is unavailable for either reason, and anything
     * that gates on one of these alone offers something the other owner then undoes --
     * that is what tunerControlled() exists to prevent, and it stays the only reading
     * an affordance may bind to. These two are here so a message can name the reason
     * rather than say "something".
     */
    bool
    trunkingEnabled() const {
        return m_view.trunking_enabled;
    }

    bool
    scannerMode() const {
        return m_view.scanner_mode;
    }

    /**
     * @brief Whether the decoder currently has frame sync, held briefly.
     *
     * Held rather than sampled, because sync drops and returns between the 250 ms
     * polls and an instantaneous reading flickers; and held rather than latched,
     * because a lock that outlives the thing that produced it is worse than one
     * that flickers -- see dsd_app_shown_sync_update().
     *
     * Deliberately not call activity: a control channel carries no calls, and an
     * accepted retune ends both call slots anyway, so anything watching those
     * would read its own retune as a find.
     */
    bool
    syncedHere() const {
        return m_view.synced_here;
    }

    /**
     * @brief What the decoder locked onto here — "P25p1", "DMR", … — or empty.
     *
     * The protocol, not merely that there is one: on a band being walked, "DMR"
     * where P25 was expected is the answer to why nothing is being heard, and a
     * plain lock light would leave that invisible.
     */
    const QString&
    syncLabel() const {
        return m_view.sync_label;
    }

    /**
     * @brief Whether the lock here is on a protocol trunking can follow.
     *
     * What a control offering to hand the tuner to trunking needs: on M17 or
     * D-STAR there is no trunking to hand it to, and on noise there is nothing to
     * follow yet, so the offer would be a button that does nothing. Sync on a
     * trunked protocol is the weakest honest claim available here — the signalling
     * decides whether this carrier is really a control channel.
     */
    bool
    trunkableSync() const {
        return m_view.trunkable_sync;
    }

    /**
     * @brief Live front-end and decoder settings, for a panel that can change them.
     *
     * Read from the same options snapshot the commands mutate, so a control shows
     * where the engine actually is rather than what the UI last asked for — the
     * engine can refuse, and on Android the service outlives this process.
     *
     * decodeMode is a dsdneoUserDecodeMode; modulation is 0 for C4FM, 1 for QPSK
     * and 2 for GFSK, matching DSD_APP_CMD_MOD_SET's payload and dsd_state::rf_mod.
     */
    QString
    scanMode() const {
        return m_view.scan_mode;
    }

    int
    decodeMode() const {
        return m_view.decode_mode;
    }

    int
    modulation() const {
        return m_view.modulation;
    }

    int
    tunerGainDb() const {
        return m_view.tuner_gain_db;
    }

    /**
     * @brief The tuner gain the panel's buttons edit (issue #518 follow-up): under --trunk-scan the configured gain every
     * target without its own rtl_gain runs and the scan restores at each switch; otherwise tunerGainDb().
     */
    int
    configuredTunerGainDb() const {
        return m_view.tuner_gain_configured_db;
    }

    /** @brief Whether the parked trunk-scan target runs its own rtl_gain, so tunerGainDb() is the target's. */
    bool
    tunerGainRowOverride() const {
        return m_view.tuner_gain_row_override;
    }

    /** @brief The receive policy's verdict on current reception (issue #637). */
    QString
    receiveStatus() const {
        return m_view.receive_status;
    }

    /** @brief Whether a scan row is on air that the "this channel" editors can edit (issue #518). */
    bool
    scanRowActive() const {
        return m_view.scan_row_active;
    }

    /** @brief The name the editors give the row on air: a trunk target's id, a -Y row's name or "Ch N (F MHz)". */
    QString
    scanRowLabel() const {
        return m_view.scan_row_label;
    }

    /** @brief The row on air's identity, "scanner:session:row"; empty with none. */
    QString
    scanRowKey() const {
        return m_view.scan_row_key;
    }

    /** @brief The session-edit fields (DSD_SCAN_ROW_FIELD_*) the row on air can take. */
    int
    scanRowEditable() const {
        return m_view.scan_row_editable;
    }

    /** @brief The fields the row on air runs a session edit of. */
    int
    scanRowEdited() const {
        return m_view.scan_row_edited;
    }

    /** @brief The fields the row on air's list row sets itself. */
    int
    scanRowListed() const {
        return m_view.scan_row_listed;
    }

    /** @brief Whether the readings beside the row on air are that row's (one row scope in both snapshots). */
    bool
    scanRowSynced() const {
        return m_view.scan_row_synced;
    }

    double
    squelchDb() const {
        return m_view.squelch_db;
    }

    /**
     * @brief Whether the squelch is switched off rather than set low.
     *
     * squelchDb() bottoms out at the -120 dB display floor, which a threshold
     * genuinely set that low shares with a squelch that is not gating at all.
     * The panel needs to name the second case rather than print a number for it.
     */
    bool
    squelchOff() const {
        return m_view.squelch_off;
    }

    /**
     * @brief The configured squelch default, which the panel's buttons edit (issue #521).
     *
     * In the rtl_sql convention: 0 when off, otherwise the threshold in dB. Equal to
     * effectiveSquelchDb() unless a scan row or target overrides the squelch.
     */
    double
    configuredSquelchDb() const {
        return m_view.configured_squelch_db;
    }

    /** @brief The squelch in force on the row on air; 0 when off, otherwise dB. */
    double
    effectiveSquelchDb() const {
        return m_view.effective_squelch_db;
    }

    /**
     * @brief Whether the configured default gates nothing.
     *
     * The view's own decision (dsd_squelch_is_off()), not configuredSquelchDb() >= 0: a legacy
     * linear default at full scale also reads 0 dB, and it gates everything.
     */
    bool
    configuredSquelchOff() const {
        return m_view.configured_squelch_off;
    }

    /** @brief Whether the squelch in force on the row on air gates nothing. */
    bool
    effectiveSquelchOff() const {
        return m_view.effective_squelch_off;
    }

    /** @brief Whether the row or target on air sets its own squelch (--squelch-db). */
    bool
    squelchRowOverride() const {
        return m_view.squelch_row_override;
    }

    /** @brief Whether the squelch in force is the analog default nothing has replaced yet (issue #899). */
    bool
    squelchAnalogDefault() const {
        return m_view.squelch_analog_default;
    }

    /**
     * @brief The squelch readout as the terminal prints it, from dsd_app_squelch_view_format():
     * "-60.0 dB (row; default -80.0 dB)" under a row override, otherwise "-80.0 dB" or "off".
     * Empty without a radio input.
     */
    QString
    squelchReadout() const {
        return m_view.squelch_readout;
    }

    /** @brief Whether the configured default is the auto squelch; the buttons then step its margin. */
    bool
    configuredSquelchAuto() const {
        return m_view.configured_squelch_auto;
    }

    /** @brief Whether the configured default is the noise squelch; the buttons then step its quieting. */
    bool
    configuredSquelchNoise() const {
        return m_view.configured_squelch_noise;
    }

    /** @brief Whether the setting in force on the row on air is the noise squelch. */
    bool
    effectiveSquelchNoise() const {
        return m_view.effective_squelch_noise;
    }

    /**
     * @brief Whether the default may be the noise squelch: not on the AM monitor on its own (-fM, no scan running) of
     * an audio input, which refuses it (dsd_squelch_noise_has_no_fm()). A radio input's AM monitor takes it and runs
     * it as auto with the same margin (issue #899 D4), so a switch back to NFM runs Noise again.
     */
    bool
    squelchNoiseOffered() const {
        return m_view.squelch_noise_offered;
    }

    /**
     * @brief The configured margin over the learned floor (auto) or quieting (noise), in whole dB (3..30); a level
     * setting keeps the last one.
     */
    int
    configuredSquelchMarginDb() const {
        return m_view.configured_squelch_margin_db;
    }

    /**
     * @brief Whether the level the configured default keeps gates nothing: what dB goes back to from Auto. Unlike
     * configuredSquelchOff() it is read under an auto squelch too.
     */
    bool
    configuredSquelchLevelOff() const {
        return m_view.configured_squelch_level_off;
    }

    /** @brief Whether the configured level is Off or a whole dB from -120 to -1: one the app saves (issue #899). */
    bool
    configuredSquelchLevelWhole() const {
        return m_view.configured_squelch_level_whole;
    }

    /** @brief The configured level as that whole dB, or 0 for Off or a level that is not one. */
    int
    configuredSquelchLevelWholeDb() const {
        return m_view.configured_squelch_level_whole_db;
    }

    /** @brief The tag of the last tagged squelch request the decoder handled, applied or refused; 0 for none. */
    int
    configuredSquelchRequestAnswered() const {
        return m_view.configured_squelch_request_answered;
    }

    /** @brief Whether the decoder applied that request (false: refused, or none answered yet). */
    bool
    configuredSquelchRequestApplied() const {
        return m_view.configured_squelch_request_applied;
    }

    /**
     * @brief Whether the session runs on audio input (Pulse, a file, stdin, TCP, UDP), where the squelch is a level or
     * the noise squelch and the auto squelch does not run (issue #628).
     */
    bool
    squelchAudioInput() const {
        return m_view.squelch_audio_input;
    }

    /** @brief Whether the setting in force on the row on air is the auto squelch. */
    bool
    effectiveSquelchAuto() const {
        return m_view.effective_squelch_auto;
    }

    /** @brief Its margin or quieting, in whole dB. */
    int
    effectiveSquelchMarginDb() const {
        return m_view.effective_squelch_margin_db;
    }

    /**
     * @brief What the dynamic squelch in force shows, from dsd_app_squelch_view_dynamic_status(): "floor -78.3 dB",
     * "learning", "quieting 23 dB", "as auto: floor -78.3 dB", "off: no radio input", "off on digital" or "off: no
     * channel plan". Empty for a level.
     */
    QString
    squelchAutoStatus() const {
        return m_view.squelch_auto_status;
    }

    /** @brief Whether the dynamic squelch in force has its gate open (auto_gate_open or noise_gate_open). */
    bool
    squelchGateOpen() const {
        return m_view.squelch_gate_open;
    }

    /**
     * @brief The dongle's crystal correction, in parts per million.
     *
     * Adjustable live because a wrong one is not obvious at the point it is
     * entered: the symptom is a frequency offset the decoder cannot close, which
     * only shows up once there is a signal to look at.
     */
    int
    ppm() const {
        return m_view.ppm;
    }

    /**
     * @brief Structured call identity per slot, for the monitor's hero panel.
     *
     * The state values mirror CallLineState (0 none, 1 idle, 2 active, 3 recently
     * ended); the strings are display-ready so QML never parses a slot line.
     */
    int
    slot1CallState() const {
        return m_view.slot_call[0].state;
    }

    int
    slot2CallState() const {
        return m_view.slot_call[1].state;
    }

    /**
     * @brief Which slot the hero should show: 1, 2, or 0 when nothing is on the air.
     *
     * One-based to match the slotN* properties QML reads it against, so 0 falls out as
     * "neither". The rule itself lives in dsd_app_lead_slot() and is shared with the
     * Android notification, which has the same one-call-at-a-time problem.
     */
    int
    leadSlot() const {
        return m_view.lead_slot + 1;
    }

    /**
     * @brief Whether the carrier on air is two-slot TDMA (DMR, P25 Phase 2, X2-TDMA).
     *
     * A copy of the decoder's own verdict (dsd_state::tdma_carrier), set by a decoded frame and cleared at every
     * acquisition reset and carrier boundary; never a latch the UI keeps over older snapshots.
     */
    bool
    twoSlotCarrier() const {
        return m_view.two_slot_carrier;
    }

    /**
     * @brief Whether the engine is following a trunked voice channel (issue #786).
     *
     * dsd_opts_trunk_vc_followed(), read from the options snapshot of the same frame as the other trunk readings:
     * trunking on and a grant's voice channel tuned. Encrypted and data traffic count exactly when the engine follows
     * them. On a Hytera XPT site, whose calls start on the repeater the receiver is parked on, a slot's open call there
     * counts too. Site roaming holds a switch while this reads true; its wait cap lives with the roaming verdict, not
     * here.
     */
    bool
    callBusy() const {
        return m_view.call_busy;
    }

    const QString&
    slot1CallName() const {
        return m_view.slot_call[0].name;
    }

    const QString&
    slot2CallName() const {
        return m_view.slot_call[1].name;
    }

    /** @brief The scan channel the slot's call was heard on; empty when not scanning. */
    const QString&
    slot1Channel() const {
        return m_view.slot_call[0].channel;
    }

    const QString&
    slot2Channel() const {
        return m_view.slot_call[1].channel;
    }

    const QString&
    slot1TgText() const {
        return m_view.slot_call[0].tg_text;
    }

    const QString&
    slot2TgText() const {
        return m_view.slot_call[1].tg_text;
    }

    const QString&
    slot1SrcText() const {
        return m_view.slot_call[0].src_text;
    }

    const QString&
    slot2SrcText() const {
        return m_view.slot_call[1].src_text;
    }

    /**
     * @brief The call's dsd_call_kind (issue #773): a private call (3) headlines its other party, not a talkgroup.
     */
    int
    slot1CallKind() const {
        return m_view.slot_call[0].kind;
    }

    int
    slot2CallKind() const {
        return m_view.slot_call[1].kind;
    }

    /** @brief The target's own label (a private call's: the other radio's), whatever headlines the call; may be empty. */
    const QString&
    slot1TgLabel() const {
        return m_view.slot_call[0].tg_label;
    }

    const QString&
    slot2TgLabel() const {
        return m_view.slot_call[1].tg_label;
    }

    /** @brief The source radio's label alone, without its id; empty when no row names it. */
    const QString&
    slot1SrcLabel() const {
        return m_view.slot_call[0].src_label;
    }

    const QString&
    slot2SrcLabel() const {
        return m_view.slot_call[1].src_label;
    }

    /**
     * @brief The protocol's display name ("TETRA", "ProVoice", "X2-TDMA", ...): the headline of a call no party named.
     * Empty for analog, whose channel names its call.
     */
    const QString&
    slot1ProtocolLabel() const {
        return m_view.slot_call[0].protocol_label;
    }

    const QString&
    slot2ProtocolLabel() const {
        return m_view.slot_call[1].protocol_label;
    }

    /**
     * @brief Numeric talkgroup id per slot, 0 when the call has none.
     *
     * The tg_text properties are display strings — for M17/D-STAR/YSF/dPMR they
     * carry callsigns or dial strings that no command can act on. Commands that
     * need a talkgroup number (hold) read this instead and disable themselves
     * when it is 0, rather than parse a string that was never a number.
     */
    qulonglong
    slot1TgId() const {
        return m_view.slot_call[0].tg_id;
    }

    qulonglong
    slot2TgId() const {
        return m_view.slot_call[1].tg_id;
    }

    /**
     * The ID a Hold of the slot's call sends (dsd_app_slot_call::hold_id): its talkgroup or radio ID, or 0 where no
     * hold can name the call (a callsign family's address, a number past 24 bits, a call with no numeric target).
     * Hold offers itself on this, never on the TgId above, whose M17 address would reach holdTalkgroup()'s unsigned
     * int cut to its low 32 bits, an unrelated ID.
     */
    qulonglong
    slot1HoldId() const {
        return m_view.slot_call[0].hold_id;
    }

    qulonglong
    slot2HoldId() const {
        return m_view.slot_call[1].hold_id;
    }

    /**
     * The talkgroup a Skip of the slot's call skips (dsd_app_slot_call::skip_target), or 0 where the decoder's Skip
     * would act on nothing: QML offers Skip only on a positive value, and says why from slotNSkipRefusal otherwise.
     */
    qulonglong
    slot1SkipTarget() const {
        return m_view.slot_call[0].skip_target;
    }

    qulonglong
    slot2SkipTarget() const {
        return m_view.slot_call[1].skip_target;
    }

    /** As slotNSkipTarget, for Lock out / Avoid TG (dsd_app_slot_call::lockout_target). */
    qulonglong
    slot1LockoutTarget() const {
        return m_view.slot_call[0].lockout_target;
    }

    qulonglong
    slot2LockoutTarget() const {
        return m_view.slot_call[1].lockout_target;
    }

    /** Why slotNSkipTarget is 0: a dsd_app_call_action_refusal value (0 on a line with no call). */
    int
    slot1SkipRefusal() const {
        return m_view.slot_call[0].skip_refusal;
    }

    int
    slot2SkipRefusal() const {
        return m_view.slot_call[1].skip_refusal;
    }

    /** Why slotNLockoutTarget is 0: a dsd_app_call_action_refusal value (0 on a line with no call). */
    int
    slot1LockoutRefusal() const {
        return m_view.slot_call[0].lockout_refusal;
    }

    int
    slot2LockoutRefusal() const {
        return m_view.slot_call[1].lockout_refusal;
    }

    /** The call a Skip or Lock out of the slot is aimed at (shown_action_token.h). */
    const QString&
    slot1SkipAction() const {
        return m_view.slot_call[0].skip_action;
    }

    const QString&
    slot2SkipAction() const {
        return m_view.slot_call[1].skip_action;
    }

    const QString&
    slot1LockoutAction() const {
        return m_view.slot_call[0].lockout_action;
    }

    const QString&
    slot2LockoutAction() const {
        return m_view.slot_call[1].lockout_action;
    }

    bool
    slot1CallEmergency() const {
        return m_view.slot_call[0].emergency;
    }

    int
    slot1CallPriority() const {
        return m_view.slot_call[0].priority;
    }

    bool
    slot2CallEmergency() const {
        return m_view.slot_call[1].emergency;
    }

    int
    slot2CallPriority() const {
        return m_view.slot_call[1].priority;
    }

    bool
    slot1CallEnc() const {
        return m_view.slot_call[0].enc;
    }

    bool
    slot2CallEnc() const {
        return m_view.slot_call[1].enc;
    }

    /**
     * @brief "ALG 84 · KID 0001" for an encrypted call whose header decoded.
     *
     * Empty when the call is clear or the algorithm was never learned; the ENC
     * tag alone covers that case. What the terminal UI's slot line showed, so
     * an operator can tell AES from RC4 at a glance.
     */
    const QString&
    slot1EncText() const {
        return m_view.slot_call[0].enc_text;
    }

    const QString&
    slot2EncText() const {
        return m_view.slot_call[1].enc_text;
    }

    int
    slot1CallSeconds() const {
        return m_view.slot_call[0].seconds;
    }

    int
    slot2CallSeconds() const {
        return m_view.slot_call[1].seconds;
    }

    /**
     * @brief Whether the engine's audio output is muted.
     *
     * Engine truth, not a UI-side toggle mirror: the mute command only enqueues a
     * request, and the Android service (which owns the state) outlives the
     * Activity. A relaunched UI binds its Mute button to this and stays correct.
     */
    bool
    audioMuted() const {
        return m_view.audio_muted;
    }

    /** @brief Talkgroup the engine is holding on, 0 when no hold is set. */
    qulonglong
    heldTg() const {
        return m_view.held_tg;
    }

    bool
    persistTgLockouts() const {
        return m_view.persist_tg_lockouts;
    }

    qulonglong
    callSkipCount() const {
        return m_view.call_skip_count;
    }

    qulonglong
    temporaryTgAvoidCount() const {
        return m_view.temporary_tg_avoid_count;
    }

    QString
    tgPolicyContext() const {
        return m_view.tg_policy_context;
    }

    /**
     * @brief Targets the encrypted lockout is currently skipping.
     *
     * The ledger's size at the current key epoch, which is a count of targets
     * confirmed undecryptable from voice — not a count of refusals. A control
     * channel repeats a grant update every few hundred ms for a call in
     * progress, so counting refused grants reported hundreds where a handful of
     * transmissions had happened. This exists because a site that is almost
     * entirely encrypted otherwise presents as a decoder that stopped: the
     * control channel decodes, every grant is declined, and no call is logged.
     */
    int
    encLockoutCount() const {
        return m_view.enc_lockout_count;
    }

    int
    noFreqCount() const {
        return m_view.no_freq_count;
    }

    bool
    dmrTier3() const {
        return m_view.dmr_tier3;
    }

    bool
    dmrUserChannels() const {
        return m_view.dmr_user_channels;
    }

    /**
     * @brief Whether a scan rotation is running that hold and avoid can act on.
     *
     * The -Y scan list or the --trunk-scan target list. Plain trunking follows one
     * system and is not a rotation, and tunerControlled() is true for it too, so the
     * scan controls gate on this rather than on the tuner gate. False while the
     * operator has the scan paused (scanPaused()): there is nothing on air to hold.
     */
    bool
    scanRotationActive() const {
        return m_view.scan_rotation_active;
    }

    /**
     * @brief Which scan the session has, running or paused: 0 none, 1 the -Y channel scan, 2 --trunk-scan
     * (dsd_app_scan_kind, issue #671). A trunk scan lives until shutdown, so it stays 2 through a pause.
     */
    int
    scanKind() const {
        return m_view.scan_kind;
    }

    /**
     * @brief The operator paused the scan: a frequency entry, Go to or a tuner release took the tuner from it.
     *
     * The scan keeps its list, cursor, avoids and session edits and waits for a resume; it owns nothing meanwhile, so
     * tunerControlled() and scanRotationActive() are false. A -Y resume still waiting on its row's tune reads paused
     * too (see scanResumable()).
     */
    bool
    scanPaused() const {
        return m_view.scan_paused;
    }

    /** @brief A paused scan a resume would act on now: false while a -Y resume already waits on its row's tune. */
    bool
    scanResumable() const {
        return m_view.scan_resumable;
    }

    /** @brief The scan's size, running or paused: the trunk scan's targets or the -Y list's rows; 0 with no scan. */
    int
    scanEntryCount() const {
        return m_view.scan_entry_count;
    }

    /**
     * @brief The operator holds the tuner its automatic owner had: a paused scan, or a tuner release (Explore).
     *
     * Set by the decoder and cleared only by a resume or a new session, so it outlives a paused scan that is then
     * stopped. Calls heard meanwhile are stamped with it, and history files them as Exploring.
     */
    bool
    operatorTuned() const {
        return m_view.operator_tuned;
    }

    /** @brief Effective options have arrived; cleared scan flags alone are not authoritative. */
    bool
    optionsKnown() const {
        return m_view.options_known;
    }

    /** @brief The channel or target on air as Hold and Avoid name it to the decoder (shown_action_token.h). */
    const QString&
    scanAction() const {
        return m_view.scan_action;
    }

    /** @brief The operator hold on the channel or target on air, read from the engine. */
    bool
    scanHold() const {
        return m_view.scan_hold;
    }

    /** @brief Whether that hold is the one a frequency entry set (the scan-state view's entry_hold, issue #644). */
    bool
    scanEntryHold() const {
        return m_view.scan_entry_hold;
    }

    /** @brief Active trunk-scan identity, copied from the held snapshot. */
    QString
    scanTargetId() const {
        return m_view.scan_target_id;
    }

    QString
    scanTargetLabel() const {
        return m_view.scan_target_label;
    }

    int
    scanTargetOrdinal() const {
        return m_view.scan_target_ordinal;
    }

    int
    scanTargetCount() const {
        return m_view.scan_target_count;
    }

    int
    scanListCount() const {
        return m_view.scan_list_count;
    }

    int
    scanActiveList() const {
        return m_view.scan_active_list;
    }

    bool
    scanActiveListOff() const {
        return m_view.scan_active_list_off;
    }

    QVariantList
    scanTargetEligible() const {
        return m_view.scan_target_eligible;
    }

    int
    scanTargetOnAir() const {
        return m_view.scan_target_on_air;
    }

    int
    scanRotationOrdinal() const {
        return m_view.scan_rotation_ordinal;
    }

    int
    scanRotationCount() const {
        return m_view.scan_rotation_count;
    }

    /** @brief The session's trunk-scan lists to switch (issue #697). */
    ScanListToggleModel*
    scanListModel() {
        return &m_scanListModel;
    }

    /** @brief The avoided -Y rows or trunk-scan targets of the session (issue #672), in list order. */
    ScanAvoidListModel*
    scanAvoidModel() {
        return &m_scanAvoidModel;
    }

    /** @brief How many entries the list holds: 0 while it is not available. */
    int
    scanAvoidCount() const {
        return m_view.scan_avoid_count;
    }

    /** @brief The list is whole and built: its entries can be shown and put back. */
    bool
    scanAvoidsAvailable() const {
        return m_view.scan_avoids_available;
    }

    /** @brief scanAvoidCount is the exact number of avoided entries; false while the list is not available. */
    bool
    scanAvoidsTotalKnown() const {
        return m_view.scan_avoids_total_known;
    }

    /**
     * @brief The list and Clear are offered (the view's can_manage): a scan runs, entries exist, or the copy is
     * incomplete. Avoids a stopped -Y left behind, which the -T control-channel hunts still skip, count (issue #672 B1).
     */
    bool
    scanAvoidsManageable() const {
        return m_view.scan_avoids_manageable;
    }

    /**
     * @brief The receiver is parked on a --trunk-scan target the operator avoided,
     * because every alternate failed to retune. Never true under -Y.
     */
    bool
    scanTargetAvoided() const {
        return m_view.scan_target_avoided;
    }

    /**
     * @brief Whether there is a scan stay reason to show at all (#508).
     *
     * False whenever no rotation is running, and false for a rotation that has
     * published nothing yet. Decided in app-control, not here, so this panel, the
     * terminal row and Android cannot disagree about when the row appears.
     */
    bool
    scanTimingVisible() const {
        return m_view.scan_timing_visible;
    }

    /** @brief dsd_scan_stay_reason for the row on air; the phrase is its label. */
    int
    scanStayReason() const {
        return m_view.scan_stay_reason;
    }

    /** @brief "Following call", "Idle dwell", "Manual hold" -- why it is staying. */
    const QString&
    scanStayPhrase() const {
        return m_view.scan_stay_phrase;
    }

    /** @brief A window is counting down; without it the stay has no deadline to show. */
    bool
    scanTimerLive() const {
        return m_view.scan_timer_live;
    }

    /**
     * @brief Time left in the running window, in tenths of a second.
     *
     * scanTimingChanged fires only when the rendered tenth changes. Countdown
     * updates have their own signal so they do not refresh unrelated controls.
     * Truncated, so it never claims more time than is left.
     */
    int
    scanTimerRemainingDs() const {
        return m_view.scan_timer_remaining_ds;
    }

    /** @brief Full width of the running window, so the countdown reads as a fraction. */
    quint32
    scanTimerSpanMs() const {
        return m_view.scan_timer_span_ms;
    }

    /** @brief Effective idle dwell for this row, 0 when it is not worth showing. */
    int
    scanDwellMs() const {
        return m_view.scan_dwell_ms;
    }

    /** @brief DSD_APP_SCAN_DWELL_*: hidden, suspended under a hold, or paused by the operator. */
    int
    scanDwellState() const {
        return m_view.scan_dwell_state;
    }

    /** @brief Effective activity hold; 0 on trunked rows, which have none. */
    int
    scanHoldMs() const {
        return m_view.scan_hold_ms;
    }

    /** @brief The active protocol's effective hangtime budget for the current stay. */
    quint32
    scanHangMs() const {
        return m_view.scan_hang_ms;
    }

    /**
     * @brief Effective per-visit cap for this row (#507), 0 when no cap applies.
     *
     * Unlike the dwell, hold and hang budgets this one is not chosen by the stay
     * reason: it caps the visit whatever is on the air, so it reads out beside the
     * reason rather than in place of it.
     */
    int
    scanVisitMs() const {
        return m_view.scan_visit_ms;
    }

    /**
     * @brief Whether the cap is counting down right now.
     *
     * False while a hold suspends it and before the visit has anchored. The row has
     * to say so in words: a zero countdown reads as a visit that just ran out.
     */
    bool
    scanVisitLive() const {
        return m_view.scan_visit_live;
    }

    /** @brief Time left on the cap, in tenths; see scanTimerRemainingDs() for why. */
    int
    scanVisitRemainingDs() const {
        return m_view.scan_visit_remaining_ds;
    }

    /**
     * @brief dsd_scan_quiet_status the phrase shows (#834): the silent-channel skip checking the visit, or unable to.
     *
     * Already in scanStayPhrase ("Quiet check", "No check: tuner"); NONE where the phrase is the plain one.
     */
    int
    scanQuietStatus() const {
        return m_view.scan_quiet.status;
    }

    /** @brief dsd_scan_quiet_reason beside DSD_SCAN_QUIET_STATUS_NO_CHECK; NONE otherwise. */
    int
    scanQuietReason() const {
        return m_view.scan_quiet.reason;
    }

    /** @brief The full sentence for scanQuietStatus, for a screen reader; empty when there is none. */
    const QString&
    scanQuietText() const {
        return m_view.scan_quiet.text;
    }

    /** @brief Whether the TETRA rows belong on screen: the TETRA preset runs and a block has decoded. */
    bool
    tetraVisible() const {
        return m_view.tetra_visible;
    }

    /** @brief "TMO downlink · encrypted (TEA2)", "DMO direct · clear". */
    const QString&
    tetraModeText() const {
        return m_view.tetra_mode_text;
    }

    /** @brief The air interface is encrypted. */
    bool
    tetraEncrypted() const {
        return m_view.tetra_encrypted;
    }

    /** @brief "MCC 262 · MNC 1001 · LA 4097 · CC 25 · carrier 654"; empty until the network is known. */
    const QString&
    tetraNetworkText() const {
        return m_view.tetra_network_text;
    }

    /** @brief "class 2 · SCKN 3 · authentication · TEA1 reduced key", "DM-2-A · SCKN 5"; empty while unknown. */
    const QString&
    tetraSecurityText() const {
        return m_view.tetra_security_text;
    }

    /** @brief Where call following stands ("control channel", "traffic channel", "idle"); empty when not trunking. */
    const QString&
    tetraTrunkText() const {
        return m_view.tetra_trunk_text;
    }

    /** @brief Call following has tuned a traffic channel. */
    bool
    tetraOnTraffic() const {
        return m_view.tetra_on_traffic;
    }

    /** @brief The main carrier SYSINFO names, "carrier 321 · 392.0125 MHz"; empty until one is decoded. */
    const QString&
    tetraControlText() const {
        return m_view.tetra_control_text;
    }

    /** @brief The allocated traffic channel, "carrier 654 · TS 1,3 · 392.1250 MHz"; empty without one. */
    const QString&
    tetraTrafficText() const {
        return m_view.tetra_traffic_text;
    }

    /** @brief The last D-MM STATUS, "7 · MS frequency bands request"; empty until one is decoded. */
    const QString&
    tetraMmStatusText() const {
        return m_view.tetra_mm_status_text;
    }

    /** @brief The speech codec's health, "ready · 18 frames · 2 errors"; empty before any speech. */
    const QString&
    tetraCodecText() const {
        return m_view.tetra_codec_text;
    }

    /** @brief No codec, one that failed to load, or one whose last frames failed. */
    bool
    tetraCodecFault() const {
        return m_view.tetra_codec_fault;
    }

    /**
     * @brief Whether the received-tone row belongs on screen (#522).
     *
     * True while the analog FM monitor runs, which is when detection runs. Decided in
     * app-control, so this row and the terminal's Call Info line appear together.
     */
    bool
    rxToneVisible() const {
        return m_view.rx_tone_visible;
    }

    /** @brief DSD_APP_RX_TONE_*: hidden, no carrier, detecting, locked or none. */
    int
    rxToneStatus() const {
        return m_view.rx_tone_status;
    }

    /** @brief "CTCSS 100.0 Hz", "DCS D023N / D047I", "detecting", "none" or an em dash; empty when hidden. */
    const QString&
    rxToneText() const {
        return m_view.rx_tone_text;
    }

    /** @brief dsd_analog_tone_kind of a locked tone, 0 otherwise. */
    int
    rxToneKind() const {
        return m_view.rx_tone_kind;
    }

    /** @brief The locked CTCSS tone in tenths of a hertz, 0 otherwise. */
    int
    rxToneTenthsHz() const {
        return m_view.rx_tone_tenths_hz;
    }

    /** @brief The locked DCS code as its value (023 octal = 19), 0 otherwise: the first spelling shown. */
    int
    rxToneDcsCode() const {
        return m_view.rx_tone_dcs_code;
    }

    /**
     * @brief The locked DCS code is named in inverted polarity.
     *
     * Always false for the supported codes: every supported code's inverted signal is another
     * supported code's normal one, and that normal name is shown first. Kept because a code is
     * named with its polarity everywhere else (the publication, the formatters).
     */
    bool
    rxToneDcsInverted() const {
        return m_view.rx_tone_dcs_inverted;
    }

    /**
     * @brief The other supported spelling of the locked code's signal, shown second (047 for
     * D023N), 0 otherwise.
     *
     * A receiver cannot tell which of the two a transmitter was set to, so both are shown.
     */
    int
    rxToneDcsAliasCode() const {
        return m_view.rx_tone_dcs_alias_code;
    }

    /** @brief The second spelling is in inverted polarity: always true for a supported code. */
    bool
    rxToneDcsAliasInverted() const {
        return m_view.rx_tone_dcs_alias_inverted;
    }

    /** @brief A carrier is open (held through the decoder's short hangover). */
    bool
    rxToneCarrier() const {
        return m_view.rx_tone_carrier;
    }

    /**
     * @brief The tone policy in force, kept apart from what is received.
     *
     * "off", or the mode and its list ("allow 100.0 Hz/D023N"), with " (row; default X)", naming
     * the configured policy X it shadows, while a scan row's own policy runs (#527). The monitor's
     * Tone filter row binds to this, and nothing about the received tone ever changes it.
     */
    const QString&
    rxToneConfiguredText() const {
        return m_view.rx_tone_configured_text;
    }

    /** @brief Whether the Tone filter row belongs on screen: a policy in force where detection runs (#527). */
    bool
    toneFilterVisible() const {
        return m_view.tone_filter_visible;
    }

    /** @brief The policy's verdict on the carrier on air (dsd_analog_tone_gate); OFF with no carrier or policy. */
    int
    toneFilterGate() const {
        return m_view.tone_filter_gate;
    }

    /** @brief The verdict in words ("passing", "muted: checking tone", ...), empty with no carrier or policy. */
    const QString&
    toneFilterStatusText() const {
        return m_view.tone_filter_status_text;
    }

    /** @brief Whether the Tone filter row and its live editor belong on screen: detection runs, policy or none. */
    bool
    toneFilterEditable() const {
        return m_view.tone_filter_editable;
    }

    /** @brief Whether the scan row on air sets its own tone policy, which an edit of the configured one leaves in
        force. */
    bool
    toneFilterRowOverride() const {
        return m_view.tone_filter_row_override;
    }

    /** @brief The configured tone policy's mode (0 off, 1 allow, 2 block): what the editor opens on. */
    int
    toneFilterConfiguredMode() const {
        return m_view.tone_filter_configured_mode;
    }

    /** @brief The configured tone list as the parser reads it back ("100.0/D023I"), kept with off; empty for none. */
    const QString&
    toneFilterConfiguredList() const {
        return m_view.tone_filter_configured_list;
    }

    /**
     * @brief The engine's transient command acknowledgement, empty when none.
     *
     * Commands only enqueue a request; this is the engine saying what actually
     * happened ("Output: Muted", "Output: open failed"). Carried through the
     * snapshot with its expiry stamp, and cleared here when that stamp passes —
     * the display must not depend on the engine publishing again to take an
     * expired message down.
     */
    const QString&
    uiMessage() const {
        return m_view.ui_message;
    }

    /**
     * @brief The engine's count of the acknowledgements it has published (dsd_state::ui_msg_seq).
     *
     * An acknowledgement set again with the text already shown leaves uiMessage
     * unchanged; this still moves, so a screen tells a new answer from the old one.
     */
    quint32
    uiMessageSeq() const {
        return m_view.ui_message_seq;
    }

    /**
     * @brief The decode clock's wall-clock now, in milliseconds since the Unix epoch.
     *
     * The scale of a JavaScript time value, and in live decoding the viewer's own clock, but on the
     * decoder's timeline: what a call row's `when` is stamped on. QML compares decoded stamps
     * against this rather than the JavaScript clock, so a call's age follows the decoder's clock,
     * not the viewer's. The history's session views read no clock (CallHistoryModel::session()).
     * Pure UI timers stay on real time.
     *
     * Read live on every access. decodeNowMsChanged is a re-render cue raised from refresh()
     * whenever the whole second has moved, so a binding on it follows decode time between the
     * screens' own minute ticks.
     */
    qlonglong decodeNowMs() const;

    /** Corrected errors per voice frame, never a bit-error percentage. */
    bool
    qualityValid() const {
        return m_view.quality.valid;
    }

    bool
    voiceErrsValid() const {
        return m_view.voice_errs.valid;
    }

    double
    voiceErrsPerFrame() const {
        return m_view.voice_errs.errs_per_frame;
    }

    int
    voiceErrsSamples() const {
        return m_view.voice_errs.samples;
    }

    bool
    slot1VoiceErrsValid() const {
        return m_view.quality.p2_voice[0].valid;
    }

    double
    slot1VoiceErrsPerFrame() const {
        return m_view.quality.p2_voice[0].errs_per_frame;
    }

    int
    slot1VoiceErrsSamples() const {
        return m_view.quality.p2_voice[0].samples;
    }

    bool
    slot2VoiceErrsValid() const {
        return m_view.quality.p2_voice[1].valid;
    }

    double
    slot2VoiceErrsPerFrame() const {
        return m_view.quality.p2_voice[1].errs_per_frame;
    }

    int
    slot2VoiceErrsSamples() const {
        return m_view.quality.p2_voice[1].samples;
    }

    bool
    ccFecValid() const {
        return m_view.quality.cc_fec.valid;
    }

    double
    ccFecOkPct() const {
        return m_view.quality.cc_fec.ok_pct;
    }

    bool
    voiceFecValid() const {
        return m_view.quality.voice_fec.valid;
    }

    double
    voiceFecOkPct() const {
        return m_view.quality.voice_fec.ok_pct;
    }

    bool
    rsValid() const {
        return m_view.quality.rs.valid;
    }

    double
    rsOkPct() const {
        return m_view.quality.rs.ok_pct;
    }

    qulonglong
    ccFecOk() const {
        return m_view.quality.cc_fec.ok;
    }

    qulonglong
    ccFecErr() const {
        return m_view.quality.cc_fec.err;
    }

    bool
    lastFrameErrsValid() const {
        return m_view.last_frame.valid;
    }

    int
    lastFrameErrs() const {
        return m_view.last_frame.errs;
    }

    int
    lastFrameErrs2() const {
        return m_view.last_frame.errs2;
    }

    /**
     * @brief The receiver the session runs on, named as the Qt start path names a source.
     *
     * `sourceType` is "usb" (an RTL-SDR), "airspy" or "rtltcp", the last with the `host` and `port` the engine parsed
     * from the spec. Empty off a radio input and for the radio inputs no Qt start offers (SoapySDR, an I/Q replay),
     * and cleared with the other readings when the session stops. Read from the options snapshot the tick holds, so a
     * screen reattaching to a running session (Activity recreation) learns the receiver from the session itself.
     */
    QVariantMap
    radioSource() const {
        return m_view.radio_source;
    }

    QVariantMap
    airspy() const {
        return m_view.airspy;
    }

    /**
     * @brief Re-read the boundary. Call from the UI poll tick only.
     *
     * Takes the snapshots rather than fetching them so that one frame is built from
     * one generation: fetching here as well would consume a second time, and a
     * publish in between would leave the readings and the call lines disagreeing.
     *
     * On a new scan target the old target's latches go first, and the frame is still
     * published once: clearing and then refreshing would swing every reading to its
     * default and back on each hop, and each swing reaches accessibility as events
     * (issue #782).
     *
     * @param opts_snapshot Options snapshot, or nullptr before the first publish.
     * @param snapshot      State snapshot, or nullptr before the first publish.
     * @param new_target    The scan rotation moved to another target since the last frame.
     * @param command_session The decoder run (dsd_app_command_session_generation()), which the input level's recent
     *                      warning belongs to.
     */
    void refresh(const dsd_opts* opts_snapshot, const dsd_state* snapshot, bool new_target = false,
                 quint64 command_session = 0);

    int
    configuredForce() const {
        return m_view.configured_force;
    }

    int
    effectiveForce() const {
        return m_view.effective_force;
    }

    QString
    keyProfileRef() const {
        return m_view.key_profile_ref;
    }

    QString
    keyEpoch() const {
        return QString::number(m_view.key_epoch);
    }

    bool
    automaticKeys() const {
        return m_view.automatic_keys;
    }

    bool
    directKeys() const {
        return m_view.direct_keys;
    }

    QVariantList
    decryptionSlots() const {
        return m_view.decryption_slots;
    }

    /**
     * @brief Return every reading to its unknown state.
     *
     * Nothing upstream invalidates on stop: the telemetry hooks are torn down, so the
     * redraw flag never rises again and refresh() is never called, leaving the last
     * live SNR and carrier lock on screen for a decoder that is no longer running.
     * Showing nothing is honest; showing the readings from a minute ago is not.
     */
    void clear();
    /**
     * @brief Names for the scan channels a call can be heard on: a trunk-scan target's id (the app writes each entry's
     * uid) to the name the operator gave it. A call with no name of its own is named by its channel, and an id is not
     * a name a person recognises (issue #671). Ids not in @p names show as they are.
     */
    Q_INVOKABLE void setChannelNames(const QVariantMap& names);

  Q_SIGNALS:
    void siteChanged();
    void qualityChanged();
    void tunerChanged();
    void slot1Changed();
    void slot2Changed();
    void leadSlotChanged();
    void twoSlotCarrierChanged();
    void callBusyChanged();
    void controlChanged();
    void scanTimingChanged();
    void scanAvoidsChanged();
    void rxToneChanged();
    void rxToneConfiguredTextChanged();
    void toneFilterChanged();
    void toneFilterSettingChanged();
    void tetraChanged();
    void inputLevelChanged();
    void uiMessageChanged();
    void uiMessageSeqChanged();
    void decodeNowMsChanged();

  private:
    /**
     * @brief Everything the model publishes, as one comparable value.
     *
     * Grouped so a refresh can build the new frame, compare it group by group and
     * signal only the groups that moved -- a decoder sitting idle publishes
     * nothing new for minutes at a time, and on a phone every needless binding
     * re-evaluation is work the battery pays for.
     *
     * It also gives clear() a single definition of "unknown": default-construct one
     * and assign it, rather than resetting members by hand and leaving the next
     * field added to be forgotten in one of the two places.
     */
    /** @brief One slot's structured call identity; see the slotNCall* properties. */
    struct SlotCall {
        int state = 0; // CallLineState values: 0 none, 1 idle, 2 active, 3 ended
        QString name;
        QString tg_text;
        QString src_text;
        QString tg_label;              // the target's own label, whatever headlines the call
        QString src_label;             // the source radio's label alone
        QString protocol_label;        // the protocol's display name; empty for analog
        QString channel;               // scan channel the call was heard on, empty when not scanning
        QString enc_text;              // "ALG 84 · KID 0001", empty when clear or unlearned
        qulonglong tg_id = 0;          // numeric talkgroup, 0 when the call has none
        qulonglong hold_id = 0;        // the ID a Hold sends, 0 when the call cannot be held
        qulonglong skip_target = 0;    // the talkgroup a Skip acts on, 0 when it acts on nothing
        qulonglong lockout_target = 0; // the talkgroup a Lock out acts on, 0 when it acts on nothing
        QString skip_action;           // the call a Skip names to the decoder (shown_action_token.h)
        QString lockout_action;        // the call a Lock out names to the decoder
        int skip_refusal = 0;          // dsd_app_call_action_refusal: why skip_target is 0
        int lockout_refusal = 0;       // dsd_app_call_action_refusal: why lockout_target is 0
        int kind = 0;                  // dsd_call_kind
        bool enc = false;
        bool emergency = false;
        int priority = 0;
        int seconds = 0;
        double started_m = 0.0;    // Lead ranking only; displayed duration equality uses seconds.
        bool identityless = false; // Lead ranking only: the line names no party (dsd_app_slot_call::identityless).

        // Every shown field, compared as one tuple.
        bool
        operator==(const SlotCall& other) const {
            return std::tie(state, name, tg_text, src_text, channel, enc_text, tg_id, hold_id, skip_target,
                            lockout_target, skip_refusal, lockout_refusal, enc, seconds, emergency, priority, kind,
                            tg_label, src_label, protocol_label, skip_action, lockout_action)
                   == std::tie(other.state, other.name, other.tg_text, other.src_text, other.channel, other.enc_text,
                               other.tg_id, other.hold_id, other.skip_target, other.lockout_target, other.skip_refusal,
                               other.lockout_refusal, other.enc, other.seconds, other.emergency, other.priority,
                               other.kind, other.tg_label, other.src_label, other.protocol_label, other.skip_action,
                               other.lockout_action);
        }
    };

    struct SiteView {
        double ccFreqHz = 0;
        double vcFreqHz = 0;
        QString siteProtocol = {};
        QString p25Phase2Seed = {};
        QString dmrSiteText = {};
        QString nxdnLocationCategory = {};
        QString edacsSiteText = {};
        QString dmrBrand = {};
        QString siteLine = {};
        QStringList carrierIdentityTokens = {};
        QString carrierIdentityProtocol = {};
        QString carrierIdentityText = {};
        int p25Nac = 0;
        int p25Wacn = 0;
        int p25SysId = 0;
        int p25Rfss = 0;
        int p25Site = 0;
        int p25Lra = 0;
        int dmrColorCode = -1;
        int dmrRestLsn = 0;
        int dmrXptFreeLcn = -1;
        int nxdnRan = -1;
        int nxdnSysCode = 0;
        int nxdnSiteCode = 0;
        int edacsSystem = -1;
        int edacsArea = -1;
        int edacsCcLcn = -1;
        int dmrT3Syscode = -1;
        int siteAccessCode = -1;
        int tetraSiteMcc = -1;
        int tetraSiteMnc = -1;
        int tetraSiteLa = -1;
        bool p25NacValid = false;
        bool p25WacnValid = false;
        bool p25SysIdValid = false;
        bool p25LraValid = false;
        bool p25Phase2ParamsReady = false;
        bool p25Phase2SeedSet = false;
        bool siteConfirmed = false;
        bool carrierIdentityLive = false;
        bool dmrRasDetected = false;
        bool dmrRasUnverified = false;
        bool dmrRasNeedsRelaxed = false;
        bool operator==(const SiteView& other) const;
    };

    /* The silent-channel skip's status on the Scan Timing row (#834), compared as one so scanTimingEquals() stays under
       the complexity ceiling. */
    struct ScanQuiet {
        int status = 0;
        int reason = 0;
        QString text;

        bool
        operator==(const ScanQuiet& other) const {
            return status == other.status && reason == other.reason && text == other.text;
        }
    };

    struct View {
        QVariantMap airspy;
        QVariantMap radio_source;
        /* Group equally aligned fields; this private value is copied on each
         * refresh and is never serialized or initialized by member position. */
        double snr_db = 0.0;
        double cfo_hz = 0.0;
        double center_freq_hz = 0.0;
        double squelch_db = 0.0;
        double configured_squelch_db = 0.0;
        double effective_squelch_db = 0.0;
        qulonglong held_tg = 0;
        qulonglong temporary_tg_avoid_count = 0;
        qulonglong call_skip_count = 0;
        quint64 key_epoch = 0;
        dsd_app_voice_errs voice_errs{};
        QString tg_policy_context;
        QString tuner_gain_text;
        QString sync_label;
        QString scan_mode;
        QString ui_message;
        quint32 ui_message_seq = 0;
        InputLevelReadout::Value input_level;
        QString squelch_readout;
        QString squelch_auto_status;
        bool squelch_gate_open = false;
        QString analog_bandwidth_reading;
        QString nfm_bandwidth_unset_text;
        QString am_bandwidth_unset_text;
        QString key_profile_ref;
        QVariantList decryption_slots;
        QString scan_target_id;
        QString scan_target_label;
        /* #508: the stay reason and the live window, copied from the app-control view. */
        QString scan_stay_phrase;
        /* #522/#523: the received tone or code and, separately, the configured policy. */
        QString rx_tone_text;
        QString rx_tone_configured_text;
        /* #527: the Tone filter row's visibility and the policy's verdict on the carrier on air. */
        QString tone_filter_status_text;
        QString tone_filter_configured_list;
        /* The TETRA rows, copied from the app-control view. */
        QString tetra_mode_text;
        QString tetra_network_text;
        QString tetra_security_text;
        QString tetra_trunk_text;
        QString tetra_control_text;
        QString tetra_traffic_text;
        QString tetra_mm_status_text;
        QString tetra_codec_text;
        /* #518: the scan row on air for the "this channel" editors. */
        QString scan_row_label;
        QString scan_row_key;
        QString receive_status;
        dsd_app_p25_quality quality{};
        /* Slot views and lead ranking share the canonical slot count. */
        SlotCall slot_call[DSD_CALL_STATE_SLOT_COUNT];
        SiteView site;
        int lead_slot = -1;
        int channel_bandwidth_hz = 0;
        int analog_bandwidth_hz = 0;
        int analog_bandwidth_configured_hz = 0;
        int analog_bandwidth_setting_hz = 0;
        int nfm_bandwidth_configured_hz = 0;
        int am_bandwidth_configured_hz = 0;
        int analog_bandwidth_max_hz = 0;
        /* Issue #621: the width an unset setting of each kind stands for, and how the session spells it. */
        int nfm_bandwidth_unset_hz = 0;
        int am_bandwidth_unset_hz = 0;
        int decode_mode = 0;
        int configured_force = 0;
        int effective_force = 0;
        int modulation = 0;
        int tuner_gain_db = 0;
        int tuner_gain_configured_db = 0;
        int configured_squelch_margin_db = 0;
        int configured_squelch_level_whole_db = 0;
        int configured_squelch_request_answered = 0;
        int effective_squelch_margin_db = 0;
        int ppm = 0;
        int enc_lockout_count = 0;
        int no_freq_count = 0;
        bool dmr_tier3 = false;
        bool dmr_user_channels = false;
        int scan_avoid_count = 0;
        int scan_target_ordinal = 0;
        int scan_target_count = 0;
        int scan_list_count = 0;
        int scan_active_list = 0;
        bool scan_active_list_off = false;
        QVariantList scan_target_eligible;
        int scan_target_on_air = -1;
        int scan_rotation_ordinal = 0;
        int scan_rotation_count = 0;
        int scan_kind = 0;
        int scan_entry_count = 0;
        int scan_stay_reason = 0;
        int scan_timer_remaining_ds = 0;
        quint32 scan_timer_span_ms = 0;
        int scan_dwell_ms = 0;
        int scan_dwell_state = 0;
        int scan_hold_ms = 0;
        quint32 scan_hang_ms = 0;
        /* #507: the per-visit cap for the row on air, and whether it is counting. */
        int scan_visit_ms = 0;
        int scan_visit_remaining_ds = 0;
        ScanQuiet scan_quiet;
        int rx_tone_status = 0;
        int rx_tone_kind = 0;
        int rx_tone_tenths_hz = 0;
        int rx_tone_dcs_code = 0;
        int rx_tone_dcs_alias_code = 0;
        int tone_filter_gate = 0;
        /* #527: the live editor -- reachable, shadowed by a row -- and the configured policy it opens on. */
        int tone_filter_configured_mode = 0;
        int scan_row_editable = 0;
        int scan_row_edited = 0;
        int scan_row_listed = 0;
        dsd_app_frame_errs last_frame{};
        bool two_slot_carrier = false;
        bool call_busy = false;
        /* Keep flags together so additions do not leave padding between the larger fields. */
        bool automatic_keys = false;
        bool direct_keys = false;
        bool analog_bandwidth_row_active = false;
        bool analog_bandwidth_row_override = false;
        bool analog_bandwidth_am = false;
        bool peer_passband = false;
        bool passband_in_force = false;
        bool tuner_gain_row_override = false;
        bool configured_squelch_auto = false;
        bool effective_squelch_auto = false;
        bool configured_squelch_noise = false;
        bool effective_squelch_noise = false;
        bool squelch_noise_offered = false;
        bool configured_squelch_level_off = false;
        bool configured_squelch_level_whole = false;
        bool squelch_audio_input = false;
        bool persist_tg_lockouts = true;
        bool snr_valid = false;
        bool carrier_lock = false;
        bool radio_input = false;
        bool stream_active = false;
        bool analog_bandwidth_dsp_limited = false;
        bool nfm_bandwidth_offered = false;
        bool am_bandwidth_offered = false;
        bool synced_here = false;
        bool trunkable_sync = false;
        bool squelch_off = false;
        bool squelch_row_override = false;
        bool squelch_analog_default = false;
        bool configured_squelch_request_applied = false;
        bool configured_squelch_off = false;
        bool effective_squelch_off = false;
        bool audio_muted = false;
        bool tuner_controlled = false;
        bool replay_input = false;
        bool played_input = false;
        bool iq_capture_active = false;
        QString iq_capture_path;
        qint64 iq_capture_max_bytes = 0;
        bool tunable = false;
        bool trunking_enabled = false;
        bool scanner_mode = false;
        bool options_known = false;
        bool scan_rotation_active = false;
        bool scan_paused = false;
        bool scan_resumable = false;
        bool operator_tuned = false;
        QString scan_action = {}; // what the scan's Hold and Avoid name to the decoder (shown_action_token.h)
        bool scan_hold = false;
        bool scan_entry_hold = false;
        bool scan_target_avoided = false;
        /* Issue #672: a cleared model has no store, which the view reads as whole and empty. */
        bool scan_avoids_available = true;
        bool scan_avoids_total_known = true;
        bool scan_avoids_manageable = false;
        bool scan_timing_visible = false;
        bool scan_timer_live = false;
        bool scan_visit_live = false;
        bool rx_tone_dcs_inverted = false;
        bool rx_tone_dcs_alias_inverted = false;
        bool rx_tone_visible = false;
        bool rx_tone_carrier = false;
        bool tone_filter_visible = false;
        bool tone_filter_editable = false;
        bool tone_filter_row_override = false;
        bool scan_row_active = false;
        bool scan_row_synced = false;
        bool relaxed_crc_configured = false;
        bool relaxed_crc_effective = false;
        bool relaxed_crc_row_override = false;
        bool tetra_visible = false;
        bool tetra_encrypted = false;
        bool tetra_on_traffic = false;
        bool tetra_codec_fault = false;

        bool operator==(const View& other) const;
        bool qualityEquals(const View& other) const;

        /* Exact comparison is right for the two doubles: they are carried through
         * unmodified from the metrics boundary, so "unchanged" means the identical
         * bits arrived again, not that two computations landed close together. A
         * tolerance here would suppress small real movements instead. */
        bool
        tunerEquals(const View& other) const {
            return snr_db == other.snr_db && snr_valid == other.snr_valid && carrier_lock == other.carrier_lock
                   && cfo_hz == other.cfo_hz && tuner_gain_text == other.tuner_gain_text
                   && radio_input == other.radio_input && stream_active == other.stream_active
                   && center_freq_hz == other.center_freq_hz && channel_bandwidth_hz == other.channel_bandwidth_hz
                   && analogChannelEquals(other) && synced_here == other.synced_here && sync_label == other.sync_label
                   && trunkable_sync == other.trunkable_sync;
        }

        /* The analog channel width in force (#525) rides tunerChanged with the rest; split out only so the
           comparison stays under the complexity ceiling. */
        bool
        analogChannelEquals(const View& other) const {
            return analog_bandwidth_hz == other.analog_bandwidth_hz
                   && analog_bandwidth_dsp_limited == other.analog_bandwidth_dsp_limited
                   && analog_bandwidth_max_hz == other.analog_bandwidth_max_hz
                   && analog_bandwidth_reading == other.analog_bandwidth_reading
                   && analog_bandwidth_row_active == other.analog_bandwidth_row_active
                   && analog_bandwidth_row_override == other.analog_bandwidth_row_override
                   && analog_bandwidth_am == other.analog_bandwidth_am
                   && nfm_bandwidth_offered == other.nfm_bandwidth_offered
                   && am_bandwidth_offered == other.am_bandwidth_offered && peer_passband == other.peer_passband
                   && passband_in_force == other.passband_in_force;
        }

        /* The configured widths the controls edit, and what an unset one stands for (#621), ride controlChanged; split
           out of radioControlsEqual so it stays under the complexity ceiling. */
        bool
        analogSettingEquals(const View& other) const {
            return analog_bandwidth_configured_hz == other.analog_bandwidth_configured_hz
                   && analog_bandwidth_setting_hz == other.analog_bandwidth_setting_hz
                   && nfm_bandwidth_configured_hz == other.nfm_bandwidth_configured_hz
                   && am_bandwidth_configured_hz == other.am_bandwidth_configured_hz
                   && nfm_bandwidth_unset_hz == other.nfm_bandwidth_unset_hz
                   && am_bandwidth_unset_hz == other.am_bandwidth_unset_hz
                   && nfm_bandwidth_unset_text == other.nfm_bandwidth_unset_text
                   && am_bandwidth_unset_text == other.am_bandwidth_unset_text;
        }

        /* Issue #697: the session's lists and the rotation's place among the lists that are on, with the scan
           controls on controlChanged. */
        bool
        scanListsEquals(const View& other) const {
            return scan_list_count == other.scan_list_count && scan_active_list == other.scan_active_list
                   && scan_active_list_off == other.scan_active_list_off
                   && scan_target_eligible == other.scan_target_eligible
                   && scan_target_on_air == other.scan_target_on_air
                   && scan_rotation_ordinal == other.scan_rotation_ordinal
                   && scan_rotation_count == other.scan_rotation_count;
        }

        bool
        scanHoldEquals(const View& other) const {
            return scan_action == other.scan_action && scan_hold == other.scan_hold
                   && scan_entry_hold == other.scan_entry_hold;
        }

        /* The scan controls (#380) ride controlChanged with the rest; split out only so
           neither comparison outgrows the complexity ceiling as readings are added. */
        bool
        scanControlEquals(const View& other) const {
            return options_known == other.options_known && scan_target_id == other.scan_target_id
                   && scan_target_label == other.scan_target_label && scan_target_ordinal == other.scan_target_ordinal
                   && scan_target_count == other.scan_target_count && scan_rotation_active == other.scan_rotation_active
                   && scanListsEquals(other) && scanHoldEquals(other)
                   && scan_target_avoided == other.scan_target_avoided && scan_kind == other.scan_kind
                   && scan_paused == other.scan_paused && scan_resumable == other.scan_resumable
                   && scan_entry_count == other.scan_entry_count && operator_tuned == other.operator_tuned;
        }

        /* Issue #672: the avoid list's reading, on its own signal. The rows themselves are the list model's. */
        bool
        scanAvoidsEquals(const View& other) const {
            return scan_avoid_count == other.scan_avoid_count && scan_avoids_available == other.scan_avoids_available
                   && scan_avoids_total_known == other.scan_avoids_total_known
                   && scan_avoids_manageable == other.scan_avoids_manageable;
        }

        /* The scan timing row and the avoid list, each on its own signal (publish()). */
        bool
        scanReadingsEqual(const View& other) const {
            return scanTimingEquals(other) && scanAvoidsEquals(other);
        }

        /* Countdown updates notify only the scan timing row. */
        bool
        scanTimingEquals(const View& other) const {
            return scan_timing_visible == other.scan_timing_visible && scan_stay_reason == other.scan_stay_reason
                   && scan_stay_phrase == other.scan_stay_phrase && scan_timer_live == other.scan_timer_live
                   && scan_timer_remaining_ds == other.scan_timer_remaining_ds
                   && scan_timer_span_ms == other.scan_timer_span_ms && scan_dwell_ms == other.scan_dwell_ms
                   && scan_dwell_state == other.scan_dwell_state && scan_hold_ms == other.scan_hold_ms
                   && scan_hang_ms == other.scan_hang_ms && scan_visit_ms == other.scan_visit_ms
                   && scan_visit_live == other.scan_visit_live
                   && scan_visit_remaining_ds == other.scan_visit_remaining_ds && scan_quiet == other.scan_quiet;
        }

        /* The received group only; the configured text has its own signal and comparison. */
        bool
        rxToneEquals(const View& other) const {
            return rx_tone_visible == other.rx_tone_visible && rx_tone_status == other.rx_tone_status
                   && rx_tone_text == other.rx_tone_text && rx_tone_kind == other.rx_tone_kind
                   && rx_tone_tenths_hz == other.rx_tone_tenths_hz && rx_tone_dcs_code == other.rx_tone_dcs_code
                   && rx_tone_dcs_inverted == other.rx_tone_dcs_inverted
                   && rx_tone_dcs_alias_code == other.rx_tone_dcs_alias_code
                   && rx_tone_dcs_alias_inverted == other.rx_tone_dcs_alias_inverted
                   && rx_tone_carrier == other.rx_tone_carrier;
        }

        /* The TETRA rows, on their own signal. */
        bool
        tetraEquals(const View& other) const {
            return tetra_visible == other.tetra_visible && tetra_mode_text == other.tetra_mode_text
                   && tetra_encrypted == other.tetra_encrypted && tetra_network_text == other.tetra_network_text
                   && tetra_security_text == other.tetra_security_text && tetra_trunk_text == other.tetra_trunk_text
                   && tetra_on_traffic == other.tetra_on_traffic && tetra_control_text == other.tetra_control_text
                   && tetra_traffic_text == other.tetra_traffic_text
                   && tetra_mm_status_text == other.tetra_mm_status_text && tetra_codec_text == other.tetra_codec_text
                   && tetra_codec_fault == other.tetra_codec_fault;
        }

        bool
        toneFilterEquals(const View& other) const {
            return tone_filter_visible == other.tone_filter_visible && tone_filter_gate == other.tone_filter_gate
                   && tone_filter_status_text == other.tone_filter_status_text
                   && tone_filter_editable == other.tone_filter_editable
                   && tone_filter_row_override == other.tone_filter_row_override;
        }

        bool
        toneFilterSettingEquals(const View& other) const {
            return tone_filter_configured_mode == other.tone_filter_configured_mode
                   && tone_filter_configured_list == other.tone_filter_configured_list;
        }

        bool
        decryptionEquals(const View& other) const {
            return configured_force == other.configured_force && effective_force == other.effective_force
                   && key_profile_ref == other.key_profile_ref && key_epoch == other.key_epoch
                   && automatic_keys == other.automatic_keys && direct_keys == other.direct_keys
                   && decryption_slots == other.decryption_slots;
        }

        bool
        radioControlsEqual(const View& other) const {
            return modulation == other.modulation && tuner_gain_db == other.tuner_gain_db
                   && tuner_gain_configured_db == other.tuner_gain_configured_db
                   && tuner_gain_row_override == other.tuner_gain_row_override && squelch_db == other.squelch_db
                   && squelch_off == other.squelch_off && ppm == other.ppm && airspy == other.airspy
                   && radio_source == other.radio_source && squelchOverrideEquals(other) && analogSettingEquals(other)
                   && scanRowEquals(other);
        }

        bool
        scanRowEquals(const View& other) const {
            return scan_row_active == other.scan_row_active && scan_row_label == other.scan_row_label
                   && scan_row_key == other.scan_row_key && scan_row_editable == other.scan_row_editable
                   && scan_row_edited == other.scan_row_edited && scan_row_listed == other.scan_row_listed
                   && scan_row_synced == other.scan_row_synced;
        }

        /* The configured/effective pair is whole-dB configuration, not a measurement, so a
         * difference below a millionth of a dB is the same setting. */
        bool
        squelchSettingEquals(const View& other) const {
            return std::fabs(configured_squelch_db - other.configured_squelch_db) < 1e-6
                   && std::fabs(effective_squelch_db - other.effective_squelch_db) < 1e-6
                   && configured_squelch_off == other.configured_squelch_off
                   && effective_squelch_off == other.effective_squelch_off
                   && configured_squelch_auto == other.configured_squelch_auto
                   && configured_squelch_margin_db == other.configured_squelch_margin_db
                   && effective_squelch_auto == other.effective_squelch_auto
                   && effective_squelch_margin_db == other.effective_squelch_margin_db
                   && configured_squelch_noise == other.configured_squelch_noise
                   && effective_squelch_noise == other.effective_squelch_noise
                   && configured_squelch_level_off == other.configured_squelch_level_off
                   && configured_squelch_level_whole == other.configured_squelch_level_whole
                   && configured_squelch_level_whole_db == other.configured_squelch_level_whole_db;
        }

        bool
        squelchOverrideEquals(const View& other) const {
            return squelchSettingEquals(other) && squelch_row_override == other.squelch_row_override
                   && squelch_analog_default == other.squelch_analog_default && squelch_readout == other.squelch_readout
                   && configured_squelch_request_answered == other.configured_squelch_request_answered
                   && configured_squelch_request_applied == other.configured_squelch_request_applied
                   && squelch_noise_offered == other.squelch_noise_offered
                   && squelch_audio_input == other.squelch_audio_input
                   && squelch_auto_status == other.squelch_auto_status && squelch_gate_open == other.squelch_gate_open;
        }

        /** @brief The slot calls, the lead slot, the two-slot verdict and callBusy. */
        bool
        slotCallsEqual(const View& other) const {
            return slot_call[0] == other.slot_call[0] && slot_call[1] == other.slot_call[1]
                   && lead_slot == other.lead_slot && two_slot_carrier == other.two_slot_carrier
                   && call_busy == other.call_busy;
        }

        bool
        tgLockoutsEqual(const View& other) const {
            return persist_tg_lockouts == other.persist_tg_lockouts
                   && temporary_tg_avoid_count == other.temporary_tg_avoid_count
                   && call_skip_count == other.call_skip_count && tg_policy_context == other.tg_policy_context;
        }

        bool
        controlEquals(const View& other) const {
            return receive_status == other.receive_status && audio_muted == other.audio_muted
                   && held_tg == other.held_tg && enc_lockout_count == other.enc_lockout_count && dmrTier3Equals(other)
                   && inputKindEquals(other) && trunking_enabled == other.trunking_enabled
                   && scanner_mode == other.scanner_mode && scanControlEquals(other) && scan_mode == other.scan_mode
                   && decode_mode == other.decode_mode && decryptionEquals(other) && radioControlsEqual(other)
                   && tgLockoutsEqual(other) && relaxedCrcEquals(other);
        }

        bool
        dmrTier3Equals(const View& other) const {
            return no_freq_count == other.no_freq_count && dmr_tier3 == other.dmr_tier3
                   && dmr_user_channels == other.dmr_user_channels;
        }

        bool
        inputKindEquals(const View& other) const {
            return tuner_controlled == other.tuner_controlled && replay_input == other.replay_input
                   && played_input == other.played_input && tunable == other.tunable
                   && iq_capture_active == other.iq_capture_active && iq_capture_path == other.iq_capture_path
                   && iq_capture_max_bytes == other.iq_capture_max_bytes;
        }

        bool
        relaxedCrcEquals(const View& other) const {
            return relaxed_crc_configured == other.relaxed_crc_configured
                   && relaxed_crc_effective == other.relaxed_crc_effective
                   && relaxed_crc_row_override == other.relaxed_crc_row_override;
        }
    };

    /** @brief Replace the published frame, signalling only the groups that moved. */
    void publish(const View& next);
    /** @brief Drop what clear() resets apart from the published frame: the sync hold and the message expiry timer. */
    void resetTargetLatches();
    static void fillPhase2Seed(SiteView& site, const dsd_state* snapshot);
    static void fillP25Site(SiteView& site, const dsd_received_identity& id);
    static void fillDmrSite(SiteView& site, const dsd_received_identity& id);
    static void fillNxdnSite(SiteView& site, const dsd_received_identity& id, bool idas);
    static void fillEdacsSite(SiteView& site, const dsd_received_identity& id, const dsd_state* snapshot);
    static void fillTetraSite(SiteView& site, const dsd_received_identity& id);
    static void fillFamilySite(SiteView& site, uint8_t family, const dsd_state* snapshot);
    static void fillSiteView(View& next, const dsd_state* snapshot);
    static void fillCrcPolicy(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    void fillSlotCalls(View& next, const dsd_state* snapshot, double now_m, bool plays_files) const;
    /** What Skip, Lock out, the scan's Hold and Avoid name to the decoder (issue #1086), from the snapshots shown. */
    static void fillShownActions(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief callBusy from the options snapshot and the slot calls fillSlotCalls() just built. */
    static void fillCallBusy(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    static void fillQualityView(View& next, const dsd_state* snapshot, double now_m);

    /** @brief Build one slot's structured call identity from the snapshot. */
    static SlotCall slotCallView(const dsd_state* snapshot, quint8 slot, double now_m, bool plays_files);

    /** @brief Fill in sync state and the live decoder/front-end settings. */
    void fillDecoderView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m);
    /** @brief The configured/effective squelch pair and the row badge (#521). */
    static void fillTunerGain(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    static void fillIqCapture(View& next, const dsd_opts* opts_snapshot);
    static void fillSquelchOverride(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    static void fillScanRow(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief The analog channel width in force and the configured one (#525), the analog (nfm or am) scan row on air
     * (#526), and on audio input with a rigctl peer the passband and what an unset width stands for (#621). */
    static void fillAnalogChannel(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot,
                                  const dsd_frontend_metrics& metrics);
    /** @brief Listening settings, talkgroup Hold, and lockout state from the held snapshot. */
    static void fillListeningControlView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief Scan hold (#380), read from whichever rotation is running; the avoids are refreshScanAvoids()'s. */
    static void fillScanControlView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /**
     * @brief The avoid list (issue #672): rebuilt into m_scanAvoidModel only when the view's key moved since the last
     * build that succeeded, or after a build that failed (retried each refresh at the same key, reading unavailable
     * meanwhile), then the readings from it.
     */
    void refreshScanAvoids(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief The session's trunk-scan lists (issue #697): the header's readings, and the toggle model's rows. */
    void refreshScanLists(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief Build the list into m_scanAvoidModel; false, with the rows dropped, when it cannot be built. */
    bool buildScanAvoids(const dsd_opts* opts_snapshot, const dsd_state* snapshot, dsd_app_scan_avoid_summary* built);
    /** @brief The label an avoid list entry is shown with; see the definition for how a trunk-scan target is named. */
    QString scanAvoidLabel(const dsd_app_scan_avoid_raw_entry& entry) const;
    /** @brief Signal the scan timing row and the avoid list, each only when it moved. */
    void emitScanSignals(bool timing, bool avoids);
    /** @brief Signal the engine's acknowledgement and its count, each only when it moved. */
    void emitMessageSignals(bool text, bool seq);
    /** @brief Why the rotation is staying on this row and how long is left (#508). */
    void fillScanTimingView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m) const;
    /** @brief The received sub-audible tone and the configured tone policy (#522). */
    void fillRxToneView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m) const;
    /** @brief The TETRA rows from the shared app-control view. */
    static void fillTetraView(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief The control views refresh() reads after the call lines, against their decode reading @p now_m: the
     * listening and scan controls, the scan timing, the received tone and the TETRA rows. */
    void fillControlViews(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot, double now_m) const;
    /** @brief The tuner gain readout: "auto", the gain in dB, or a dash when the tuner reports none. */
    static QString tunerGainText(const dsd_frontend_metrics& metrics);
    /** @brief The engine's command acknowledgement until its expiry stamp; arms m_messageTimer for that expiry. */
    void fillUiMessage(View& next, const dsd_state* snapshot);
    /** @brief The Tone filter row (#527): on screen or not, and the verdict @p gate in words (@p no_tone: a
        rejection for want of a tone). */
    static void fillToneFilterView(View& next, bool visible, int gate, bool no_tone);
    /** @brief The live tone-filter editor (#527): the configured policy it opens on and whether a row shadows an
        edit. */
    static void fillToneFilterSetting(View& next, const dsd_opts* opts_snapshot, const dsd_state* snapshot);
    /** @brief Announce the received tone, the tone policy, its verdict and the editor's setting, each on its own signal
        (#522, #527). */
    void emitRxToneSignals(bool received, bool configured, bool verdict, bool setting);
    /** Raise decodeNowMsChanged when the decode clock's whole second has moved since the last one. */
    void notifyDecodeNow();

  public:
#ifdef DSD_NEO_TEST_HOOKS
    /**
     * @brief Age the sync hold out, as if DSD_APP_SYNC_HOLD_S had passed.
     *
     * The expiry is the part worth testing and the only part a test cannot reach,
     * short of sleeping for it in a suite that runs in milliseconds.
     */
    void
    expireSyncForTest() {
        m_shown_sync.seen_m = 0.0;
    }

    /** @brief Fail the next @p builds avoid-list builds, as an allocation failure would (issue #672). */
    void
    failScanAvoidBuildsForTest(int builds) {
        m_failScanAvoidBuilds = builds;
    }
#endif

  private:
    static QVariantMap airspyView(const dsd_opts* opts_snapshot);
    static QVariantMap radioSourceView(const dsd_opts* opts_snapshot);
    View m_view;
    QHash<QString, QString> m_channelNames;
    /* Held across frames rather than derived from one: frame sync comes and goes
     * between 250 ms polls, so a single sample answers "is it synced right now",
     * which is not the question. The hold decays on its own rather than being
     * cleared on a retune or a mode change — fillDecoderView() documents why a
     * one-shot reset was a race. See syncedHere(). */
    dsd_app_shown_sync m_shown_sync = {DSD_SYNC_NONE, 0.0};
    /* Issue #672: the avoid list, and the view's key of the last build that succeeded. A failed build leaves
       m_scanAvoidsBuilt false, so the next refresh tries again even at the same key. */
    ScanAvoidListModel m_scanAvoidModel;
    /* Issue #697: the session's lists, refreshed from the held snapshot with the rest. */
    ScanListToggleModel m_scanListModel;
    dsd_app_scan_avoid_summary m_scanAvoidsBuiltKey{};
    bool m_scanAvoidsBuilt = false;
    /* Issue #644: the targets' published eligibility, rebuilt only when its summary (revision, count) moved. */
    dsd_app_scan_entry_summary m_scanEntryKey{};
    QVariantList m_scanTargetEligible;
#ifdef DSD_NEO_TEST_HOOKS
    int m_failScanAvoidBuilds = 0;
#endif
    /* The decode second decodeNowMsChanged last announced. */
    qlonglong m_decode_now_notified_s = 0;
    /* Armed for a live ui_message's expiry stamp, so the message leaves the screen
     * on time even when the idle engine never publishes another frame. */
    QTimer m_messageTimer;
    /* Issue #936: the input level's observer and its text. */
    InputLevelReadout m_inputLevel;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_METRICS_MODEL_H_ */
