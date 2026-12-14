// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

/** One slot's call identity, mirroring `dsd_app_slot_call`. */
data class SlotCall(
    val state: Int,
    val name: String,
    val tgText: String,
    val srcText: String,
    val tgId: ULong,
    val enc: Boolean,
    /**
     * On an encrypted line, the algorithm in use (issue #995: a received, forced or inferred ALG ID), 0 where none is;
     * on any other line 0.
     */
    val algid: Int,
    /**
     * On an encrypted line, the key ID the call's own messages named (issue #995), a named 0 included, -1 where none
     * did, whatever the algorithm; on any other line 0.
     */
    val kid: Int,
    val elapsedMs: Long,
    val emergency: Boolean,
    val priority: Int,
    /** `dsd_call_kind`: [KIND_PRIVATE] is one radio calling another, so its target is a radio, never a talkgroup. */
    val kind: Int,
    /** The target's own label (a private call's: the other radio's), whatever [name] headlines; may be empty. */
    val tgLabel: String,
    /** The protocol's display name ("TETRA", "ProVoice", "X2-TDMA", ...); empty for analog, whose channel names it. */
    val protocolLabel: String,
) {
    val hasContent: Boolean
        get() = state == DecoderStatus.LINE_ACTIVE || state == DecoderStatus.LINE_ENDED

    val isPrivate: Boolean
        get() = kind == KIND_PRIVATE

    /** The algorithm in use to show beside an encrypted call, or null where none is. */
    val shownAlg: Int?
        get() = algid.takeIf { enc && it != 0 }

    /**
     * The key ID to show beside an encrypted call, or null where no message of the call named one (issue #995),
     * independent of [shownAlg].
     */
    val shownKid: Int?
        get() = kid.takeIf { enc && it >= 0 }

    /**
     * A call no party named (issue #773): no target text or number and no source. TETRA speech before a D-SETUP, a DMR
     * call whose link control could not be read (issue #1036), and X2-TDMA and ProVoice voice, which never carry
     * identity. The same rule as the Qt hero's `Util.callIsAnonymous()`.
     */
    val isAnonymous: Boolean
        get() = tgText.isEmpty() && tgId == 0uL && srcText.isEmpty() && protocolLabel.isNotEmpty()

    /**
     * TETRA names its parties in the call setup and DMR in its link control, so an anonymous TETRA or DMR call says the
     * identity did not decode, as the Qt hero's note does.
     */
    val identityNotDecoded: Boolean
        get() = isAnonymous && (protocolLabel == "TETRA" || protocolLabel == "DMR")

    /**
     * What the call is beside its headline, in the order the Qt hero's subline tags it: a private call says so, and a
     * TETRA or DMR call no party named says the identity did not decode -- both for a private call that named neither
     * party.
     */
    val kindTags: List<CallKindTag>
        get() = listOfNotNull(
            CallKindTag.PRIVATE.takeIf { isPrivate },
            CallKindTag.IDENTITY_NOT_DECODED.takeIf { identityNotDecoded },
        )

    /**
     * What to headline the call with, the Qt hero's rules (`Util.callHeadline()`): a private call names its other party
     * -- its label, else its text (a callsign), else a known nonzero id, else none -- never a service or channel name; a
     * call no party named names its protocol; anything else is headlined by [name]. The renderer words each case.
     */
    val headline: CallHeadline
        get() = when {
            isPrivate && tgLabel.isNotEmpty() -> CallHeadline.Named(tgLabel)
            isPrivate && tgText.isNotEmpty() && !(tgId != 0uL && tgText == tgId.toString()) -> CallHeadline.Named(tgText)
            isPrivate && tgId != 0uL -> CallHeadline.RadioId(tgId.toString())
            isPrivate -> CallHeadline.PrivateUnknown
            isAnonymous -> CallHeadline.Protocol(protocolLabel)
            else -> CallHeadline.Named(name)
        }

    companion object {
        /** `DSD_CALL_KIND_PRIVATE_VOICE`. */
        const val KIND_PRIVATE = 3
    }
}

/** What the notification says beside a call's headline; see [SlotCall.kindTags]. */
enum class CallKindTag { PRIVATE, IDENTITY_NOT_DECODED }

/** How the notification headlines one call; see [SlotCall.headline]. */
sealed class CallHeadline {
    /** A name to show as it is. Empty when the record carried none (the renderer falls back to its phase wording). */
    data class Named(val text: String) : CallHeadline()

    /** A private call's other party known only by its number: rendered as "ID <id>". */
    data class RadioId(val id: String) : CallHeadline()

    /** A private call whose other party has not decoded: rendered as "Private call". */
    object PrivateUnknown : CallHeadline()

    /** A call no party named: rendered as "<protocol> call". */
    data class Protocol(val label: String) : CallHeadline()
}

/**
 * The decoder's status as the notification needs it, plus when audible audio was last heard.
 *
 * Parsed from one record rather than assembled from several calls, so every field
 * describes the same moment.
 */
data class DecoderStatus(
    val protocol: String,
    val radioInput: Boolean,
    val trunking: Boolean,
    val trunkTuned: Boolean,
    val ccFreqHz: Long,
    val vcFreqHz: Long,
    val centerFreqHz: Long,
    val slots: List<SlotCall>,
    val leadSlotIndex: Int,
    /**
     * When the decoder last emitted audio the app plays, in the native real-time monotonic
     * milliseconds, or 0 for none. Only its changes mean anything here: a new value is new
     * audio. Unsigned on the wire, as `uint64_t` is natively.
     */
    val audibleStamp: ULong,
    /** Milliseconds since [audibleStamp] as of the poll; -1 when there is none or it is over a minute old. */
    val audibleAgeMs: Long,
) {
    /**
     * The slot whose call should headline, or null when nothing is on the air.
     *
     * The choice is made natively by dsd_app_lead_slot() and carried on the wire rather
     * than recomputed here. Deciding it a second time in Kotlin is how this surface and
     * the Qt hero panel came to headline different slots from the same record on a TDMA
     * system with both slots up.
     */
    val leadSlot: SlotCall?
        get() = slots.getOrNull(leadSlotIndex)?.takeIf { it.hasContent }

    /**
     * Whether [other] renders the same notification: equal in every field but the
     * audible-audio pair. The service re-posts on this rather than on a changed record,
     * because the pair is for the screen policy and its age moves every second while audio
     * is recent; comparing records would re-post an unchanged notification each poll.
     */
    fun sameDisplay(other: DecoderStatus?): Boolean =
        other != null && copy(audibleStamp = other.audibleStamp, audibleAgeMs = other.audibleAgeMs) == other

    companion object {
        const val LINE_NONE = 0
        const val LINE_IDLE = 1
        const val LINE_ACTIVE = 2
        const val LINE_ENDED = 3

        // v3 put the audible-audio stamp and its age at header indices 9 and 10, after the
        // lead slot (index 8); v4 (issue #773) added kind, tgLabel and protocolLabel after
        // each slot's priority, so the slots follow at 11 and 25.
        private const val VERSION = "v4"
        private const val HEADER_FIELDS = 11
        private const val SLOT_FIELDS = 14
        private const val SLOT_COUNT = 2
        private const val TOTAL_FIELDS = HEADER_FIELDS + SLOT_FIELDS * SLOT_COUNT

        /**
         * @return the parsed status, or null when [record] is absent, a version this build
         *   does not know, or the wrong shape. A caller that gets null renders the plain
         *   phase text rather than a half-read status.
         */
        @JvmStatic
        fun parse(record: String?): DecoderStatus? {
            if (record.isNullOrEmpty()) {
                return null
            }
            // Kotlin's Char-delimited split, unlike Java's regex-based String.split, never
            // drops trailing empty strings -- the default limit (0, meaning unbounded)
            // already keeps the empty name/tgText/srcText a quiet slot produces. (A
            // negative limit is not "unbounded" here; split() throws IllegalArgumentException
            // for one, so this must stay 0/default rather than the -1 a Java habit suggests.)
            val f = record.split('\t')
            if (f.size != TOTAL_FIELDS || f[0] != VERSION) {
                return null
            }
            return try {
                DecoderStatus(
                    protocol = f[1],
                    radioInput = f[2] == "1",
                    trunking = f[3] == "1",
                    trunkTuned = f[4] == "1",
                    ccFreqHz = f[5].toLong(),
                    vcFreqHz = f[6].toLong(),
                    centerFreqHz = f[7].toLong(),
                    // -1 when no slot has anything to show; getOrNull() in leadSlot turns
                    // that (and any out-of-range value) back into "nothing on the air".
                    leadSlotIndex = f[8].toInt(),
                    // uint64_t on the wire, so ULong as for tgId below; a sign or overflow throws.
                    audibleStamp = f[9].toULong(),
                    audibleAgeMs = f[10].toLong(),
                    slots = (0 until SLOT_COUNT).map { slot ->
                        val b = HEADER_FIELDS + slot * SLOT_FIELDS
                        SlotCall(
                            state = f[b].toInt(),
                            name = f[b + 1],
                            tgText = f[b + 2],
                            srcText = f[b + 3],
                            // tg_id is uint64_t on the wire (0..2^64-1), a range Long cannot
                            // fully cover; ULong covers it exactly. A bad or oversized string
                            // still throws NumberFormatException here (confirmed empirically,
                            // not assumed toULong() behaves like toLong()), so the catch below
                            // still applies -- this only changes behavior for the values above
                            // Long.MAX_VALUE that toLong() could never have represented anyway.
                            tgId = f[b + 4].toULong(),
                            enc = f[b + 5] == "1",
                            algid = f[b + 6].toInt(),
                            kid = f[b + 7].toInt(),
                            elapsedMs = f[b + 8].toLong(),
                            emergency = f[b + 9] == "1",
                            priority = f[b + 10].toInt(),
                            kind = f[b + 11].toInt(),
                            tgLabel = f[b + 12],
                            protocolLabel = f[b + 13],
                        )
                    },
                )
            } catch (e: NumberFormatException) {
                // A malformed record is a bug on the native side, not something to render.
                null
            }
        }
    }
}
