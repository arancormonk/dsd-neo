<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> -->

# Signal search

Choose **Signal search** on the **Explore** tab of the Qt/Android Listen screen. Select
USB, Airspy or RTL-TCP, add or edit frequency ranges, and choose **Start search**.
Search measures RF power across the radio's capture bandwidth without drawing a
spectrum. It visits strong candidates to identify and monitor them, then continues
through the remaining candidates and ranges.

Signal search opens on the radio the last search started on, else the one Explore
last used, else a USB dongle. On Android, a remembered RTL-SDR dongle opens as the
Airspy when only an Airspy is plugged in, and the reverse; with both kinds or
neither plugged in, the remembered radio stays selected, and an RTL-TCP server is
never replaced. Explore's start, its setup screen and the radio named on its Home
card follow the same rule. **Start search** remembers the radio it starts on
separately from Explore, so a search never changes where Explore resumes; both
travel with a settings backup.

While Settings → **Receiver** names an app receiver (see
[App receiver](../android/README.md#app-receiver)), a search starts on it instead.
The screen shows "Starts on the app receiver:" and the receiver in place of the
radio choice and the RTL-TCP host and port, the kind of receiver plugged in is
not followed, and **Start search** does not change the radio it remembers, which
comes back once Receiver is **As saved** again. While no search runs, the range
editor offers the controls of the receiver the next search starts on (an Airspy
receiver's gain controls, say); a running search's editor keeps the receiver it
runs on. A search that would run on an Airspy, whether the app receiver or the
radio chosen here As saved, is refused before it starts when an enabled range
lies outside the 24 to 1700 MHz an Airspy tunes, and the message names the range.

RF strength does not measure distance. Antenna, gain, propagation and other
transmitters affect discovery. This is not hardware Close Call capture, and crowded
RF conditions can mask weaker signals. A short burst may end before a listening
visit starts.

## Ranges and reception

Ranges are enabled and processed in their displayed order. Their inclusive start
and end frequencies use MHz; channel step and channel bandwidth use Hz. Fractional
steps have an integer numerator and denominator: **25,000 / 3** preserves exact
8⅓ kHz spacing. Each channel is rounded from the range origin independently.
Overlapping ranges retain their order; frequencies already visited in a pass are
suppressed until the next pass. A TETRA range and a range of another kind keep
their own record of that, so where they overlap each visits a frequency once per
pass; **Skip** still covers every range.

| Setting | Default and behavior |
| --- | --- |
| RF sensitivity | 15 dB above the local RF noise estimate; adjustable from 3–30 dB |
| Minimum RF level | Optional dBFS threshold; when enabled, both RF conditions must pass |
| NFM bandwidth / listening squelch | 16,000 Hz / `noise+10`; existing Auto fallback on narrow channels |
| AM bandwidth / listening squelch | 6,000 Hz / `auto+10` |
| Digital identification | Explicit Auto for NFM, a selected existing profile, or TETRA (NFM only; see [TETRA identification](#tetra-identification)); analog-only is available |
| Probe duration | 3 seconds after fresh tuned samples arrive (choosing TETRA sets 4); adjustable from 2 to 10 seconds |
| Quiet time | Resume after 500 ms without relevant carrier or validated digital activity, 2.1 seconds on a confirmed TETRA detection; an analog visit counts it from the monitor's first verdict on the landed channel (at most 3 seconds after landing) |
| Maximum visit | 30 seconds; adjustable through 600 seconds, or 0 to disable |
| Gain | Inherit the session, or use the backend's range controls; Airspy has its own gain controls. When the search warns that the receiver is overloaded, Pause, lower this, then Resume |

The range editor closes with **Save range** or **Cancel**. Once a field differs
from what the editor opened with, Cancel, Back, Escape or a tap beside the panel
asks before discarding the change. While no search runs, leaving the screen with
a different radio or RTL-TCP host or port asks the same way; the radio the screen
opened on, including the attached receiver it chose, is not a change.

RF detection sensitivity and listening squelch are separate. Changing listening
squelch does not change which channels pass the RF detector. An Auto or Noise
listening squelch takes a margin of 3 to 30 dB, the range the receiver applies;
a range with a margin outside it is refused rather than saved, and a range saved
earlier with 0 to 2 dB loads with the 3 dB the receiver applied. AM and analog-only
NFM ranges open their monitor directly. Digitally enabled NFM ranges first run
the selected profile. An Auto probe tries the symbol profiles in the order that
reaches the common systems first: 4800 symbols/s four-level (P25 Phase 1, DMR,
NXDN96, YSF, M17) for about 1.1 seconds, 6000 symbols/s (P25 Phase 2) for 0.3
seconds, held for as long as Phase 2 bursts keep arriving, then 2400 symbols/s
(NXDN48, dPMR) for about 2.3 seconds, 9600 symbols/s (ProVoice) from about 3.7
seconds and 4800 symbols/s binary (D-STAR) after that. A profile that decodes
frames is held while they keep coming, and the first confirmed protocol ends the
probe; the rest of the visit runs the ordinary rotation. The three-second default
leaves time for P25 Phase 1 and 2, DMR, NXDN, dPMR, YSF and M17. In replays of the
test captures landing at several points of a transmission, Phase 1 control
channels, DMR, NXDN96, YSF and M17 confirmed within 0.6 seconds and Phase 1 voice
usually within 1.6 (one capture whose first frames are not decodable confirmed
only on a later landing); P25 Phase 2 (with its scrambling code recovered on the
channel), NXDN48 joined mid-call and dPMR confirmed within 2.4 seconds, and real
Phase 2 voice with added noise within 2.9. ProVoice needs about five seconds and
D-STAR about seven, so a range that should identify them needs a longer probe.
Ranges saved before this release keep their two-second probe, which leaves P25
Phase 2 and NXDN48 joined mid-call often unresolved: raise them to three seconds or
more in the range editor.

A detection displays frequency and measured strength immediately, while its
listening tune is still pending. While listening, the screen also shows the
channel's current RF level (**Now … dBFS**), measured on the same detector scale
roughly four times a second; history keeps the detection-time level. Live level
needs the receiver's Fs/4 offset tuning, which keeps the landed channel away from
hardware DC; inputs without it show only the detection level. A steady transmitter
reads steady: on a constant-level FM carrier successive readings differ by a few
hundredths of a dB, so the displayed tenth of a dB often does not change, while a
change in the signal's level shows within about a second. On a paced loopback
rtl_tcp source, 6, 12 and 18 dB steps in the transmitter's level each showed at
the next reading, on NFM, digital-identification and decoded DMR visits. When the receiver cannot measure the
channel for about two seconds (the capture keeps changing, drops samples or clips),
the screen stops showing **Now** and shows only the detection level until a fresh
measurement arrives; a visit's live level also ends with the visit. Clipping
during a visit does not end the visit or skip anything. A small dot
beside **Now** brightens briefly at each fresh measurement, including one that
reads the same level as the last, so a steady reading is visibly a live one; it
is hidden while no live level is shown.

While a search runs, the screen is laid out for what is on the air now:

- A status line under the title names the pass, the range being searched with
  its bounds, and the channel, for example
  **Pass 2 · Air band · 118.000–137.000 MHz · channel 81 of 801**. It names the
  range the search is in, not the range of the last detection, and a range
  edited while paused shows there once **Resume** applies it. A range name too
  long for the line is shortened so the pass and channel count always show
  whole; on a narrow phone with the largest text the line keeps three lines.
  The Now panel's actions take three columns, or two, or one where a label's
  word would not fit half the width, so no label is cut.
- The **Now** panel keeps one height for the whole session: frequency, strength,
  identification, two lines of detail, saved-frequency names and the actions.
  The strength line shows the live and detection levels
  (**Now -47.2 · detected -32.1 dBFS**, on two lines with the largest text);
  the range is named in the status line. The two detail lines read the checked
  site, the access code and tone, the call (**Slot 2 · Target 100 · Source 2001**,
  the slot on two-slot systems only), then its encryption
  (**WACN BEE00 · SYS 1A3 · RFSS 1 · Site 2 · NAC 293 · Target 2401 · Source 1234567**;
  **TIII Small · Net 13 · Site 4 · SYS 1183 · CC 1 · Slot 2 · Target 100 · Source 2001 ·
  ALG 21 · KID 0001**), breaking lines only between values. Values that do not
  fit the two lines are left off whole, the detail then ending in **· …**. Other
  lines that do not fit end in an ellipsis, and the full text is available to
  screen readers. When several
  saved frequencies match, the panel names two and counts the rest
  (**Saved: A / B +1**); the detection's history row lists them all. Between
  detections the panel reads **Waiting for a signal**, shows the phase
  (**Searching Air band…**, **Tuning…**, **Paused**) and the hint **Strong
  signals open here to be identified and monitored.** (while searching, tuning
  or paused; a stopped or failed search shows only its phase and message), and
  keeps the actions' space empty, so nothing below it moves as detections come
  and go. The six actions (**Hold**, **Skip**, **Avoid this session**, **Avoid
  permanently**, **Save as system** and **More**) sit in two columns, or three
  where every label fits. **More** offers **Explore here** and **Start** for
  each saved system the detection matched.
- A refusal or error (**The avoid list is full**, a radio failure) shows under
  the **Now** panel, so it never moves the panel as it appears or clears; with
  no search running it shows above the setup instead. The overload warning is
  the last line there while the search runs or is paused, for example
  **Part of “Marine” was skipped because the receiver is overloaded. Pause, then
  lower the range's receiver gain.** Paused, it ends **Lower the range's receiver
  gain, then Resume.** With an Airspy it would ask for a lower Airspy gain for
  the range instead (**Use Airspy gain settings for this range** in the range
  editor), but an Airspy's overload cannot be seen, so the warning does not
  appear for one (see the Airspy paragraph under [Scope and
  implementation](#scope-and-implementation)). It is not shown once the search
  fails or stops. A screen reader hears
  the warning at once as it appears or clears; a new range name in it is read at
  most every five seconds, so two ranges that take turns clipping do not
  interrupt every pass.
- **Recent detections** shows the five newest; **Show more** adds 25, up to 1,000 rows. A row's
  verdict line starts with when the search found the signal: the time
  (**14:32:05 · P25 Phase 1 · confirmed · ended**) when that was today, and the
  date and time (**2026-11-20 22:15:03 · RF only · ended**) on any other day,
  including a later one after the phone's clock was corrected. It is the
  moment the search picked the signal to listen to, not when a call began; a
  detection saved by an older release with no time shows none. The time is in
  the phone's time zone, and a row of today takes its date at midnight. Under its
  verdict a row shows the site, access code, tone and encryption the detection
  last had, in the Now panel's order without the call
  (**TIII Small · Net 13 · Site 4 · SYS 1183 · CC 1 · Encrypted**;
  **CTCSS 127.3 Hz** or **DCS D023N / D047I** on an analog channel). A value
  the detection never had is left out. The site, access code and encryption are
  checked signalling; the tone is what the analog monitor heard (the tone
  paragraph under [Ranges and reception](#ranges-and-reception) says which tone
  a detection keeps). These are the detection's last values, not a lasting list
  of each frequency's codes. Each row's actions button
  (**Actions for 463.5521 MHz, 14:32:05**, with the row's time, so two visits to
  one frequency are told apart) opens a menu titled with the frequency and that
  time (**463.5521 MHz · 14:32:05**) listing what can be done with that
  detection: **Explore here**, **Start “<saved system>”** for each saved system
  it matched, **Save as system**, **Avoid this session** (while a search runs,
  unless the frequency is a permanent avoid or the search failed), and **Avoid
  permanently**, or **Remove permanent avoid** when it already is. **Avoid this
  session** is for the search running when the menu opened: if that search ends,
  fails or another starts while the menu is open, it is disabled and says **That
  search session has ended.**
  A matched system whose site is avoided is listed but cannot start: remove the
  avoid in its site list first. **Export detections…** at the end of the section
  saves the whole detection history as a CSV file (see [Exporting detections and
  avoids](#exporting-detections-and-avoids)).
- A row whose detection kept call recordings says how many under its details
  (**3 recordings**), and its actions start with **Recordings (3)**. That opens
  the detection's recordings without playing any: the player under the
  frequency is on the one selected (the newest when it opens), and the list
  below it shows each recording newest first with its start time and length,
  then the call it names (**Target 1234 · Source 5678**, **NFM**), or **No
  target or source recorded** when it names none, such as audio no call owned.
  The selected one has a heavier border and a play mark. Tap a recording to
  select and play it. **Call details** opens the selected recording's History
  details while History still holds its call; their Hold is not offered, as a
  search takes no receiver command, and Back returns to the search. When History
  does not hold the call (never logged, trimmed or cleared), Call details stays
  in its place, disabled, with **This call is not in History** under it. The list
  follows the recordings: when the selected one is deleted or removed by the
  storage limit, the one that takes its place (the next older) is selected, or
  the one before it when it was the oldest; the sheet closes when none is left,
  and a recording on storage that is away stays listed and says so. Delete
  removes only the audio; History and the detection are unchanged. A recording
  on storage that is away is not deleted: Delete says that storage isn't
  connected, to delete again once it's back. With
  **Record calls** off, a row that kept no recordings ends its actions with
  **Recordings** disabled, saying that turning it on in Settings keeps the
  audio of later detections. With it on, a detection that kept none (nothing
  was decoded on it, as for an RF-only detection) offers no recordings action.
- **Search ranges · 3 enabled** is collapsed; tap it to show the ranges. While
  paused, or before a search starts, the ranges are always shown with their
  edit controls. A range list opened by hand stays open until you leave the
  screen or a new session starts.

Analog monitoring starts its quiet timing only once the monitor has read the
landed channel. A receiver that is still preparing its listening squelch (the NFM
noise squelch designs its filters the first time a channel width is used) delivers
no samples for a moment, and a closed carrier then is not a quiet channel. Only validated protocol content can add a
confirmed digital identity, access code or call details. A protocol reports its
confirmation only after decoding the content that passed the check, so one
validated frame, such as a single M17 link setup or D-STAR header, is enough for
its details to reach the detection. When a digital probe
expires, the panel says **NFM · digital unresolved** (screen readers hear
**NFM monitoring · digital identification unresolved**): the channel is monitored
as NFM because no digital identification succeeded. That fallback does not
establish that the transmission is analog.

P25 Phase 1 is confirmed by a control block whose CRC passes (TSBK, MBT or LCCH MAC)
or by a call whose identity resolves. A carrier that sends only NIDs, such as a run
of terminators, or voice whose link control never decodes, is not confirmed: the
list-decoded NID accepts several percent of random words, and a Reed-Solomon decode
is the only check the voice link control has (its soft retry passes a few random
words in 10,000), so neither tells such a carrier from noise. That carrier is monitored as NFM with the display above.

A detection's tone (the CTCSS tone or DCS code on its detail line) is what the analog
monitor heard, so only an NFM detection has one: a confirmed digital detection is
monitored digitally and shows no tone. The analog monitor decodes no digital, and a
digital carrier's repeated frames can read there as a false tone or code (measured cases
under Digital carriers in [Received tone](cli.md#received-tone-ctcss-on-the-analog-monitor)).
So a tone on an NFM detection can be false when the carrier is digital and Signal search
could not confirm it: on an analog-only range, under a profile without that protocol (Auto
never includes TETRA), or a signal too weak to confirm. The
detection shows the latest tone until one has been held for 1 s, and from then on the
last tone held that long; the ended detection keeps it. Holding 1 s does not make a tone
real: a false tone held that long becomes the detection's tone, and a real tone heard
after it for less than 1 s does not replace it.

With a receive filter on (the slot, DCC, RAN and NAC filters in
[Receive filters and service names](cli.md#receive-filters-and-service-names)), traffic the
filter rejects, or whose code or slot it is still checking, neither confirms a detection nor
keeps the search listening. A probe that heard traffic the filter rejects, and none it
admits, leaves the detection when its window ends, unless it is held: monitored as NFM, the
rejected transmission's own audio would keep the search on that channel until the maximum
visit, or for good with no maximum. The detection ends unconfirmed, like an RF-only one, and
the search goes on. A probe that heard only traffic still being checked, a probe that heard
nothing, and a held probe fall back to NFM as above. One limit: with a receive filter on, a
short transmission whose access code is proven only after its last checked frame ends
unconfirmed at the probe deadline; a continuous carrier sends more checked frames and
confirms normally. A detection's site and access code never come from traffic whose access
code the filter rejects: when a transmitter on a blocked colour code takes over the channel
after the detection was confirmed, the detection keeps the site and code it showed, and that
transmitter's broadcasts heard before the confirmation never join it. A slot filter alone
does not keep them off, since the site and the code belong to the whole channel.

When one Auto visit hears two digital protocols on the same channel, the detection
takes the access code of whichever protocol confirmed last. An M17 CAN shows only
when a checked link setup named it after the last traffic of another protocol on
the channel; M17 frames that confirm before such a link setup show no CAN, and an
ended detection keeps the CAN it last showed. One limit: a DMR colour
code, NXDN RAN, dPMR colour code or P25 NAC can still show the value that protocol
last decoded on the channel before the other protocol's traffic, until it decodes
a new one. Each such value passed its check on that channel.

P25 Phase 2 is confirmed by any Phase 2 MAC message whose CRC passes: on a voice
channel's FACCH or SACCH (a call's push-to-talk or active message, its hangtime, idle
or end, among others) as on a control channel's LCCH. A message let through with a
failed CRC by `-F` confirms nothing. A Phase 2 voice channel usually scrambles these
messages with its system's code (WACN, SYSID and NAC), so a visit must have the right
code before anything on the channel decodes.

Each visit starts from the session's own P25 site: the code, the frequency tables
(IDEN) and the channel map the decoder held when the search started, including a code
set with `-X` and an imported channel map. Whatever a visit learned about its system is
dropped when the search leaves the channel, so one system's code or frequency tables
never reach the next channel, and a code proven on one channel is never taken as proof
on another. The session instead keeps the last 16 Phase 2 codes it confirmed, from
network status broadcasts whose CRC passed and from codes recovered from a channel's
own signalling, and each digital visit tries them on its channel. A new search starts
with none; Pause and Resume keep them. A code set with `-X` in the decoder's extra
arguments wins: every visit uses it, and the search neither tries a learned code nor
recovers another, so only that system's Phase 2 channels decode.

**Explore here** and **Save as system** carry no Phase 2 scrambling code from the
search: not the code a visit used, and not one the session learned. The new session
learns the code from the air again, unless its decoder arguments set one with `-X`.
On a weak voice channel, whose code comes from its own signalling, that can wait for
a clean FACCH or SACCH burst, so a channel that decoded in the search may stay silent
for a while after Explore here or in the saved system.

A Phase 2 channel stays unresolved, and is monitored as NFM, when the probe hears no
Phase 2 MAC message that decodes with the right code: a voice channel whose code the
session has not learned and whose own signalling gives none to recover in time (code
recovery needs clean FACCH or SACCH bursts, so a weak channel may not get there), a
subscriber's inbound (uplink) frequency, whose H-CPM modulation dsd-neo does not
decode, or a code set with `-X` that is not the channel's. Encrypted voice confirms like
clear voice, from its signalling; its audio stays encrypted.

Each Auto visit starts on the 4800 symbols/s C4FM profile, whatever profile or
modulation the decoder held when the search started. A modulation lock (`-m`) in the
decoder's extra arguments is kept as given, and it confines identification to the
profiles that share its timing at the receiver's output rate: at the usual 48 kHz, a
lock such as `-mq` or `-mc` held on 4800 symbols/s never reaches P25 Phase 2, NXDN48,
dPMR or ProVoice, and `-m2` holds 6000 symbols/s, where only P25 Phase 2 can be
identified. Under a lock the probe keeps the lock's own walk and dwell, not the order
above.

A digital detection also shows the site it identified, from checked broadcasts heard
during that visit only: a P25 network status (WACN and SYSID) or RFSS status (SYSID,
RFSS and site) from a TSBK, MBT or Phase 2 MAC whose CRC passed, read as
**WACN BEE00 · SYS 1A3 · RFSS 1 · Site 2**; a DMR Tier III identity from a C_ALOHA or a
C_SYS_PARMS/P_SYS_PARMS short LC that passed its checks, read as
**TIII Small · Net 13 · Site 4 · SYS 1183** (or, with the numbers as sent, as
**TIII Large · Capacity Max · Net 1 · Site 1 · SYS 2101** on a network recognised as
Motorola Capacity Max, from its Motorola C_ALOHA or from the RAS signature its base
station sends: see `-D` in `docs/cli.md`; until then the site reads with the standard
numbers); a DMR Capacity Plus or Connect Plus site as the Site sheet shows it,
**Cap+ · Site 2** from a Capacity Plus neighbour list or short LC, or
**Con+ · Net 3 · Site 5** from a Connect Plus short LC; or the NXDN location of a CRC-checked site,
service or control channel message once the transmission is confirmed, read as
**Site 12 · Sys 3**. A P25 RFSS status joins only the system its SYSID names, and a
network status of another system replaces what was shown. A checked DMR message of
another trunking system than the one shown replaces the site with its own, or clears it
when it names none (a Capacity Plus channel status, a Capacity Plus voice link control
that names a rest channel, a Connect Plus control block, any Hytera XPT message); one of
the same system that names no site keeps it. A protected control block names nothing. The search reads a DMR message's system as the decoder does: a short LC of opcode 15
is Capacity Plus only when it carries Motorola's vendor byte, so the Capacity Max short LC
of that opcode names nothing. Limits: a Capacity Max one for channels 0x100 to 0x10F
carries the same byte and, on a carrier that sent no Tier III message since it was
reached or since a pause in its signal, reads as Capacity Plus until the next Tier III
system parameters; a change of colour code alone, or Tier III traffic that names no site
(a channel grant or announcement), leaves a DMR site in place until a checked message
names another; the colour code shown beside it is always the current one. Voice link control (whose
Reed-Solomon decode is its only check), a Phase 2 broadcast let through with a failed
CRC by `-F`, a secondary control channel or adjacent site broadcast, and any value the
decoder keeps from earlier, from a hard-set system or from a cache never set it. Each
detection starts with no site, a site is shown only once the detection's protocol is
identified and matches it, and checked traffic of another protocol clears it. A broadcast
of another protocol than the one shown never replaces the site shown: it waits, and shows
if its protocol confirms next, even in the same frame. The last broadcast before the
channel falls silent is kept on the ended detection, and in its history row.
Without `-F`, a visit to a DMR RAS control channel that hears no voice, only control
signalling whose CRC RAS keys, is not confirmed as DMR and shows no site, unless that
signalling verifies under the default access key Capacity Max systems have been seen to
use: such a CSBK is checked content like any other (see the RAS note under `-J` in
`docs/cli.md`).

A digital detection's call details -- talkgroup or destination, source, callsigns, the
timeslot and the encryption -- come together from one checked call record: the call the
decoder published after its own check (a DMR LC or PI header, a P25 link control, grant,
MAC_PTT, HDU, LDU2 or ESS, an NXDN call, a dPMR, M17, YSF or D-STAR frame that confirmed
the transmission), never pieced together from two calls. On a two-slot system the
detection shows the call that began most recently, with its own slot (**Slot 1** or **Slot
2** for DMR and P25 Phase 2), and a later call on the same detection replaces the earlier
one's details whole, on either slot. A call whose record carries a CRC failure, such as a
link control accepted as RAS under `-F`, does not set them; the IDs a protocol reports
with its confirmation stand in only until a call record names the detection, and only when
the content that carried them passed its own check, so a RAS repeater's talkgroup and
source reach the detection from checked call content only: a voice link control header
whose keyed check verifies under that default access key is such content, as is a link
control that passes its ordinary check, while one accepted as RAS under `-F` alone is not. The encryption shows **ALG 84 · KID 0001** with only the
parts received over the air for that call: a P25 HDU, LDU2, ESS or MAC_PTT tuple (not one
held back as a contradiction of clear service, and not an HDU, LDU2 or ESS whose
Reed-Solomon decode needed soft erasures, so a weak signal whose service options say
encrypted shows **Encrypted**; service options from a link control that needed them
count for nothing), a DMR PI header (its key ID only where the header carries one; Kirisun's
is derived), an NXDN call's cipher and key once corroborated and carried by the VCALL
itself, and an M17 link setup's encryption type. **Encrypted** alone means the call's own
checked signalling says it is encrypted and carried no ALG ID or key ID: a DMR link
control's privacy bit, P25 service options or an ALG ID other than 80, an NXDN VCALL or
SACCH-2 cipher, a dPMR scrambled frame, an M17 encryption type. An ALG ID forced with
`--dmr-force-algid` or inferred from a loaded key or from late entry adds nothing to it,
and a forced NXDN scrambler (`-ns`) on a call whose VCALL says clear shows nothing:
decryption still uses it, but nothing on the air said the call was encrypted. A clear call
shows nothing. A DMR PI header decoded while no call is active (the voice
header was lost) is held for the call the next checked link control opens on that slot
within two seconds, and forgotten at that transmission's end, a carrier change or a new
visit. A call that fades and is reacquired keeps what it had.

When a terminator is missed and the next transmission's link control replaces the call
(DMR, or conventional P25 Phase 1), the decoder keeps decrypting with what it holds,
exactly as before, but the new call -- its detection, its history row and the Monitor --
shows none of the previous call's ALG ID and key ID: only what the new call's own
signalling supplies after its link control (a DMR PI or late-entry identifier, or a P25
LDU2, ESS or MAC_PTT), or a forced or key-inferred algorithm the decoder chose for it,
even when that is the same value the previous call showed. Two limits follow. A new call
whose own PI, HDU, LDU2 or DMR late-entry identifier decoded before its link control (its
header lost, or its first embedded link control failing its check) shows no ALG ID or key
ID until a later one of its own decodes, and that earlier signalling, decoded while the
previous call was still active, is attributed to the previous call. A conventional P25
Phase 1 call's HDU always precedes its first LDU1, so after a missed TDU its HDU is the
previous call's. History keeps the call details, slot and encryption the detection last
showed.

## TETRA identification

Choose **TETRA** under **Digital identification** in the range editor to find
TETRA carriers. Only NFM ranges offer it. Choosing it sets the channel bandwidth
to 25,000 Hz and the probe to 4 seconds. Both stay editable, and a range opened
again keeps the values you saved. Auto never includes TETRA, so a TETRA carrier
on an Auto range is monitored as NFM.

TETRA runs at a DSP bandwidth that is a multiple of 18 kHz from 36 to 144 kHz
(two to eight samples per symbol). The app starts a search with an enabled
TETRA range at 72 kHz (four samples per symbol), and any other search at 48 kHz.
The default bandwidth in Settings › Bandwidth never applies to Signal search. A
72 kHz search runs every range at 72 kHz, its Auto and analog ranges too (see
[Other protocols at 72 kHz](#other-protocols-at-72-khz)). The decoder itself
takes a TETRA search at any of those rates, a native search on a 144 kHz
receiver for example, with the symbol timing matched to the rate (the rate over
18,000 symbols per second). Start is refused, with the reason, when TETRA cannot
run:

- the session already decodes TETRA: **Stop TETRA decoding before Signal search**;
- the DSP bandwidth is not one of those rates (the message names 72 kHz, the
  rate the app uses), `--tetra-uplink` is on, the channel filter is off
  (`DSD_NEO_CHANNEL_LPF=0`), or the symbol timing the receiver runs for TETRA
  does not match the rate;
- a paused 48 kHz search whose edited ranges now enable TETRA cannot take it on
  at **Resume**: **To identify TETRA, stop the search and start it again (this
  clears the session's avoids and learned Phase 2 codes)**.

### What confirms TETRA

A TETRA visit always tunes the TETRA profile, whatever `-m` lock the decoder
holds, and starts the TETRA decoder with nothing from an earlier visit. Only what
the visit itself receives counts:

- A trunked (TMO) carrier is confirmed as **TETRA** by a synchronization burst
  whose check (CRC) passes and whose system code is a trunked one, then one more
  checked downlink block scrambled with that cell's own code (its MCC, MNC and
  colour code). A cell with colour code 0 shares its scrambling with every other
  such cell, so there it takes a second synchronization burst of the same cell,
  from a later burst. Uplink bursts, speech and the access field (AACH) never
  confirm anything.
- A direct mode (DMO) carrier is confirmed as **TETRA DMO** by one DMO
  synchronization burst whose two blocks both pass their checks, with system code
  1100 or 1101 and a valid layout. A reserved DMO code never confirms.

The first mode that confirms names the detection.

### What a TETRA detection shows

A trunked detection shows **TETRA · confirmed**, the colour code as its access
code (**CC 1**), and the cell's site from its system information broadcast
(SYSINFO), main carrier first:
**Main carrier 426.70000 MHz · MCC 228 · MNC 8889 · LA 1**. The location area
(LA) shows only when the broadcast carries it. **No main carrier** stands in when
the cell says it has none. A cell on colour code 0 shows only **MCC 228 · MNC
8889**: all such cells scramble the same way, so no broadcast can be tied to the
cell that confirmed. While the cell says it shares its carrier with other cells,
no site is shown. When the cell said so before its site was shown, the access
code still is; when it says so only after the site was shown, the site and the
access code are withdrawn together (see below).

The main carrier is the carrier the cell advertises for conventional access, and
every carrier of the cell broadcasts it, so the line reads the same on each of
them. Comparing it with the detection's own frequency is a clue, not a verdict:

- the same frequency: the search most likely found the cell's main carrier. In
  normal mode its first timeslot carries the cell's control channel;
- another frequency: the search may have found another carrier of the cell
  (traffic, for example), or a search channel next to the main carrier, which
  still decodes it.

Either way, tune the advertised main carrier to follow the cell's control
channel. Signal search does not decide which carrier it found. A detection's
frequency is the search's channel, not the transmitter's measured centre, and
TETRA still decodes 10 kHz off its carrier, so a detection 6.25 kHz from the
main carrier may be the main carrier itself. A cell
that uses direct access (DA) can name the main carrier and LA of its
conventional-access cell.

A DMO detection shows **TETRA DMO · confirmed** and how the call travels, from a
checked DMO synchronization burst: **Direct**, **Via repeater**, **Via gateway**
or **Via repeater/gateway**, following the latest one. A detection confirmed only
by a repeater's or gateway's presence signal shows **presence signal** instead.
A DMO detection has no access code.

A TETRA detection never shows call details (talkgroup, source, slot, encryption),
a DMO network identity (MNI), a repeater or gateway address, a DM colour code
(it carries the sender's address) or any SSI.

The site and access code are withdrawn together, for the rest of the visit, when
a second cell identity appears on the carrier, when the same cell's broadcast
changes its LA or main carrier, when a cell that showed its site then says it
shares its carrier, or when the other TETRA mode also confirms. The detection
stays confirmed with the protocol label of the mode that confirmed first (a
detection that confirmed as direct mode first stays **TETRA DMO · confirmed**),
and history and the CSV export keep it withdrawn.

A confirmed TETRA visit ends 2.1 seconds after the last checked TETRA signalling
(one multiframe and one lost frame), not 500 ms, so a control channel's quiet
moments do not end it. On a cell with colour code 0, signalling heard after
another cell's synchronization burst does not keep it going until the confirmed
cell's next one, since every such cell scrambles the same way. On a DMO carrier
only a call keeps the visit going (its checked signalling or speech); a presence
signal, reservation signalling and encrypted signalling (DM-2-C) identify the
carrier but do not hold it. A control
channel never stops, so with **Maximum visit** set to 0 a confirmed TETRA control
channel keeps the receiver until you move on, as a P25 control channel does.

**Save as system** and **Explore here** turn a TETRA or TETRA DMO detection into
a TETRA system (`-fT`) at a 72 kHz bandwidth, on the visited frequency. Every
other detection gets 48 kHz, also from a 72 kHz search. A saved TETRA system's
label matches a detection within half its 25 kHz carrier.

### Other protocols at 72 kHz

In a 72 kHz search on an RTL-SDR or rtl_tcp with the default `digital_resample`
(`auto`), the FSK protocols (P25 Phase 1 C4FM, DMR, NXDN, dPMR, YSF, M17, D-STAR,
ProVoice) decode at 72 kHz. With `on` they are resampled to 48 kHz, and a radio
that sets its own capture rate can be resampled to 48 kHz for ProVoice (72,000 /
9,600 is not a whole number); see `digital_resample` in the [CLI](cli.md). In the probe replays
(`tests/engine/search_schedule_replay.c`, landings 0, 350, 700, 1100 and 1500 ms
into each capture, run at 48 and at 72 kHz), every capture was identified at
every landing at both rates, and each capture's fastest and slowest landing
moved by at most 0.16 seconds: P25 Phase 1 control channels within 0.2 seconds,
DMR, NXDN96, YSF and M17 within 0.6, P25 Phase 2, NXDN48 and dPMR within 2.6.
ProVoice was not in that sweep; an earlier sweep with other landings identified it
in 4.1 to 4.5 seconds at 72 kHz and 4.0 to 4.4 at 48 kHz. Once a
visit listens, DMR makes more errors at 72 kHz than at 48 kHz, and a synthetic
dPMR signal reads fewer checked control halves (the figures are under
`digital_resample`); neither changed what was identified. Analog monitoring runs
at 72 kHz too.

### Measured times and costs

Measured on 2026-11-21 with a local harness around the
`dsd-neo_test_signal_search_rig` rig (see [Verification and measured
limits](#verification-and-measured-limits)) on a paced loopback rtl_tcp source,
Linux Release builds, at the capture rates an RTL-SDR
runs (1.536 Msps for a 48 kHz search, 1.152 Msps for 72 kHz), four runs of each
on a shared machine under changing load (medians; 10 runs for the 25 kHz empty
pass at 48 kHz):

| Case | 48 kHz search | 72 kHz search |
| --- | ---: | ---: |
| Empty pass, 450–460 MHz, 12.5 kHz steps, 16 kHz width | 3.42 s, 22 spans | 5.52 s, 31 spans |
| Empty pass, 450–460 MHz, 25 kHz steps and width (the TETRA preset) | 4.05 s, 26 spans | 7.29 s, 41 spans |
| Landing to confirmed: DMR, P25 Phase 1 control channel, weak DMR (20 dB) | 0.19, 0.09, 0.22 s | 0.20, 0.07, 0.22 s |
| Landing to confirmed: real-air TETRA call, marginal real-air TETRA control channel, DMO call | — | 0.06, 0.06, 0.19 s |

Landing to confirmed counts from the first status after the tune has landed,
when the receiver first hears the channel; the tune itself takes another 0.13
to 0.19 seconds before that. The TETRA row was measured again on 2026-11-22,
after the rig's transmitters were made to loop without a gap, over eight runs
(load average 100 to 340): the real-air channels confirmed in 0.02 to 0.09
seconds, the DMO call in 0.05 to 0.54 seconds, depending on where in its looped
call the landing falls. The rig with the gap, run alternately with it under the
same load, read the same within that spread. The 72 kHz DMR and P25 figures were
measured again on 2026-11-22 with DMR and P25 decoded at 72 kHz, over four runs
(load average 150 to 550); 48 kHz runs alongside them read 0.19, 0.07 and 0.21
seconds.

A 72 kHz search captures less of the band at a time, so each span covers less (at
a 25 kHz width, 249 kHz instead of 399 kHz), and each span takes a little longer
to settle (0.18 instead of 0.16 seconds): a wide range takes 60 to 80 % longer
per pass. Against the release before TETRA identification, on the same ranges at
the same rate, pass times agreed within 1 % and every detection confirmed in about
the same time. In those comparison runs the decoder used about 1 to 2 % of one
core in every case, too little to compare more closely than the spread between
runs, and no run dropped input; the 2026-11-22 reruns, on a much busier machine,
read 3 to 6 %, which reflects the load rather than the decoder. In the eight TETRA runs the DMO call was found on passes 1 to 6 (a pass of
its 50 kHz range takes about half a second): its bursts meet the RF detector only
at some phases.

### TETRA limits

- Which carrier is the main carrier is left to you (see above).
- Whether the main carrier runs in normal or minimum mode, and which timeslots
  carry common secondary control channels, is not shown: the access field (AACH)
  that says so has no check.
- A colour code 0 cell shows no LA or main carrier.
- A carrier shared by several cells shows no site.
- Two cells with the same identity on one frequency (co-channel reuse) and a
  simulcast network look like one cell.
- QAM (TEDS) channels are not identified. A direct-access cell's π/4 channels are.
- Uplink frequencies are not identified.
- A DMO carrier sends in bursts (about 29 % of the time in one traffic pattern),
  and the RF detector needs energy in two measurements in a row, so a pass can miss
  it and a later pass find it, depending on where its bursts fall. On a paced
  loopback source, a call held at one burst phase against each tune and moved an
  eighth of a frame on at the next was found within 15 passes, but only at three
  of its eight phases; a presence signal that ends before the receiver lands
  confirms nothing. Between calls a direct channel is silent, and a
  repeater's or gateway's presence signal, when it sends one, can be up to 61.2
  seconds apart.
- A TETRA range added to a running 48 kHz search needs Stop and Start.
- Earlier releases do not know TETRA ranges: they skip them when loading and drop
  them at their next save.
- With **Maximum visit** 0 a TETRA control channel keeps the receiver (see above).

## Controls, history and saved systems

- **Hold** overrides quiet release and the maximum visit. A held probe still falls
  back when its identification window expires, even one that heard only traffic a
  receive filter rejects.
- **Skip** suppresses this frequency for the current pass.
- The search keeps two avoid lists, and a frequency is in one of them at most.
  **Avoid this session** lasts until the session ends. Session avoids are listed
  under **Avoided this session**, and **Stop avoiding** lifts one for the following
  measurements; a frequency already visited in the current pass returns with the next
  pass. A history row's avoid works the same way, and leaves the frequency at once if
  the search is visiting it. **Avoid permanently** saves the frequency for this and
  every later search and moves it to **Permanent avoids**: a running search leaves it
  at once if it is visiting it, and drops it from **Avoided this session** if it was
  there. A row's permanent avoid, and **Remove avoid**, change the saved list whether a
  search runs or not; a running search follows within a moment. Removing a permanent
  avoid lifts it from the running search too. **Stop avoiding** only lifts a session
  avoid, so it never brings back a permanent one, and a row whose frequency is already
  a permanent avoid does not offer **Avoid this session**.
- Each list holds 1,024 frequencies, and permanent avoids take no room in the
  session's list. A full list is said on the screen: **The avoid list is full** for
  this session's list and **The permanent avoid list is full** for the permanent
  one, and nothing changes, not even a skip. A full-list message clears when the
  search tunes to its next detection. A search that failed keeps its own error,
  shows no session list and offers no **Avoid this session**: its session avoids
  ended with it, while permanent avoids stay listed and can be removed. An avoid
  for a detection the search has already left (the panel was a moment old)
  changes neither list and shows nothing: the panel already shows what the
  search is doing now.
- Taps that change the avoids are taken in order, each against both lists as they
  stand when the search runs it (within a moment of the tap), and the screen reads
  both lists from the same place the search does, so what it lists is what the
  search avoids.
- **Pause** ends any call in progress on the channel and permits range edits. A search
  that fails (its input stalls, for example) ends that call too. Paused or failed
  during a TETRA visit, the decoder goes back to the settings the search scans
  with, so it shows no TETRA decoding until a TETRA visit lands again.
  **Resume** applies them and restarts the pass under the same session, retaining
  session avoids; a start after **Stop** is always a new session. **Stop** ends the radio session and leaves Signal
  search open on the same receiver, ready to start again. The session's settings
  return to those it had before the search, frequency included, so the configuration
  it autosaves never keeps a frequency the search visited. An Airspy that refuses
  its earlier gain then keeps the last range's: the search's message says so. Set
  the gain again, or load a config, which reopens the Airspy on it.
- A start waiting for Android USB permission belongs to the search: leaving Signal
  search, or a later **Start search** it refuses, cancels it, so a permission
  granted afterwards starts nothing.
- **Explore here** and **Start “<saved system>”** leave the search for another
  session. The search's own start is cancelled first (a USB permission granted
  afterwards cannot turn the new session into a search), then the running
  search stops. Until it has, the screen stays and reads **Stopping the
  search…**, with its controls set aside; a stray tap does not drop the
  handoff. A slow stop keeps that state as long as the engine's own restore
  timeouts allow. **Back** cancels the handoff: the search screen and its
  controls come back while the session finishes stopping, nothing new starts,
  and a second Back works as usual. Once the decoder is idle the screen closes
  and the new session starts. If the search fails to stop, nothing starts and
  Home shows the failure.
  Explore here tunes the detection's frequency with its receive mode, gain and
  receiver settings, on the receiver attached now, whether the search is
  running or stopped. An rtl_tcp server stays. When the attached receiver is
  another kind, only the settings that kind takes go with it: a detection heard
  on an RTL dongle starts on an Airspy without the dongle's PPM, bias tee and
  tuner gain, and an Airspy's own settings (its serial among them) never go to a
  dongle. While Settings names an app receiver, Explore here runs on it instead:
  the detection's receive mode and gain go with it (an RTL gain applies only on
  an RTL-SDR or rtl_tcp receiver), and the receiver's own settings replace the
  detection's PPM, bias tee, serial and Airspy settings. A P25 Phase 2
  channel's scrambling code does not go with it (see
  [Ranges and reception](#ranges-and-reception)). Nor does the range's listening
  squelch: Explore here on a detection heard as NFM or AM runs the app's
  default squelch (Settings, **Radio defaults · next start**, **Squelch**;
  `noise+10` unless changed, which AM runs as `auto+10`), and a digital one runs
  with the squelch off, as any Explore start does (`android/README.md`
  "Squelch"). A running search applies each range's own listening squelch at
  every landing and never the app's default. Explore here does not change where
  Explore resumes from Home, even through a USB permission request. A saved
  system starts as saved (keys, decoder and trunking). A system whose site is
  avoided is refused with a message on the search screen, and nothing stops.
  Like a refused **Start search**, the message stays until the next start,
  Resume or leaving the screen, and what the search reports meanwhile (a full
  avoid list, for example) shows below it. If
  it became avoided while the search stopped, Home shows the refusal: **Retry**
  asks again and **Edit** opens that system. A recreated Activity restarts the app
  under Qt 6.11.2, which ends the search and the handoff with it (`android/README.md`
  "Known limits").
- **Retry** on a failed Signal search start opens Signal search again and starts
  the search on the same receiver; **Edit** opens Signal search. Both take the
  receiver attached now, as opening Signal search from Home does: a USB dongle
  search that failed, with only an Airspy plugged in, retries on the Airspy. An
  rtl_tcp server stays. **Retry** on a failed Explore here starts it again on
  the receiver attached now (Airspy settings only go with an Airspy); **Edit**
  opens Explore setup on that attempt's receiver and frequency, not on Explore's
  remembered answer. Starting from there keeps the detection's receive mode and
  gain and, like Explore here, does not change where Explore resumes from Home.
  While Settings names an app receiver, both Retries start on the app receiver as
  it is set when you tap Retry, and **Edit** on a failure of that receiver itself
  (its serial, host or port, or a receiver not found or not reached) opens
  Settings' Receiver sheet instead.
- Android Back follows the existing background-listening preference. A recreated
  Activity restarts the app under Qt 6.11.2 and ends the session (`android/README.md`
  "Known limits").

Detection history is separate from call history: an RF detection need not decode
anything. One row is updated as details arrive, and ended, confirmed and RF-only
detections remain distinguishable. The newest 1,000 detections are kept,
whatever their age, unless you choose other limits in Settings > Signal search:
**Detections to keep** (1,000, 5,000 or 20,000) and **Detection age limit** (no
limit, 7, 30 or 90 days). Whichever limit is reached first applies. At one
detection every 30 seconds, 1,000 is about 8 hours of searching, 5,000 about 2
days and 20,000 about a week. The history file takes about 1.7 MB per 1,000
detections. It grows as details arrive, to at most 7 MB at 1,000 detections, 17
MB at 5,000 and 67 MB at 20,000, and is then rewritten.

The list (with its count and the export) and the file do not let go of a
detection at the same moment. The file keeps its records until it is next
rewritten.

- In normal use the oldest detection leaves the list as a new one comes, and one
  that got too old leaves with the next detection. The file drops them when it
  is rewritten.
- A lowered limit takes effect when the next detection is saved. That save
  rewrites the file without the detections the new limit drops, and only then do
  they leave the list and the export. If it fails, nothing is removed, and the
  next save tries again: the limit used until then stays in force.
- A raised limit applies at once, to what comes. It can also show detections
  that were removed earlier: they are in the file until its next rewrite, and
  the next start reads what the limits then allow.
- A limit changed while a save is under way, lowered or raised, waits for the
  next save.
- When the app starts, the list has the detections the limits keep; what else is
  in the file stays there, out of sight, until its next rewrite. The history is
  read in the background, so a search can start meanwhile, and what it finds is
  added.
- Age counts from when the search found the detection, by this device's clock.
  One with no time, or a time in the future, is kept. A detection you hold past
  the age limit leaves the list too. One with no time, or with times out of
  order because the clock was changed, can appear in the list or disappear from
  it at the next start. A clock that runs far ahead makes detections look too
  old, and those it removes may be gone for good.
- The limits are settings, so a backup holds them; the detections are in no
  backup. Each limit a backup does not name, because an earlier release made it
  or that limit was never changed, goes back to its own default: 1,000
  detections, or no age limit.
- A release before these limits existed keeps the newest 1,000 of a larger
  history the first time it rewrites the file, which it does with its first
  detection.

The private versioned journal is replaced atomically; write failures are reported while
available records remain in memory. Each record keeps the detection's checked
site, slot and encryption, in a version 2 journal (`signal-search-history.v2`)
beside the earlier releases' `signal-search-history.v1`. The first time no
version 2 journal exists, the earlier journal's detections load without those
details and the next save writes them to the version 2 journal (both versions
keep the access code and tone, so those detections still show theirs); from then
on only the version 2 journal is read. Both versions keep when the search found
each detection and when its visit ended, so a restart shows the same found
times. The earlier journal is never changed, so
an earlier release still shows its own history, and detections it records later
do not reach this one. A detection republished with nothing new is not written
again. Detection history is not part of a backup. History and permanent avoids
are saved separately, and a failed one stays reported and is retried by later
saves until it is written.

### Exporting detections and avoids

**Export detections…** (the last button of Recent detections, after **Show more** and
a line that says how many detections are kept,
shown while there are detections) and **Export avoids…** (after the Permanent
avoids list, shown while the permanent list has entries, or while a running
search's session list does) each save a CSV file for a
spreadsheet or a script. Each opens the save picker with a suggested name
(`Signal search detections 2026-11-08.csv`, `Signal search avoids 2026-11-08.csv`),
and one export runs at a time. The result is shown under the button: **Exported 214
detections.**, **Exported 37 avoids.**, **Exported 214 detections to Download/DSD-neo
as** the file's name when the device has no save picker (see `android/README.md`
"Choosing files"), or **The export couldn't be written. Try another location.** Two
messages mean no picker opened: **No detections to export.** / **No avoids to
export.** (the list emptied just before the press), and **The avoid lists were
changing. Try again.** A picker that cannot open shows its own message. Closing the
picker without choosing a place saves nothing and says nothing. Closing the app
while an export is being written can leave a partial file at the place you picked.

The detections file holds every detection kept in the history, not only the rows
shown, newest first. The button waits until the history has been read at the start. The avoids file holds the permanent avoids,
then the session avoids of the search on screen; a frequency in both lists is
written once, as `permanent`. The files are a copy at the moment you press the
button. They leave out the receiver settings (the rtl_tcp address, PPM, bias tee,
gain and Airspy settings), since those can identify a device or a network. The
columns are listed in [CSV formats](csv-formats.md#files-dsd-neo-writes-not-read-back),
with how to open the files in a spreadsheet. Exports are not part of a backup and
are not read back by DSD-neo.

Files that can't be read. When the version 2 journal or the permanent avoid
list (`signal-search-history.v1.avoids.json`) can't be read whole (it can't be
opened, a read fails, a record is damaged or cut short, or the avoid list isn't
a valid list), the app says so and shows what it read before the problem: the
detections before it, or no permanent avoids. The Signal search screen says it
in its message line ("Signal search history couldn't be read completely, so
some entries may be missing. The file won't be overwritten."), and a card on
Home lists every file the app couldn't read this run until you dismiss it; a
dismissed file shows again only if what is known about it changes. The file
itself is not changed. The first time that file has to be saved, it is renamed
to `<name>.unreadable-1` (or the next free number, up to 99) and a new file is
written beside it, so nothing in it is lost; the screen and the card then name
the kept file ("The file was kept as signal-search-history.v2.unreadable-1.").
A save that fails is said on the screen too, and is retried with the next
change.
A run that saves nothing leaves the file where it is, so a problem that goes
away (a permission fixed, a storage error) reads normally at the next start. A
link at that name is renamed itself, never what it points to. A folder, FIFO or
other special file there is never moved or replaced: saving it stays reported
until it is gone. While a kept version 2 journal exists and no
new one does, the earlier releases' journal is not read again, so an
interrupted save cannot bring old detections back. The earlier releases'
journal is never moved: if it can't be read, the app says so and leaves it as
it is. Leftover temporary files from an interrupted save are removed at start.
Limit: if the app stops between keeping the avoid list and writing the new
one, the next start shows no permanent avoids; the kept file still holds them.
Kept files are never part of a backup or touched by a restore. While the
permanent avoid list can't be read, Export backup stops and says so; once a
change to the permanent avoids has saved the list again, a backup holds only
the avoids the app shows.

A recording belongs to a detection through the call recording journal: each
recording published from audio received on a detection's visit names it there
(the `search` key; see `docs/code_map.md`, "Recording journal"). The detection
journal is unchanged. Limits: a recording made before this release, or one whose
journal an older release compacted, names no detection and is listed under none;
detection history keeps to its own limits and the recordings follow their
storage limit, so a recording can outlive its detection's row (it stays in Call
recordings), and a detection its recordings (the row then shows none); History
keeps 1,000 calls, so an older recording can still play with no Call details.
Orderly stop flushes the journal. Ranges and permanent avoids are also stored privately.

On a computer the ranges are with [your saved lists](config-system.md#your-saved-lists), and
the detections and avoids are in the window's data folder. A system that you save from a
detection can be started in the terminal program too.

Saved-system labels come from a cached index of saved frequencies, referenced
channel maps and scan lists. Exact matches win; otherwise the nearest frequency
must be within half the smaller applicable spacing or channel width. Equally near
matches are all shown. For example, 463.5521 MHz can match a saved 463.5500 MHz
channel with 12.5 kHz spacing. A label suggests a saved frequency, not proof of
system identity, and never retunes the radio.

**Save as system** opens the normal save wizard from an immutable detection
snapshot. Frequency, receive mode, source, bandwidth and gain are prefilled, and
so are the receiver settings the detection was made with: PPM correction and bias
tee on an RTL-SDR or rtl_tcp source, serial, sample rate, gain and bias tee on an
Airspy. They are saved as explicit values, so a later change to the app-wide
defaults does not change the saved system; a bias tee that was off stays off.
A detection made on a receiver the app cannot open (a SoapySDR source the shared
backend searched with, or any input that is not an RTL-SDR, rtl_tcp or Airspy)
is never saved or explored as another receiver: **Save as system** and **Explore
here** are disabled for it, and its menu says why ("Found on a SoapySDR
receiver, which this app cannot open").
A saved system holds an RTL-SDR or rtl_tcp gain in whole dB, where 0 means the
tuner's automatic gain, so a detection made on automatic gain saves automatic
gain, and a manual gain saves as the nearest whole dB from 1 to 49: a detection
at manual 0 or 0.9 dB saves as manual 1 dB, not automatic, and the tuner then
runs the nearest step it supports. An Airspy keeps its own gain settings.
Confirmed NXDN48 and NXDN96 detections preserve their respective decoder rates.
Unresolved identification stays explicit. The user must choose the normal Save
action; later detections do not change the open draft. A P25 Phase 2 detection's
scrambling code is not saved; the saved system finds it on the air (see
[Ranges and reception](#ranges-and-reception)).

## Scope and implementation

Search owns one live tuner exclusively. The shared backend supports tunable
RTL-SDR, Airspy, rtl_tcp and Soapy inputs; the Qt source chooser offers the existing
Explore sources. PCM, rigctl-only inputs and production I/Q replay cannot search.
Conventional scanning and trunk following must stop first. CLI controls, public
TCP API commands and simultaneous analog/digital reception are not provided.

The measurement tap is shared with the scan skip-silent check
([Skipping silent channels](trunk-scan.md#skipping-silent-channels)). It holds one
request at a time and knows whose it is: Signal search's, or a scan's quiet request
for one landed channel. A quiet request is refused while a search owns the tuner or
has a request or an unread report outstanding, and any search request replaces a
quiet one at once; cancelling a search never touches a quiet request. Scanning and
searching cannot run together anyway, so in practice this only orders the hand-over
when a search starts. The quiet request's measurement is described under
[Quiet-channel calibration](#quiet-channel-calibration).

A stalled radio input (an rtl_tcp stall, for example) does not hold a visit or
end the session: after 100 ms without samples the decoder leaves the frame it was
reading and returns to the coordinator, so controls and visit deadlines still take
effect, and it reads the input again on its next pass.

The frame the decoder leaves, there or when a visit ends or a command arrives
mid-frame, is dropped as on a sync loss: nothing that depends on what it read after
the cut plays, is published or recorded, or counts as evidence for the detection.

A search started with the radio session waits up to 10 seconds for the receiver's
first samples. Samples from an earlier radio session do not count: the measurement
tap forgets a stream when it stops, so a long pause between sessions is not taken
for a stalled input.

Implementation is divided into four reviewable parts:

1. Runtime records and range planner, plus the independent capture-rate FFT
   detector (`runtime/signal_search`, `io/signal_measure`).
2. Decoder-thread coordinator, tagged controller completion and runtime hooks
   (`engine/signal_search`).
3. Native app-control journal, cached frequency index and Qt workflow
   (`app_control/signal_search`, Qt `SignalSearchModel` and search QML screens).
4. Detector/coordinator/persistence/QML regressions, manual hardware benchmark and
   the evidence below. See also [the module map](code_map.md).

The detector integrates Hann-windowed linear FFT power with window-energy
normalization. It requires two complete measurements of at least 10 ms each,
accumulated by sample count across arbitrary input blocks, and at least eight FFT
bins across the smaller channel width/spacing; each channel must pass its threshold
in both. Local noise comes from sidebands 1.5 to 3 channel widths out on either
side, in four blocks each: the mean of the blocks within 6 dB of the third lowest.
A block a transmitter raises by more than that is left out, up to five of the eight;
one it raises by less still counts, so with up to five raised blocks the estimate
reads at most 2.875 times the third lowest block: over a flat floor about 4.6 dB high
(five blocks 4.8 dB above three quiet ones read 3.5 dB high), more where the
uncontaminated blocks themselves differ. Clipping and capture discontinuities invalidate the measurement.
More than 1% of the samples clipped fails it. A sample counts as clipped when either
of its two parts reaches the receiver's clip level. On an RTL-SDR or an rtl_tcp server
that is the dongle's lowest or highest value, and the values one step inside them do
not count. With `DSD_NEO_COMBINE_ROT=0`, or when replaying a cu8 capture recorded with
that older conversion, a capture shifted by a quarter of its rate uses a conversion that
puts the value one step above the lowest as far from the centre as the highest, so after
the quarter-rate shift that value counts too. The shift swaps and mirrors the dongle's
values, so which raw value one step from a limit counts changes from sample to sample;
the lowest and highest always count. Other receivers count 0.999 of full scale. A
failed measurement keeps the request it belonged to and says why it failed: clipped
samples, dropped samples, a changed capture (retune, rate, gain or offset), a sample
that is not a number, or a transform that could not run.
Allocations, FFT size, candidates and total channels are bounded. An unsupported plan
reports "Unsupported FFT measurement plan", and a detector that cannot be allocated
reports "Not enough memory for a measurement".

A span whose measurements keep clipping does not stop the search. When they keep
clipping for one second, or one clipped a second ago and no answer has come since,
the search skips the span and goes on to the next one. It also skips the span when
five seconds have passed since the span's first measurement started, none has
finished, and at least one of them clipped. A skipped span is
measured again on the next pass. Nothing is ever detected from a clipped measurement.
If the only span clips, or every span does, the search keeps going round, and the
pass number keeps climbing. A measurement that fails for another reason, such as
dropped samples or a changed capture, is simply tried again. If none finishes within
five seconds and none of them clipped, the search fails with "No uninterrupted
samples for a measurement". A measurement that finished in time is always used, even
when the search reads it late.

When a span is skipped, the search warns that the receiver is overloaded and names
the range of the first span it skipped in that pass. A later skip in the same pass
does not change the name. The warning stays while spans keep being skipped, and for
the whole of the next pass, so there is time to read it. It clears at the end of a
pass that skipped nothing. It also clears at Resume, including when Resume applies
edited ranges, so a lower gain shows its effect at once; if the span still clips, the
warning comes back a second later. To fix it, Pause, lower the range's receiver gain,
then Resume. The warning is not a refusal or an error: visits, actions and new
detections leave it in place.

The receiver takes in a band at least two to three times wider than the span it
searches at a time, and clipping anywhere in that band spoils every measurement taken
from it. So one strong transmitter can overload the receiver even when it is outside
the range being searched, and the spans near it, a few in a row, are all skipped. A
lower gain, or a filter or attenuator in front of the receiver, keeps it from
clipping.

An Airspy's overload cannot be seen in the I/Q samples libairspy delivers. libairspy
turns the Airspy's real samples into I/Q itself, and that conversion halves their
amplitude and filters one of the two parts, so samples at the Airspy's limits arrive
near half scale and never reach the clip level. Neither Signal search nor the input
level meter shows Airspy clipping. If strong signals are near, lower the Airspy gain.

A strong transmitter's skirt and the window's leakage reach neighbouring channels'
windows, particularly with the default 16 kHz width on a 12.5 kHz grid or on any
grid finer than the width, and would pass their thresholds on their own. So a
transmitter belongs to the grid channel nearest its centre: half a step either side
of the channel's exact position on the range's rational grid, so neighbouring
channels share one boundary however the grid frequencies were rounded. This is
decided once per measurement, on both windows' power together, so a transmitter is
assigned the same way for the whole measurement. It must also hold its own power in
each window (within 10 dB of the other over the bins it occupies), so energy one
window only owes to another transmitter is not sustained. A transmitter whose
modulation differs between the windows (a slow tone half a cycle apart) is still
sustained, as long as the bins it occupies hold its power in both.

Transmitters are located in the spectrum itself, not only among the requested
channels, so one past a range or span boundary counts. Each channel's window climbs
to the transmitter dominating it. That transmitter's segment of spectrum runs out
from its peak to the valley before another transmitter: a dip clearly below the
peak (by the rise threshold below) followed by an equally clear rise, measured on an
envelope that bridges the gaps between an FM transmitter's sideband lines for tones
up to 3 kHz. Across such a valley the segment beyond is taken in when one
transmitter explains the pair better than two (the plateau between a wide FM
transmitter's horns, whose halves are each lopsided), provided the valley stays
within 20 dB of the lower side and the two peaks are within two channel widths. The
centre is the point about which most of the segment's power overlaps its own
mirror image: an internal notch overlaps its mirror notch, a short-term lopsided
spectrum still has a symmetric extent, and a neighbour in the segment overlaps
only the far skirt. A centre with less than 1% of the peak power splits the segment
when two transmitters, each symmetric about its own centre, explain it at least as
well as one (two carriers the envelope bridged), while a carrier its FM modulation
weakens keeps the transmitter whole. With 250 Hz or similarly fine steps the
analysis aggregates bins and refines centres on the FFT bins of the transmitter's
whole body within its channel width, every spectral line taking part, so a tone FM
transmitter whose first sidebands outweigh its carrier is centred on its carrier.

Beside each such transmitter, a separate one is found in two ways. Walking out
from it, the envelope must rise again after the skirt has fallen at least 6 dB, by
a threshold (at least 4.5 dB) that grows with the statistical spread of the averaged
spectrum, and climb above the last ridge before the valley and every ridge passed
since (the transmitter's own outer sideband lines decay one after another). Or,
where its other side is a clean skirt and its spectrum mostly overlaps its mirror
image, the energy beside it stands 10 dB above that side mirrored about its centre,
peaks away from the transmitter's own edge, and makes the envelope itself rise from
a dip (a lopsided transmitter's own skirt only falls, however far above its mirror);
that looks only as far as the first other transmitter, beyond which the mirror says
nothing. Within the transmitter's own
channel width a rise is usually its own spectrum (an FM transmitter's sidebands): it
counts only when the transmitter mostly overlaps its mirror image, the rise stands
10 dB above its own mirror image (sideband lines come in mirrored pairs) and its
valley falls 20 dB below it (a lopsided edge of the transmitter's own modulation
leaves the valley filled). A rise that does not count stays the transmitter's own
until it falls back, even where its envelope reaches past the channel width. Each
separate transmitter is located once: as a transmitter of its own when its own
segment's tallest bin lies beyond the valley; otherwise at the centre of what
remains of it after the mirror (or the valley's level), from where it rose out
through the ripples of its sideband lines to where it falls to a tenth. It is
reported by the channel that owns that centre.

These rules come from measured cases, not a guarantee of detection or uniqueness.
The regressions and sweeps below report every transmitter once at its nearest
channel, including off-grid, wide and noise-like FM, tone FM with carrier nulls,
horns and wide sidebands, CW, AM and 4FSK, on 2.5 to 25 kHz grids, rotation-free
rates and 250 Hz grids, and they report neighbours down to 20 dB below beside each
other. Known limits:

- Two transmitters whose spectra merge or overlap can count as one, at the channel
  of their combined centre (for example a neighbour 3 dB down, 12.5 kHz beside
  5 kHz deviation, at 1.2 to 1.5 kHz bins without rotation, or 5 and 2.5 kHz
  deviation 10 kHz apart), and so can two such transmitters that each fill only one
  window.
- A weak neighbour hidden under a strong transmitter's skirt or splatter, raising
  neither a valley rise nor the envelope (for example 26 dB or more below noise-like
  voice FM, 36 dB below 5 kHz deviation, or 20 dB below a heavily modulated AM
  transmitter), is not reported until that transmitter ends.
- A transmitter whose centre lies outside every channel's window (a window narrower
  than the step, far off-grid) is reported at most once, at the nearest channel its
  sidebands reach, or not at all.
- Within a few hundred hertz of an ownership boundary a short-term lopsided spectrum
  can move a transmitter to the neighbouring channel.
- Two weaker transmitters placed symmetrically within a stronger one's channel width
  mirror each other and are taken for its own spectrum.
- A transmitter whose modulation is lopsided has no symmetric extent about its
  carrier; it is centred where its spectrum is most symmetric, which on 250 Hz
  grids can be a channel or more from its carrier.
- A transmitter whose outer modulation lines grow again after a dip (clipped tone FM)
  can have such a line, beyond its channel width, reported as a neighbour: its pair on
  the other side mirrors it as exactly as a weaker transmitter on either side of a
  strong one mirrors the other, and those are reported.
- A transmitter that sits on a different frequency in each window is not sustained
  for that measurement: a clipped slow tone (45 Hz clipped to 700 Hz on a 2.5 kHz grid)
  whose windows fall on its two dwells matches, window for window, two carriers that
  each fill one window, which must not be sustained. That transmitter is missed at
  about one tone phase in six and found at the others, so a later pass measures it.
- A transmitter wider than the channel width whose slow modulation puts each window
  on a different side of it can be reported a channel from where it sits.
- A weaker transmitter beside a stronger one is located from what rises out of the
  valley between them. In crowded spectrum on 250 or 625 Hz grids that places it
  within its own width, which spans many channels, so it can be reported several
  channels from its carrier; and one wider than the channel width (for example 5 kHz
  deviation with 8 kHz windows) can be reported at its deviation horns, a channel
  either side of its own on a 5 kHz grid.
- A window that only climbs toward a transmitter more than six reaches (twelve
  channel widths) away is that transmitter's skirt and is not reported.
- On a strongly coloured noise floor with 25 kHz widths, local noise can read about
  1 dB below a plain mean; noise alone produced no detections at 3 dB sensitivity in
  the sweeps below.

The coverage planner conservatively uses one usable side of hardware DC per
capture, leaving noise sidebands and edge guards. It explicitly accounts for
capture frequency, rate and Fs/4 ingest rotation. The first remaining channel
anchors each new span, so DC/edge exclusions do not leave gaps. This costs more
captures than an ideal full-bandwidth sweep: the 10 MHz example below uses 22
spans, rather than the planning estimate of 9–10 before exclusions.

## Verification and measured limits

Run the focused native and QML regressions in a Qt-enabled build:

```sh
ctest --preset dev-debug -R 'SIGNAL_(MEASURE|SEARCH|TAP)|UI_QT_QML_SESSION_TOOLS' --output-on-failure
ctest --preset dev-debug -L iq-decode --output-on-failure
```

The probe's order and dwell are measured by `tests/engine/search_schedule_replay.c`
(`DECODE_IQ_SEARCH_SCHEDULE_*`): Signal search refuses an I/Q replay, so it replays a
fixture through the whole decoder with the search's probe forced on from a 4800/4 C4FM
start, landing 0, 350 and 700 ms into the capture, and requires the protocol (on its
profile) within the three-second default. It also takes `--ordinary` (the rotation
without the probe order, for comparison) and `--hold-ms` (keep decoding after the
identification).

The detector tests cover calibrated power, noise, carriers, modulated signals,
bursts, off-grid signals, nearby transmitters, adjacent-channel leakage from a
single strong NFM transmitter (narrow, wide, off-grid, at a range boundary and on a
6.25 kHz grid), weaker separate neighbours (including two either side of a strong
transmitter), clipping (more than 1% of samples at the clip level in either component
fails the measurement, fewer does not, whether the first window or only both together
pass 1%), each RTL conversion's clip level (both rails and the codes next to them,
through the production widening, and a clean tone just under each level measured),
each failure's reason and request ids (from the detector, from the shared tap when a
waiting report is invalidated, the first reason kept, and from a demod thread racing
the requests), non-finite samples mid-frame,
gain/rate/drop boundaries, DC, rotation, edges and fragmented input. They also
cover a neighbour 6 dB down beside 5 kHz deviation on both sides at four bin
alignments; single transmitters on 5 and 6.25 kHz grids at five FFT resolutions
and alignments (tone FM with carrier nulls, horns and wide sidebands, noise-like
FM); an off-grid carrier and low-frame noise-like FM near ownership boundaries;
offset sweeps across boundaries on 5, 6.25 and 12.5 kHz grids and a rational
25000/3 grid, with no gaps or duplicates; a 250 Hz grid of 512 channels, including
a tone FM transmitter whose first sidebands outweigh its carrier; a transmitter's
own decaying sideband lines past its channel width; windows that wrap FFT bin 0,
rotation-free capture and channels at the DC and edge guards; transmitters 25 and
37.5 kHz apart (local noise), equal ones 5 and 10 kHz apart on fine grids, a carrier
6 dB down 5 kHz beside a stronger one within its window, a weak neighbour on an
ownership boundary, transmitters present in only one window each against one whose
45 or 50 Hz tone puts its windows on either side of its carrier, a clipped 45 Hz tone
measured across its changes of side against two carriers at its dwells that each fill
one window, a carrier in one window beside a continuous transmitter, a transmitter with
lopsided modulation whose skirt stands far above its mirror, a two-tone wide FM
transmitter whose lobes stand either side of a valley, and noise alone at 3 dB
sensitivity. The shared tap is tested for
reports delivered only to their own request, cancels and capture changes, with a
feeding thread racing requests, polls and cancels. An I/Q replay stream checks that
stopping a stream leaves the tap with no capture or latest-sample time, and that the
next stream publishes its own. A coordinator regression runs
the real detector and tap on synthetic capture I/Q over three passes at six capture
alignments and checks that only the transmitter's channel is ever visited; it also
starts a search on a tap a stopped stream has emptied, which waits for the first
block and then plans its first span from it. On the same tap, an NFM visit serviced
by the main loop and a digitally confirmed visit serviced only by the in-frame yield
check each follow 12 dB and 6 dB level changes in the live strength within three
intervals, withdraw a level the tap stops refreshing (a producer drop with every
block, or clipped samples) within three intervals and a retry, show a fresh level
once measurements succeed again, and publish no level for an ended visit; a clipped
level on a main-loop visit is withdrawn the same way. A transmitter that overloads the
receiver has its span skipped on every pass with the overload warning and the search
never fails; once its level is back in range it is visited, and the first pass that
skips nothing clears the warning. Coordinator
tests exercise stale reports and controls, deferred/failed tunes, fresh-sample
waits, short probes, fallback, hold during tuning, quiet release, an analog
monitor that has not judged the landed channel yet (and its deadline), visit caps,
live strength, span measurements that clip (a span skipped once clipping lasts a
second, a clip followed by no answer included, or at five seconds when the first clip
came late or clips were mixed with drops; nothing skipped under a second; a single
span and every span clipping keep searching with the pass climbing), failures that
are not clipping, no answer at all and clips of an earlier request (the search fails
at five seconds), a finished report read late (used, not failed or skipped), and the
overload warning (named at the first skip of a pass, kept through visits, actions and
Pause, cleared by a pass that skips nothing, Resume and a restart with edited
ranges), the two avoid lists (1,024 permanent and 1,024 session avoids at once,
a session avoid of a permanent frequency adding nothing, Stop avoiding keeping a
permanent avoid, a permanent avoid added or removed mid-search taking effect at the
next tick, even on a held visit, and session avoids refused after a failure),
pause/restart and scoped restoration, that a
Pause or a failure (a stalled or lost input during a held visit) runs the carrier boundary
once, so a call it interrupts ends there, and that a session ending under a search leaves
the frequency it started from.
Stalled-input regressions check that the live read gives up after 100 ms only while
a search owns the tuner, and that the FSK, monitor and CQPSK symbol readers alike
take that as an interruption rather than the end of the session, then read the
rest of the frame as erasures without waiting again. Cut-frame regressions feed every
digital decoder (D-STAR, ProVoice, P25 Phase 1 and 2, DMR, NXDN, dPMR, YSF, X2-TDMA,
EDACS, M17) a frame interrupted part-way and check that nothing read across the cut
plays, publishes, captures or reports evidence.
Persistence and Qt tests cover bounded history, duplicate suppression, failed
writes/retry (history and avoids each stay owed until their own write succeeds,
including when storage only recovers by close), files that can't be read (each
kept byte for byte by the first save and never touched by a run that saves
nothing: damaged, torn, unopenable and read-error journals, invalid and
NUL-holding avoid lists, a failure after the rename and its retry, a kept
journal or an unknown name blocking the earlier journal, the earlier journal
reported and left in place, folders and FIFOs never moved, leftover temporary
files), recreation, fractional steps,
ambiguous matches, nested channel maps, immutable saves (including each source's own
receiver settings and the detection's gain mode reaching the saved system), phone
text scaling and navigation ownership. They also check that connection and USB-access
failures reported after Start or Resume still reach the search screen beside its own
refusals, that status-only refreshes leave history untouched (it is copied only when its store
revision moves), session avoids (read from the search's own list, shown only for the running
search and never after it failed or stopped), permanent avoids changed by a row
action without the decoder (including at the Stop edge) and loaded once when the
file or a backup repeats one, the aggregate 100,000-channel check before a start
is submitted, and that a start the engine rejects with no search left owns nothing
and is retired when the decoder session ends, so a recreated frontend never restores
the search screen over a later ordinary session (a path Qt 6.11.2 never takes; see
`android/README.md` "Known limits"). A rejected restart of a paused
search keeps that search's phase, session and ownership; only its message changes.
A Resume keeps the paused search's session, while a start after Stop takes a new one
even before the screen's status tick has seen the Stop.
Leaving the search (its Back, the system Back) or a Start it refuses abandons a
start still waiting for USB permission, so the grant starts no session, while a
start Home left waiting survives, and when it is granted with the search screen open
that screen closes rather than present the session as a search; Stop and an arm the screen refuses (missing or
invalid ranges) leave nothing armed. A start the decoder's command queue turned away
because the host reported Running before the decoder took commands (Android raises it
just ahead of opening command admission) stays armed and goes in once, when
initialization is reported or at a later status tick, whichever comes first; a session
that stops, fails or ends before then takes the arm with it, so the next ordinary
session starts no search. A screen reopened over a running search after recreation
(a path Qt 6.11.2 never takes; see `android/README.md` "Known limits") takes its
receiver (USB, Airspy or rtl_tcp server) from the session's options snapshot, whether
that snapshot arrives before or after the screen, offers that receiver's gain
controls in a paused range edit, and keeps it through Stop and a restart.
The overload warning reaches the screen as its own fields, never in the message; the
screen words it per phase and radio as the message's last line, drops it once the
search fails or stops, keeps the Now panel still as it comes and goes (also at 360 px
with large text), and names it at a screen reader's pace: at once as it appears or
clears, a new range name at most every period, and nothing while a sheet covers it.
The app-control provenance regression also checks that a later false sync or
unvalidated code change cannot enrich an already confirmed detection during a
periodic refresh, and that a new detection starts without the preceding details.

Local validation on 2026-10-12 passed all 1,003 tests in the Qt-enabled Debug build
(including 196 `iq-decode` cases), all 748 tests in the radio-off build, and eight
focused ASan/UBSan tests covering the detector, coordinator, history, provenance,
retuning, squelch and trunk scanning. The broad quality preflight passed, including
architecture checks, strict static analysis, a full Clang analyzer rebuild,
repository/dependency checks and fuzz smoke tests.

The manual benchmark opens the explicitly supplied hardware and is intentionally
not registered as an automatic CTest:

```sh
cmake --build --preset dev-debug --target dsd-neo_test_signal_search_bench
DSD_SEARCH_BENCH_MODE=search build/dev-debug/tests/dsd-neo_test_signal_search_bench \
  --frontend none -fA -i rtl:0:450M:0:0:48:0:1 -o null
```

Repeat with `DSD_SEARCH_BENCH_MODE=sweep` and `serial`. All three traverse
450–460 MHz. Serial reads at least 40 ms of fresh NFM samples per 12.5 kHz channel;
sweep uses the existing 3.5-second dwell per capture span without Qt rendering.
`hit` stops at the first RF detection (or reports an empty pass). This harness is
a timing reference, not a production search CLI.

For a reproducible RF detection through the complete live network-input path,
without physical hardware, run the NumPy-based loopback source:

```sh
python3 tools/bench_signal_search_tcp.py build/dev-debug/tests/dsd-neo_test_signal_search_bench
```

It emits paced NFM-modulated I/Q at a fixed RF frequency, responds to rtl_tcp
frequency/rate commands and checks the first detected frequency and the 100 ms RF
publication target. It does not enable searching in production I/Q replay.

`ENGINE_SIGNAL_SEARCH_TETRA_RIG` (label `scan-rig`) runs whole searches the way
the app starts them (the app-control queue, observer and history store) on a paced
rtl_tcp scene of real-air and synthetic TETRA fixtures, after an analog and an Auto
visit, and checks each detection's protocol, access code and site line, the history
read back, and the 2.1-second quiet time (see `docs/testing.md`). The figures under
[Measured times and costs](#measured-times-and-costs) were taken with a local
harness around the same rig executable, `dsd-neo_test_signal_search_rig`, on
Release builds, playing the scenes listed there; the harness is not part of the
repository. `ENGINE_SIGNAL_SEARCH_DMR_CAPMAX_RIG` runs the same rig without `-F` on a
synthetic RAS Capacity Max payload channel (RAS signatures and a P_SYS_PARMS short LC,
no C_ALOHA) and checks that its site reads with the numbers as sent live, on the ended
detection and in the history read back.

Local Linux Debug measurements on 2026-10-12, RTL-SDR USB device 0 at 1.536 Msps,
hardware gain auto, 801 channels, 16 kHz channel width and 15 dB sensitivity:

| Mode | Traversal | Detail |
| --- | ---: | --- |
| Signal search, empty pass | 4.944 s | 22 spans; 4.429 s acquisition, 0.515 s measurement, no identification/listening visits |
| Sweep reference | 25.610 s | 7 capture spans at 3.5 s dwell, no rendering |
| Serial reference | 179.335 s | 801 tunes and 40 ms fresh-sample windows |

This run was 5.18× faster than the headless sweep reference and 36.27× faster than
the serial reference. Including startup/shutdown, this search process used 0.104 s
user CPU and 0.046 s system CPU over 5.899 s, with 48,316 KiB peak RSS. A repeat
after finalizing publication timing took 4.939 s (4.432 s acquisition, 0.507 s
measurement); its maximum report latency from arrival at the measurement tap of
the completing input block to native publication was 2.007 ms. Acquisition
includes tuner settling and buffered transport; the detector cannot inspect
samples that have not arrived.

The paced loopback rtl_tcp run detected the synthetic 163.0125 MHz NFM transmitter
in 155 ms: 129 ms acquisition and 25 ms measurement, with no identification or
listening visit included. RF publication took 1.058 ms after the completing input
block arrived, below the 100 ms target. This validates the live network-input path
with a local synthetic source; it does not measure remote network latency.

The sweep reference does not measure the actual Qt renderer. These are local
observations, not hardware-independent performance guarantees. Qt polls native
status every 250 ms; rendered UI latency, rtl_tcp transport delay, Airspy/Soapy
hardware timings and Android screen-off behavior need device measurements. No
Android device was attached for this run.

Analog receive-path A/B against `a020cbdee`, using `tools/replay_ab.sh` with the
repository's NFM/AM real-speech excerpts, produced identical metrics in 12 repeats
per build: NFM in-band ratio 17.73 dB, audible duration 3940 ms, RMS −25.97 dBFS;
AM 31.90 dB, 6160 ms, −23.93 dBFS. These excerpts have no event realization offsets;
the repeats are deterministic checks of two fixtures, not independent RF trials.
Longer independent real RF captures remain useful acceptance evidence.

## Quiet-channel calibration

The scan skip-silent check (issue #834) calls a landed conventional channel quiet only when every one of nine
back-to-back sub-windows (each the smallest whole number of transforms of at least 10 ms) reads a channel power over
the lower of the capture-wide noise reference and its own sideband floor across the same bins, (S+N)/N, below one
fixed threshold in every judged width class, no class's sideband floor stands over the floor guard, and the reference
span is not occupied (below). It shares Signal search's channel measurement.
`DSD_SIGNAL_QUIET_THRESHOLD_DB`, `DSD_SIGNAL_QUIET_FLOOR_ESTIMATOR` and `DSD_SIGNAL_QUIET_GUARD_DB`
(`src/io/radio/signal_measure.cpp`) and the domain `dsd_signal_quiet_rate_supported()` /
`dsd_signal_quiet_analog_supported()` come from the calibration below; changing the measurement means running it
again. The figures below are from the run that added NFM 10, 12 and 15 kHz and AM 8.333 kHz and measured every NFM
width with both transmitters, in the RTL tap's geometry; it left the measurement as it was. That run judged every
ratio against the capture-wide reference alone. The shipped rule judges it against the lower of the reference and the
sideband floor, which can only raise a ratio, so its active figures are lower bounds of what the shipped rule reads; its
noise-only figures are not, and were measured again under the shipped rule (the end of "Selection and validation").

Only that nine-sub-window reading is calibrated, here and in the native Airspy's calibration below alike.
`--scan-skip-silent-ms` (an expert setting, see
[Reading length (experts)](trunk-scan.md#reading-length-experts)) asks the detector for another count of sub-windows
of the same length, and the same threshold and guard judge it uncalibrated. The driver takes `--windows N` for a short
check of such a count (`dsd_signal_quiet_request::windows`); a run of it is not a calibration. Since issue #834's
follow-up every scan request also starts its reading 10 ms of samples after its capture
(`dsd_signal_quiet_request::lead_pairs`), which leaves what the calibration measured unchanged.

### Reception thresholds

`tools/scan_quiet_reception.py` measures the lowest S/N at which dsd-neo still receives each mode: S/N is the
signal's power inside the mode's class width (12.5 kHz, 6.25 kHz, or the configured analog width; DMR MS during its
bursts) over the noise inside the same width. Digital modes need 90% of the frames sent to pass CRC/FEC in a 10 s
signal; analog needs 12 dB SINAD of a 1 kHz tone (NFM at 60% of the transmitter's maximum deviation, AM at 30%
depth). Each is the median of five noise seeds on a 0.5 dB grid.

NFM is measured at every width with two transmitters: a 12.5 kHz channel's (2.5 kHz maximum deviation, so a 1 kHz tone
at 1.5 kHz deviation) and a 25 kHz channel's (5 kHz, so the tone at 3 kHz deviation). Each also sends speech-like audio,
16 tones from 300 to 3000 Hz weighted towards the low ones as speech is, at a 2.5 or 5 kHz peak deviation, which must
come out at 12 dB S/N over that band. AM is measured with the carrier on the channel and with it 1 kHz inside the
channel's edge. Every one of these rows is its own condition in the trials below, each 1 dB under its own threshold. The
rows the previous calibration kept (one per NFM width; at 11.25, 16 and 20 kHz it measured both transmitters and kept
the lower) give the same thresholds as then.

| Mode | Class | Threshold S/N |
| --- | --- | --- |
| M17 | 12.5 kHz | 6.0 dB |
| DMR BS | 12.5 kHz | 7.5 dB |
| DMR MS (burst-on) | 12.5 kHz | 7.5 dB |
| P25 Phase 1 | 12.5 kHz | 8.0 dB |
| YSF | 12.5 kHz | 9.0 dB |
| P25 Phase 2 | 12.5 kHz | 9.5 dB |
| NXDN96 | 12.5 kHz | 10.0 dB |
| dPMR | 6.25 kHz | 8.0 dB |
| NXDN48 | 6.25 kHz | 11.0 dB |
| D-STAR | 6.25 kHz | 12.0 dB |

| NFM width | 12.5 kHz channel's tone | 25 kHz channel's tone | Speech-like, 2.5 kHz peak | Speech-like, 5 kHz peak |
| --- | --- | --- | --- | --- |
| 8 kHz | 10.5 dB | 7.0 dB | 15.5 dB | 9.5 dB |
| 10 kHz | 10.0 dB | 6.5 dB | 14.5 dB | 9.0 dB |
| 11.25 kHz | 9.5 dB | 6.5 dB | 14.0 dB | 8.5 dB |
| 12 kHz | 9.5 dB | 6.5 dB | 14.0 dB | 8.5 dB |
| 12.5 kHz | 9.5 dB | 6.5 dB | 13.5 dB | 8.5 dB |
| 15 kHz | 9.0 dB | 6.5 dB | 13.0 dB | 8.0 dB |
| 16 kHz | 8.5 dB | 6.0 dB | 12.5 dB | 8.0 dB |
| 20 kHz | 8.0 dB | 6.0 dB | 11.5 dB | 7.5 dB |
| 25 kHz | 7.5 dB | 6.0 dB | 11.0 dB | 7.0 dB |

| AM width | Carrier on the channel | Carrier at the edge |
| --- | --- | --- |
| 5 kHz | 23.0 dB | 22.0 dB |
| 6 kHz | 22.5 dB | 21.5 dB |
| 8 kHz | 21.5 dB | 20.0 dB |
| 8.333 kHz | 21.5 dB | 20.0 dB |
| 10 kHz | 21.0 dB | 19.5 dB |
| 15 kHz | 19.0 dB | 17.5 dB |
| 20 kHz | 18.0 dB | 16.5 dB |

X2-TDMA and ProVoice have no sourced bandwidth and time structure, so they get no check and are not calibrated.

### Domain: rates and widths

The check runs only where the calibration rendered and validated it, matched exactly; anything between gets no check.

- Capture rates (`dsd_signal_quiet_rate_supported()`, every class): the RTL rate planner's 1.024, 1.152 and
  1.536 Msps (the request is the DSP bandwidth rate times the power of two nearest a good RTL-SDR rate,
  `rtl_downsample_passes_for_rate_in()` in `src/io/radio/rtl_sdr_fm.cpp`; the selectable DSP bandwidths 4 to 72 kHz
  give only these three, and an RTL-SDR or rtl_tcp stream runs the request as asked), an Airspy's 2.5, 3, 6 and
  10 MS/s, and the common RTL-SDR rates a SoapySDR device may be given, which picks its own nearest rate: 0.96, 1.2,
  1.28, 1.44, 1.6, 1.8, 1.92, 2.048 and 2.4 Msps. A SoapySDR device that runs any other rate gets no check. A HackRF
  through SoapySDR normally runs 10 MS/s and is checked there, on the 10 MS/s calibration, which used a flat noise floor; an
  Airspy HF+ runs its own rates below 1 MS/s and gets no check. An Airspy through SoapySDR gets no check at any rate:
  its passband leaves the reference under or over the channel's noise by an amount nobody has measured. Nor does a
  SoapySDR device that cannot be ruled out as an Airspy, at any rate: one reached through SoapyRemote (the `remote`
  module, whether named or found by discovery), which can deliver any device at any rate, or one opened by a module
  dsd-neo does not know. The device is identified by the module SoapySDR selected to open it (airspy, airspyhf, hackrf,
  rtlsdr, sdrplay, plutosdr, bladerf, lime and limesuiteng for LimeSuite and LimeSuiteNG, uhd, SDDC); its reported
  keys count only when they name an Airspy, and the argument text (hostnames, labels, serials) never counts.
- A native Airspy input (`-i airspy`) delivers centred I/Q with no quarter-rate shift, tuned on the channel. It is
  checked under its own policy at 2.5, 3, 6 and 10 MS/s (`dsd_signal_quiet_airspy_centred_rate_supported()`), with
  the reference span narrowed to the flat part of its passband (±0.25 of the rate at 2.5 and 3 MS/s, ±0.375 at 6 and
  10 MS/s) and the channel judged at 3.2 dB instead of 5 dB. An RTL-SDR with offset tuning on, or a receiver on the
  default geometry (RTL-SDR, rtl_tcp, SoapySDR) with the shift turned off, gets no check; a native Airspy has no shift
  to turn off, and `DSD_NEO_DISABLE_FS4_SHIFT=1` leaves its check as it is.
- Analog widths (`dsd_signal_quiet_analog_supported()`, given the kind as `dsd_opts.analog_demod` carries it): NFM 8,
  10, 11.25, 12, 12.5, 15, 16, 20 and 25 kHz and AM 5, 6, 8, 8.333 (8333 Hz), 10, 15 and 20 kHz, each rendered as
  that kind at every admitted rate. These are the Radio sheet's steps (`src/ui/qt/qml/Util.js`) and, for NFM 10, 12
  and 15 kHz and AM 8.333 kHz, widths the terminal, the CLI and the config can set. The engine takes any whole Hz
  from 8000 to 25000 (NFM) or 5000 to 20000 (AM); a width off its kind's list gets no check, for example NFM 13.5 kHz,
  NFM 8.333 kHz, which was rendered only as AM, or AM at 11.25, 12, 12.5 or 16 kHz, which were rendered only as NFM.

### Driver and conditions

`dsd-neo_test_signal_quiet_calibrate` (`tests/io/signal_quiet_calibrate.cpp`, built with the tests) runs the
stand-alone quiet detector, the one the shared tap runs. CTest never runs a calibration with it, only two short checks
of the driver itself: `IO_SIGNAL_QUIET_CALIBRATE_OUTPUTS` checks its outputs on rendered tones, and
`IO_SIGNAL_QUIET_CALIBRATE_CHOOSE` runs one condition at a time on a tiny source set, to check that the driver refuses
a source too short for a condition it renders (one `--filter` selects for the phase, `--phase snr` included) and no
other. Its signals are the reception tool's own clean sources (`--export-sources DIR`), interpolated to the capture
rate in the frequency domain so each band's power is unchanged, and placed in the RTL tap's geometry (tuned a quarter
of the rate above the channel, the ingest rotation bringing the channel to the samples' 0 Hz) with a random start,
phase and sample alignment per trial. The S/N is the tool's; the driver's `--phase snr` renders each wanted signal as
the trials do and measures it back from the samples: over 100 trials each it lands within 0.13 dB of the target for
every row at every rate. Every digital mode and every width this run added is within 0.06 dB; the largest are AM with
the carrier at the edge (up to 0.10 dB) and NFM 8 kHz with the 25 kHz channel's tone (0.13 dB at 1.2 Msps). The
reception run also writes `driver_modes.tsv`, which hands the driver every analog row with its width and threshold
(`--modes-file`); the digital rows are the driver's own, with the names, and so the seeds, they always had.

Active trials sit 1 dB below each mode's reception threshold:

- every digital mode at all 16 rates, offsets 0, ±500 Hz and ±1 kHz (and ±2.5 kHz for 6.25 kHz classes);
- DMR MS at random burst phase and sample alignment with its 1.5 ms ramps, and again with its region B power at the
  mask limits (+1 dBp, then −3 dBp for the last third of the burst, or the reverse);
- every NFM and AM row (each NFM width with both transmitters, tone and speech-like, each AM width with its carrier
  on the channel and at the edge) at every rate, with the channel on a transform bin and a quarter and half a bin off
  it;
- AM offset-carrier scenes inside a 20 kHz width at every rate: one carrier at ±2.5, ±5 or ±8 kHz, and the 2-, 3-, 4-
  and 5-carrier systems (±5; 0, ±7.3; ±2.5, ±7.5; 0, ±4, ±8 kHz), the scene's total power at the threshold;
- every mode and analog row (1.536 Msps) with a C4FM neighbour (the P25 Phase 1 source) ±12.5 or ±25 kHz away at
  +5 to +30 dB in 2.5 dB steps and +35 to +50 dB in 5 dB steps (15 levels) over the wanted signal's power in its class
  width, on one side and on both; a floor sloping ±0.1 or
  ±0.3 dB/kHz through the channel (0 dB there, held flat beyond ±100 kHz); and a broad interferer (a Gaussian hump of
  30 kHz sigma, 20 dB over the floor at its peak, centred on the channel or 40 kHz either side). On a shaped floor the
  S/N is over the noise and interference inside the width. These scene parameters are the calibration's own choice;
  the specification names the scenes;
- mixed requests: digital modes judged in both digital classes, analog rows in all three.

Noise-only conditions judge each class and analog width at each rate and bin position, and the mixed sets: 11,578
conditions in all (10,316 active, 1,136 noise-only, and 126 noise-only on a sloped floor or a broad interferer,
reported but not gated). Selection ran 2,000 trials per condition, validation 3,000 with fresh seeds. Every trial has
its own seed, so the results do not depend on the thread count.

### Noise reference and floor guard

Each sub-window takes a capture-wide noise reference from the same transforms: the lower quartile of the per-bin
powers whose hardware offset (the bin's frequency less the ingest rotation, folded into ±half the rate) clears the
hardware DC guard, stays inside 0.45 of the rate and lies outside the channel's widest class, scaled to the mean that
quartile implies for Gaussian noise averaged over the sub-window's transforms (a chi-square of twice as many degrees
of freedom, by the Wilson-Hilferty approximation). The scaling makes noise alone read about 0 dB at every rate and
width. The ratio is the channel's power across the channel's bins over the lower of that reference and the channel's
sideband floor (Signal search's trimmed mean of the eight sideband blocks 1.5 to 3 widths out), on every receiver.
The lower one can only raise the ratio, so it never adds a quiet verdict.

That scaling holds only while the span's bins are noise. When transmitters or a raised floor fill a share of the span,
the lower quartile lands higher up the noise that is left, and the reference reads high: about 0.1 dB at a tenth of
the span, 0.4 to 0.6 dB at a third and 0.8 to 1.1 dB at a half. Where the channel's sidebands stand on its own noise,
the sideband floor is then the lower and the ratio is judged against it, so the channel reads what it reads on clean
noise: with 70% of the span raised only 1.5 dB at 1.6 Msps, judging against the reference alone let a weak M17 signal
read 4.88 dB, under the threshold, while the lower of the two kept every reading at 5.85 dB or more over 200 trials
(over 3,000 fresh trials of every occupied capture the lowest reading the check kept was 5.54 dB; the end of "Selection
and validation"). When the raise covers the sidebands too, both noises read high; each sub-window therefore also counts
the share of the span's bins over the 98th percentile the reference implies for noise, and when that share is more than
5% over the 2% noise alone puts there, the request is invalid and that visit gets no skip
(`DSD_SIGNAL_QUIET_OCCUPANCY_SHARE`). A reference the check keeps can still read high: about 0.3 dB in simulation when
2.6 to 3 dB is raised over part of the span, but a broad, low raise moves few bins over the percentile, and with 70%
of the span raised 1.5 dB (six transforms a sub-window, 2,000 bins) the check kept every reading and the reference
read 0.95 dB high on average. Noise alone typically stays under 1.5% over the 2% in simulation, but not always: the
RTL-SDR validation below voided 8 of its 3,408,000 noise-only trials, so a silent channel now and then keeps its
normal timing. A floor with a lower part inside the span trips it too: a speed cost, never a missed signal.

The check counts bins over a level it takes from the span itself, so it needs part of the span left on the noise.
When a raise fills much of the span and reaches the channel's sidebands, while the channel itself stays clear, the
lower quartile and the sideband floor both stand on the raised floor, few bins stand over the level they imply, and
the check does not see it: the channel reads lower by about the raise, on every receiver. Three quarters of the span
is roughly where that sets in, not a boundary below which the check protects: on a native Airspy with a 2 dB dip at
the channel, 70% of the span raised 1.5 dB already let 2 of 100 readings of an M17 signal at 5.0 dB S/N read quiet
at 3.2 dB. In rendered captures with 95% of the span raised, an M17 signal at 6.0 dB S/N read 3.96 dB on the RTL
capture geometry with a 3 dB raise (100 of 100 readings quiet at 5.0 dB) and 2.03 dB on the native Airspy with the
dip (99 of 100 quiet at 3.2 dB); raised 10 dB it read under 0 dB on both. A raise of 1.5 dB is enough: the same
signal at 5.0 dB S/N, 1 dB under its reception threshold, read quiet in 6 of 20 readings on the RTL geometry at
1.536 Msps and 13 of 20 on the native Airspy with the dip (95% raised on both sides). Such a channel can be skipped
while it carries a weak signal. See Limits.

The first calibration judged the ratio against the local floor instead, Signal search's trimmed mean of the eight
sideband blocks 1.5 to 3 widths out. Neighbours on both sides 25 kHz away at +10 to +25 dB lifted that floor by 3 to
8.7 dB, the wanted signal's ratio fell by as much, and a signal dsd-neo still receives read quiet: 4,771 of 3,564,000
such trials at the 4.1 dB threshold it used then. Judged against the lower of the reference and that floor, the ratio
does not move when neighbours raise the floor beside the channel: the reference is then the lower.

The sideband floor (the trimmed mean) also serves as a guard. When a class's floor stands more than
`DSD_SIGNAL_QUIET_GUARD_DB` (8.7 dB) over the reference, the reference does not stand for the noise round the channel
(a front end whose floor is far from flat, a strong broad interferer, strong transmitters crowding the sidebands), so
the request is invalid and the channel is never skipped. The guard was set under the first calibration, 0.5 dB under
the lowest floor rise (9.23 dB) of any active trial whose ratio fell inside the threshold's margin, rounded down, and
is kept as it was. Judged against the reference, no active trial needs it: the lowest active ratio is 5.58 dB with
the guard and without it. Highest floor rise (trimmed mean) at 2,000 trials per condition: noise alone 2.39 dB, every
signal scene without a neighbour, slope or broad interferer 2.35 dB, a neighbour on one side 4.73 dB.

The reference runs only while a quiet request is armed, nothing on the decode path. On one core (the driver's
`--phase cost`, on a host loaded by other work, so high) a whole request takes 0.16 to 0.76 ms at the RTL and SoapySDR
rates, up to 1.2 ms at 2.5 and 3 MS/s and 1.2 to 3.7 ms at 6 and 10 MS/s; the reference alone (the same bin selection
and quartile, nine times per request) is 9 to 94 µs of it at the RTL and SoapySDR rates, up to 0.18 ms at 2.5 and 3 MS/s
and up to 0.41 ms at 6 and 10 MS/s. Judging the ratio against the reference instead of the sideband floor costs nothing
measurable: run against the earlier detector under the same load, the request time differs by a median of 0.4% (−1.6% to
+5.0% over the 80 rate and class cells).

At 8.7 dB (validation, below) the guard voids no noise-only trial and no trial of any signal scene without a neighbour,
slope or broad interferer. It voids 26% of the trials with neighbours on both sides (388 of those 1,800 conditions
always, 1,245 never, 167 partly), the broad interferer (80%; 140 of 180 conditions always) and the sloped floors (89%;
172 of 240 always, both the rising and the falling slopes: in the tap's geometry the reference spans the capture on both
sides of the channel, which the clamped slope leaves 10 to 30 dB from the channel's floor). Noise alone on the same
floors is voided as often (on a broad interferer 80%, on a slope 89%). Those scenes are busy whatever is on the channel:
the cost is speed, not a missed signal.

### Selection and validation

With the guard at 8.7 dB, `A` is the lowest max-of-9 ratio over every valid active trial (2,000 per condition) and
`N95` the highest per-condition 95th percentile of the noise-only max-of-9 ratio, a voided noise-only trial counting
as busy (none was). A threshold `T` in `(N95, A − 0.5 dB]` misses no active trial with 0.5 dB to spare and leaves at
most 5% of noise-only channels busy.

| Floor estimator (for the guard) | A | at | N95 | at | Interval |
| --- | --- | --- | --- | --- | --- |
| Trimmed mean | 5.58 dB | M17, −500 Hz, 1.6 Msps | 2.02 dB | noise, AM 5 kHz, 2.4 Msps | (2.02, 5.08] dB |
| Lowest block | 5.58 dB | M17, −500 Hz, 1.6 Msps | 2.02 dB | noise, AM 5 kHz, 2.4 Msps | (2.02, 5.08] dB |

The ratio no longer depends on the estimator, and the guard voids no trial that sets either end, so both intervals
are the same. The check keeps the trimmed-mean floor for the guard and ships with T = 5.0 dB (A − 0.5 dB, rounded
down), against 4.1 dB when the ratio was judged against the sideband floor. This run left T, the guard and the
estimator as they were and checked that they still hold for the added rows and widths. Lowest valid active ratio per
condition group (guard 8.7 dB):

| Group | Conditions | With a valid trial | Lowest ratio | At |
| --- | --- | --- | --- | --- |
| Digital, offsets | 896 | 896 | 5.58 dB | M17, −500 Hz, 1.6 Msps |
| Digital, mixed classes | 160 | 160 | 7.27 dB | dPMR, 1.6 Msps |
| DMR MS at the mask limits | 80 | 80 | 6.76 dB | −500 Hz, 1.6 Msps |
| Analog | 2,400 | 2,400 | 5.62 dB | NFM 16 kHz, 25 kHz channel's tone, 1.024 Msps |
| Analog, mixed classes | 800 | 800 | 7.11 dB | NFM 8 kHz, 25 kHz channel's tone, 1.6 Msps |
| AM offset carriers | 160 | 160 | 15.47 dB | 4 carriers, 1.28 Msps |
| Neighbour on one side | 3,600 | 3,600 | 5.59 dB | M17, +35 dB, 25 kHz above |
| Neighbours on both sides | 1,800 | 1,411 | 5.78 dB | M17, +7.5 dB, 25 kHz |
| Sloped floor | 240 | 68 | 14.76 dB | NFM 16 kHz, 25 kHz channel's tone, +0.1 dB/kHz |
| Broad interferer | 180 | 40 | 22.11 dB | NFM 25 kHz, hump 40 kHz above |

Per rate (digital classes) the lowest valid active ratio is 5.58 to 6.16 dB and the noise-only 95th percentile 1.67 to
1.79 dB; per analog width (all rates) the lowest valid active ratio is 5.62 dB (NFM 16 kHz) or more and the noise-only
95th percentile 0.96 dB (25 kHz) to 2.02 dB (AM 5 kHz). Of the widths this run added, the lowest is NFM 12 kHz with
the 25 kHz channel's tone, 5.92 dB; their noise-only 95th percentile is 1.21 (NFM 15 kHz) to 1.59 dB (AM 8.333 kHz).
The DMR rows read 6.75 dB (BS) and 5.97 dB (MS, with neighbours 12.5 kHz away on both sides).

Validation at 5.0 dB and the 8.7 dB guard with fresh seeds, 3,000 trials per condition at every one of the 16 rates
and for every analog row: no quiet verdict in any of the 10,316 active conditions (30,948,000 trials; the one-sided
95% bound is about 1.0e-3 per condition). The lowest valid active ratio was 5.67 dB (NFM 16 kHz, 25 kHz channel's
tone, 1.024 Msps), 0.67 dB over the threshold. No noise-only trial read busy in any of the 1,136 noise-only
conditions (3,408,000 trials; the highest max-of-9 ratio was 3.48 dB), against the 5% allowed. The run took 3 hours
23 minutes on 30 threads, on a host busy with other work. On the 4,693 conditions it shares with the previous
calibration's validation (the same names, so the same seeds), the voided, quiet and busy counts are identical and the
ratios agree within 0.01 dB, except in the DMR rows (up to 0.5 dB): the DMR test signal generator changed after that
run, so the DMR figures here are this run's.

Issue #834's follow-up measured the RTL-SDR path again under the shipped rule and the occupancy check, at all 16 rates
and with fresh validation seeds, before the detector's FFT library changed (which moves no verdict, and no reading by
more than 0.002 dB). The noise-only conditions (1,136, 2,000 selection trials each) read an N95 of 2.42 dB (noise,
AM 5 kHz, 1.6 Msps), so the interval is (2.42, 5.08] dB and still holds 5.0 dB. In validation (3,000 trials) no
noise-only trial the check kept read busy, the highest reading 4.30 dB; the check voided 8 of the 3,408,000 trials,
which count busy, at most 2 of 3,000 in one condition. The occupied captures (3,840 active conditions) lost 73% of their
validation readings to the check, and 2,555 of them kept none; no kept reading was quiet, the lowest 5.63 dB in
selection (M17, 10% occupied +1.5 dB, one side, 1.6 Msps) and 5.54 dB in validation (M17, 70% occupied +1.5 dB, both
sides, 1.6 Msps). The `-8` masks and the cross group on this path are in the mask table under [Native Airspy
calibration](#native-airspy-calibration).

### Neighbour sweep

A C4FM transmitter 12.5 or 25 kHz away, above, below or on both sides, at +5 to +30 dB over the wanted signal in
2.5 dB steps and +35 to +50 dB in 5 dB steps, for every mode and analog row at 1.536 Msps (5,400 conditions, 3,000
trials each in validation): no quiet verdict at any level. Lowest valid ratio over all modes and widths:

| Spacing | Side | Lowest valid ratio, any level | Voided |
| --- | --- | --- | --- |
| 12.5 kHz | one side | 5.78 dB (M17, +5 dB below) | 0% |
| 12.5 kHz | both | 5.74 dB (M17, +5 dB) | 12% at +5 dB to 25% at +50 dB |
| 25 kHz | one side | 5.74 dB (M17, +15 dB below) | 0% |
| 25 kHz | both | 5.74 dB (M17, +17.5 dB) | 6% at +5 dB to 60% at +50 dB |

Under the first calibration the 25 kHz pair at +10 to +25 dB lowered the wanted ratio by as much as the floor rose
(the lowest valid ratio fell to −0.5 dB); judged against the reference, the lowest valid ratio at each of those levels
is 5.74 to 5.87 dB, as with no neighbour. With neighbours 12.5 kHz away on both sides, the 6.25 kHz classes and AM 5
and 6 kHz are voided at every level (dPMR at 96% or more), and NFM 8 kHz and AM 8 and 8.333 kHz at the higher
levels: their sideband blocks hold the neighbours.

### Native Airspy calibration

The native Airspy's centred policy has its own calibration, run with the same driver on the Airspy's centred capture
(`--geometry centred`) at 2.5, 3, 6 and 10 MS/s. Its signals pass through modelled receiver responses, fixed in
hardware coordinates: the nominal Airspy passband, a steeper one, the nominal mirrored, a flat one, the nominal with a
2 dB dip over three channel widths at the channel, and the nominal with flat ADC noise 10 dB under, level with and
10 dB over the tuner noise's peak density. These are computed shapes, not measured devices, and every capture is
rendered, not received. The release takes a rate only when every response passes there, since the check cannot tell
one receiver's response from another's. Each cell also carries the `-8` masks (a digital class beside each analog
width, and noise alone under each pair), busy neighbours at every native rate, occupied captures for the occupancy
check, and raised-band captures reported for information only. Like the RTL-SDR's, it covers only the calibrated
nine-sub-window reading: a shorter `--scan-skip-silent-ms` reading on a native Airspy is judged at the same 3.2 dB,
uncalibrated, and logs the same warning.

The threshold is 3.2 dB, with the 0.5 dB margin over it held at selection everywhere but in the 2 dB dip's occupied
captures, one unit a rate, where a kept reading from 3.2 up to 3.7 dB is reported rather than failed and that pairing
rests on its cell's fresh validation at 3.2 dB; a kept reading under 3.2 dB there fails the rate.

The calibration ran in two parts on one build host. The first rendered, in each cell (one response at one rate), the
6,298 conditions of the RTL-SDR calibration's kinds: 6,101 active, 71 noise-only judged against the 5% allowed and 126
noise-only reported (on a sloped floor or a broad interferer). The second added 1,694: the `-8` masks (420 active, 32
noise-only judged), the occupied captures (240 active, 540 noise-only reported) and the cross group (462 active, below),
and, reported apart, 256 raised scenes. So each cell validates 7,992 conditions: 7,223 active, 103 noise-only judged and
666 reported. Selection ran 2,000 trials per condition in the nominal cells and 300 in the others, validation 3,000 and
600 with fresh seeds. The first part's selection ran without the guard and the occupancy check: the 8.7 dB guard is
applied to its readings, and since the check only removes readings, its lowest readings stand as lower bounds of what
the check keeps. The second part selected its added conditions and every noise-only condition again with both on, and
every condition of the ADC +10 dB cells, whose strongest scenes are now scaled to stay clear of the clip level. Two runs
first repeated the first part's M17 and NFM 12 kHz (25 kHz channel's tone) rows of the nominal 2.5 MS/s cell with its
settings: all 206 and 202 records came out identical, CSV line and reading for reading, so the first part's selection
carries into the second. The figures were measured before the detector's FFT library changed; the rebuilt detector moves
no verdict, and no reading by more than 0.002 dB.

With the guard at 8.7 dB, `A` is the lowest kept active reading over both parts' selection, and `N95` the highest
per-condition 95th percentile of the second part's noise-only selection, a voided trial counting as busy. A threshold
`T` in `(N95, A − 0.5 dB]` misses no active selection trial with 0.5 dB to spare and leaves at most 5% of noise-only
channels busy.

| Response | Rate | Selection trials | A | at | N95 | at | Interval |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Nominal | 2.5 MS/s | 2,000 | 5.64 dB | NFM 20 kHz, 25 kHz channel's tone, +15 dB, 25 kHz both sides | 2.21 dB | noise, AM 5 kHz | (2.21, 5.14] dB |
| Nominal | 3 MS/s | 2,000 | 5.83 dB | M17 with `-8` NFM 15 kHz | 2.41 dB | noise, 6.25 kHz and AM 5 kHz | (2.41, 5.33] dB |
| Nominal | 6 MS/s | 2,000 | 5.85 dB | M17, +12.5 dB, 25 kHz both sides | 2.37 dB | noise, 6.25 kHz and AM 5 kHz | (2.37, 5.35] dB |
| Nominal | 10 MS/s | 2,000 | 5.71 dB | NFM 20 kHz, 25 kHz channel's tone, +12.5 dB, 25 kHz below | 2.22 dB | noise, 6.25 kHz and AM 5 kHz | (2.22, 5.21] dB |
| Steeper | 2.5 MS/s | 300 | 5.78 dB | NFM 20 kHz, 25 kHz channel's tone, +7.5 dB, 25 kHz both sides | 2.19 dB | noise, 6.25 kHz and AM 5 kHz | (2.19, 5.28] dB |
| Steeper | 3 MS/s | 300 | 5.93 dB | M17, +5 dB, 25 kHz both sides | 2.47 dB | noise, 6.25 kHz and AM 5 kHz | (2.47, 5.43] dB |
| Steeper | 6 MS/s | 300 | 5.94 dB | M17, +15 dB, 12.5 kHz below | 2.50 dB | noise, AM 5 kHz | (2.50, 5.44] dB |
| Steeper | 10 MS/s | 300 | 5.78 dB | NFM 20 kHz, 25 kHz channel's tone, +30 dB, 25 kHz below | 2.28 dB | noise, 6.25 kHz and AM 5 kHz | (2.28, 5.28] dB |
| Mirrored | 2.5 MS/s | 300 | 5.76 dB | NFM 20 kHz, 25 kHz channel's tone, +7.5 dB, 25 kHz both sides | 2.18 dB | noise, 6.25 kHz and AM 5 kHz | (2.18, 5.26] dB |
| Mirrored | 3 MS/s | 300 | 5.91 dB | M17, +5 dB, 25 kHz both sides | 2.47 dB | noise, 6.25 kHz and AM 5 kHz | (2.47, 5.41] dB |
| Mirrored | 6 MS/s | 300 | 5.94 dB | M17, +15 dB, 12.5 kHz below | 2.50 dB | noise, AM 5 kHz | (2.50, 5.44] dB |
| Mirrored | 10 MS/s | 300 | 5.78 dB | NFM 20 kHz, 25 kHz channel's tone, +30 dB, 25 kHz below | 2.28 dB | noise, 6.25 kHz and AM 5 kHz | (2.28, 5.28] dB |
| Flat | 2.5 MS/s | 300 | 5.74 dB | NFM 20 kHz, 25 kHz channel's tone, +22.5 dB, 25 kHz below | 2.29 dB | noise, 6.25 kHz and AM 6 kHz | (2.29, 5.24] dB |
| Flat | 3 MS/s | 300 | 5.86 dB | M17 with `-8` NFM 25 kHz, −1 kHz | 2.34 dB | noise, 12.5 kHz, 6.25 kHz and AM 5 kHz | (2.34, 5.36] dB |
| Flat | 6 MS/s | 300 | 5.82 dB | M17, +27.5 dB, 25 kHz below | 2.39 dB | noise, 6.25 kHz and AM 5 kHz | (2.39, 5.32] dB |
| Flat | 10 MS/s | 300 | 5.77 dB | NFM 20 kHz, 25 kHz channel's tone, +12.5 dB, 25 kHz both sides | 2.39 dB | noise, 6.25 kHz and AM 5 kHz | (2.39, 5.27] dB |
| 2 dB dip | 2.5 MS/s | 300 | 3.82 dB | NFM 20 kHz, 25 kHz channel's tone, +7.5 dB, 25 kHz both sides | 2.04 dB | noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz | (2.04, 3.32] dB |
| 2 dB dip | 3 MS/s | 300 | 3.97 dB | M17, +5 dB, 25 kHz both sides | 2.12 dB | noise, 12.5 kHz, 6.25 kHz and NFM 20 kHz | (2.12, 3.47] dB |
| 2 dB dip | 6 MS/s | 300 | 3.95 dB | M17, +12.5 dB, 25 kHz both sides | 2.09 dB | noise, 12.5 kHz, 6.25 kHz and NFM 20 kHz | (2.09, 3.45] dB |
| 2 dB dip | 10 MS/s | 300 | 3.79 dB | NFM 20 kHz, 25 kHz channel's tone, +30 dB, 25 kHz below | 2.02 dB | noise, 6.25 kHz and AM 20 kHz | (2.02, 3.29] dB |
| ADC −10 dB | 2.5 MS/s | 300 | 5.76 dB | NFM 20 kHz, 25 kHz channel's tone, +7.5 dB, 25 kHz both sides | 2.18 dB | noise, 6.25 kHz and AM 5 kHz | (2.18, 5.26] dB |
| ADC −10 dB | 3 MS/s | 300 | 5.91 dB | M17, +5 dB, 25 kHz both sides | 2.47 dB | noise, 6.25 kHz and AM 5 kHz | (2.47, 5.41] dB |
| ADC −10 dB | 6 MS/s | 300 | 5.94 dB | M17, +15 dB, 12.5 kHz below | 2.50 dB | noise, AM 5 kHz | (2.50, 5.44] dB |
| ADC −10 dB | 10 MS/s | 300 | 5.78 dB | NFM 20 kHz, 25 kHz channel's tone, +30 dB, 25 kHz below | 2.28 dB | noise, 6.25 kHz and AM 5 kHz | (2.28, 5.28] dB |
| ADC 0 dB | 2.5 MS/s | 300 | 5.76 dB | NFM 20 kHz, 25 kHz channel's tone, +7.5 dB, 25 kHz both sides | 2.18 dB | noise, 6.25 kHz and AM 5 kHz | (2.18, 5.26] dB |
| ADC 0 dB | 3 MS/s | 300 | 5.91 dB | M17, +5 dB, 25 kHz both sides | 2.47 dB | noise, 6.25 kHz and AM 5 kHz | (2.47, 5.41] dB |
| ADC 0 dB | 6 MS/s | 300 | 5.94 dB | M17, +15 dB, 12.5 kHz below | 2.50 dB | noise, AM 5 kHz | (2.50, 5.44] dB |
| ADC 0 dB | 10 MS/s | 300 | 5.78 dB | NFM 20 kHz, 25 kHz channel's tone, +30 dB, 25 kHz below | 2.28 dB | noise, 6.25 kHz and AM 5 kHz | (2.28, 5.28] dB |
| ADC +10 dB | 2.5 MS/s | 300 | 5.52 dB | M17, floor sloping −0.3 dB/kHz | 2.18 dB | noise, 6.25 kHz and AM 5 kHz | (2.18, 5.02] dB |
| ADC +10 dB | 3 MS/s | 300 | 5.63 dB | M17, floor sloping +0.3 dB/kHz | 2.47 dB | noise, 6.25 kHz and AM 5 kHz | (2.47, 5.13] dB |
| ADC +10 dB | 6 MS/s | 300 | 5.60 dB | M17, floor sloping +0.3 dB/kHz | 2.50 dB | noise, AM 5 kHz | (2.50, 5.10] dB |
| ADC +10 dB | 10 MS/s | 300 | 5.56 dB | M17, floor sloping +0.3 dB/kHz | 2.28 dB | noise, 6.25 kHz and AM 5 kHz | (2.28, 5.06] dB |

Every cell's interval holds 3.2 dB. The 2 dB dip's are the narrowest, down to (2.02, 3.29] dB at 10 MS/s; every other
cell's A is 5.52 dB or more. In the ADC +10 dB cells A comes from the first part's sloped floors, which the occupancy
check now voids in every reading (below); the second part's selection of those cells reads 5.76 dB or more.

The dip's occupied captures are judged apart (above). Of their 72,000 readings a rate the check kept 16,074 to 20,958,
and 161 to 168 of the 240 conditions kept none. No kept reading fell from 3.2 to 3.7 dB, so the 0.5 dB margin held there
too:

| Rate | Lowest kept | at | Readings kept | Conditions with none kept | Kept from 3.2 to 3.7 dB |
| --- | --- | --- | --- | --- | --- |
| 2.5 MS/s | 3.89 dB | M17, 20% occupied +1.5 dB, one side | 16,340 of 72,000 | 168 of 240 | 0 |
| 3 MS/s | 4.12 dB | M17, 70% occupied +1.5 dB, one side | 16,074 of 72,000 | 166 of 240 | 0 |
| 6 MS/s | 4.07 dB | M17, 50% occupied +1.5 dB, one side | 20,168 of 72,000 | 161 of 240 | 0 |
| 10 MS/s | 3.89 dB | M17, 70% occupied +1.5 dB, one side | 20,958 of 72,000 | 168 of 240 | 0 |

Validation at 3.2 dB and the 8.7 dB guard, with the occupancy check and fresh seeds: no quiet verdict in any active
condition of any cell, over 208,022,400 attempted readings (175,152,813 kept). With no miss in n readings of a
condition, the one-sided 95% bound on its miss rate is about 3/n per attempted reading: 1.0e-3 in the nominal cells and
5.0e-3 in the others. A bound on the readings kept is weaker: 822 to 1,087 of a cell's 7,223 active conditions kept none
(every sloped floor and, depending on the cell, broad interferers, occupied captures and neighbour scenes), and some
kept a single one; a condition with no kept reading is never skipped. Gated noise-only conditions read busy in 287 of
2,966,400 trials (the 2 dB dip cells' 6.25 kHz noise-only rows re-measured with the dip at its corrected width, three
6.25 kHz channel widths), at most 3 of 600 in one condition (0.50%), against the 5% allowed; the highest noise-only
reading was 4.14 dB. Identically named conditions draw the same seeds in every cell, and where a response leaves
everything a reading takes in flat, the readings agree: the ADC −10, 0 and +10 dB cells repeat the mirrored cell's kept
count and lowest reading (within 0.00001 dB) in 6,619 to 6,966 of its 7,223 active conditions. The cells are not
independent samples, and their trials do not add up to a smaller bound.

| Response | Rate | Trials | Lowest kept | at | Noise-only busy, worst condition | Bound per condition |
| --- | --- | --- | --- | --- | --- | --- |
| Nominal | 2.5 MS/s | 3,000 | 5.67 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz both sides | 5 of 3,000 (noise, 12.5 kHz, 6.25 kHz and AM 5 kHz) | 1.0e-3 |
| Nominal | 3 MS/s | 3,000 | 5.83 dB | M17, +5 dB, 25 kHz both sides | 6 of 3,000 (noise, 12.5 kHz, 6.25 kHz and AM 5 kHz) | 1.0e-3 |
| Nominal | 6 MS/s | 3,000 | 5.79 dB | M17 with `-8` AM 15 kHz | 6 of 3,000 (noise, 12.5 kHz, 6.25 kHz and AM 5 kHz) | 1.0e-3 |
| Nominal | 10 MS/s | 3,000 | 5.71 dB | M17, 33% occupied +1.5 dB, both sides | 3 of 3,000 (noise, AM 5 kHz) | 1.0e-3 |
| Steeper | 2.5 MS/s | 600 | 5.80 dB | NFM 20 kHz, 25 kHz channel's tone, +40 dB, 25 kHz below | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| Steeper | 3 MS/s | 600 | 5.83 dB | M17, 70% occupied +1.5 dB, both sides | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| Steeper | 6 MS/s | 600 | 5.83 dB | M17, +27.5 dB, 25 kHz above | 2 of 600 (noise, 12.5 kHz and AM 5 kHz) | 5.0e-3 |
| Steeper | 10 MS/s | 600 | 5.81 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz both sides | 2 of 600 (noise, AM 6 kHz) | 5.0e-3 |
| Mirrored | 2.5 MS/s | 600 | 5.77 dB | NFM 20 kHz, 25 kHz channel's tone, +40 dB, 25 kHz below | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| Mirrored | 3 MS/s | 600 | 5.83 dB | M17, 70% occupied +1.5 dB, both sides | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| Mirrored | 6 MS/s | 600 | 5.83 dB | M17, +27.5 dB, 25 kHz above | 2 of 600 (noise, 12.5 kHz and AM 5 kHz) | 5.0e-3 |
| Mirrored | 10 MS/s | 600 | 5.81 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz both sides | 2 of 600 (noise, AM 6 kHz) | 5.0e-3 |
| Flat | 2.5 MS/s | 600 | 5.76 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz below | 1 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| Flat | 3 MS/s | 600 | 5.82 dB | M17, 70% occupied +1.5 dB, one side | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| Flat | 6 MS/s | 600 | 5.87 dB | M17, 20% occupied +1.5 dB, one side | 3 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| Flat | 10 MS/s | 600 | 5.81 dB | M17, 20% occupied +1.5 dB, one side | 2 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 16 kHz) | 5.0e-3 |
| 2 dB dip | 2.5 MS/s | 600 | 3.81 dB | NFM 20 kHz, 25 kHz channel's tone, +22.5 dB, 25 kHz both sides | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| 2 dB dip | 3 MS/s | 600 | 3.88 dB | M17, 70% occupied +1.5 dB, both sides | 1 of 600 (noise, 12.5 kHz and 6.25 kHz) | 5.0e-3 |
| 2 dB dip | 6 MS/s | 600 | 3.87 dB | M17, +27.5 dB, 25 kHz above | 1 of 600 (noise, 6.25 kHz and NFM 20 kHz) | 5.0e-3 |
| 2 dB dip | 10 MS/s | 600 | 3.82 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz both sides | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and AM 15 kHz) | 5.0e-3 |
| ADC −10 dB | 2.5 MS/s | 600 | 5.77 dB | NFM 20 kHz, 25 kHz channel's tone, +40 dB, 25 kHz below | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| ADC −10 dB | 3 MS/s | 600 | 5.83 dB | M17, 70% occupied +1.5 dB, both sides | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| ADC −10 dB | 6 MS/s | 600 | 5.83 dB | M17, +27.5 dB, 25 kHz above | 2 of 600 (noise, 12.5 kHz and AM 5 kHz) | 5.0e-3 |
| ADC −10 dB | 10 MS/s | 600 | 5.81 dB | NFM 20 kHz, 25 kHz channel's tone, +17.5 dB, 25 kHz both sides | 2 of 600 (noise, AM 6 kHz) | 5.0e-3 |
| ADC 0 dB | 2.5 MS/s | 600 | 5.77 dB | NFM 20 kHz, 25 kHz channel's tone, +40 dB, 25 kHz below | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| ADC 0 dB | 3 MS/s | 600 | 5.83 dB | M17, 70% occupied +1.5 dB, both sides | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| ADC 0 dB | 6 MS/s | 600 | 5.83 dB | M17, +27.5 dB, 25 kHz above | 2 of 600 (noise, 12.5 kHz and AM 5 kHz) | 5.0e-3 |
| ADC 0 dB | 10 MS/s | 600 | 5.72 dB | NFM 20 kHz, 25 kHz channel's tone, 50% occupied +1.5 dB, one side | 2 of 600 (noise, AM 6 kHz) | 5.0e-3 |
| ADC +10 dB | 2.5 MS/s | 600 | 5.77 dB | NFM 20 kHz, 25 kHz channel's tone, 33% occupied +3 dB, one side | 1 of 600 (noise, 12.5 kHz, 6.25 kHz and NFM 15 kHz) | 5.0e-3 |
| ADC +10 dB | 3 MS/s | 600 | 5.88 dB | M17, 70% occupied +3 dB, both sides | 2 of 600 (noise, AM 5 kHz) | 5.0e-3 |
| ADC +10 dB | 6 MS/s | 600 | 5.83 dB | M17, +27.5 dB, 25 kHz above | 2 of 600 (noise, 12.5 kHz and AM 5 kHz) | 5.0e-3 |
| ADC +10 dB | 10 MS/s | 600 | 5.80 dB | NFM 20 kHz, 25 kHz channel's tone, 70% occupied +3 dB, one side | 2 of 600 (noise, AM 6 kHz) | 5.0e-3 |

In validation the occupancy check voided this share of the occupied captures' active readings (of their noise-only
readings in brackets):

| Response | 2.5 MS/s | 3 MS/s | 6 MS/s | 10 MS/s |
| --- | --- | --- | --- | --- |
| Nominal | 75% (77%) | 76% (75%) | 71% (71%) | 71% (70%) |
| Steeper | 76% (78%) | 76% (76%) | 71% (71%) | 71% (70%) |
| Mirrored | 75% (77%) | 76% (75%) | 71% (71%) | 71% (70%) |
| Flat | 75% (77%) | 76% (75%) | 71% (71%) | 71% (70%) |
| 2 dB dip | 77% (80%) | 78% (78%) | 72% (72%) | 71% (71%) |
| ADC −10 dB | 72% (72%) | 71% (71%) | 67% (66%) | 70% (69%) |
| ADC 0 dB | 48% (52%) | 49% (49%) | 47% (47%) | 45% (46%) |
| ADC +10 dB | 30% (31%) | 28% (29%) | 27% (29%) | 30% (31%) |

It voided every reading of the sloped floors in every cell, signal and noise alike, and of the broad interferer at 2.5
and 3 MS/s. At 6 and 10 MS/s it voided at most 0.14% of the broad interferer's readings, while the guard voided 140 of
its 180 conditions entirely (90 at ADC 0 dB, 21 at ADC +10 dB). Of the neighbour scenes it voided 0.2 to 1.1% at 2.5 and
3 MS/s and none at 6 and 10 MS/s, of the cross group at most 0.06%, of the analog and AM offset-carrier rows at most two
readings a cell, and none of the plain digital rows, the masks or the noise-only conditions on a flat floor. A void
withholds a skip and never adds one. With more ADC noise a raise stands out less, so the check voids less of the
occupied captures (27 to 30% at ADC +10 dB), and none of the readings it keeps there reads quiet.

Under the `-8` masks each digital mode was judged in its class beside every analog width and each analog row beside a
digital class; the cross group judged each digital mode beside AM 5 kHz and NFM 25 kHz with neighbours 12.5 and 25 kHz
away at +10, +30 and +50 dB, at the digital offsets and with a DMR mobile's droop (its neighbours at 1.536 Msps on the
RTL-SDR path). Lowest kept reading per path, the RTL-SDR path at all 16 rates judged at 5.0 dB, a native Airspy at
3.2 dB:

| Path | Masks, lowest kept: selection | at | validation | Cross group, lowest kept: selection | at | validation |
| --- | --- | --- | --- | --- | --- | --- |
| RTL-SDR, 16 rates | 5.77 dB | M17 with `-8` NFM 12.5 kHz, 1.6 Msps | 5.77 dB | 5.81 dB | M17 with `-8` NFM 25 kHz, +1 kHz, 1.6 Msps | 5.79 dB |
| 2.5 MS/s, 2 dB dip | 4.05 dB | M17 with `-8` NFM 20 kHz | 4.02 dB | 3.92 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz below | 3.95 dB |
| 2.5 MS/s, other responses | 5.83 dB | M17 with `-8` NFM 25 kHz | 5.94 dB | 5.86 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz both sides | 5.85 dB |
| 3 MS/s, 2 dB dip | 4.00 dB | M17 with `-8` NFM 15 kHz | 4.02 dB | 4.03 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz both sides | 3.93 dB |
| 3 MS/s, other responses | 5.83 dB | M17 with `-8` NFM 15 kHz | 5.91 dB | 5.85 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz below | 5.91 dB |
| 6 MS/s, 2 dB dip | 4.16 dB | M17 with `-8` NFM 12.5 kHz | 4.09 dB | 4.01 dB | M17 with `-8` NFM 25 kHz, +30 dB, 25 kHz below | 3.99 dB |
| 6 MS/s, other responses | 5.89 dB | M17 with `-8` NFM 16 kHz | 5.79 dB | 5.92 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz below | 5.90 dB |
| 10 MS/s, 2 dB dip | 4.02 dB | M17 with `-8` NFM 12.5 kHz | 4.04 dB | 3.90 dB | M17 with `-8` NFM 25 kHz, +10 dB, 25 kHz both sides | 3.87 dB |
| 10 MS/s, other responses | 5.90 dB | M17 with `-8` NFM 20 kHz | 5.81 dB | 5.86 dB | M17 with `-8` NFM 25 kHz, +50 dB, 25 kHz below | 5.82 dB |

None read quiet in validation on either path: 3,000 trials a condition on the RTL-SDR path and in the native nominal
cells (a bound of about 1.0e-3 per condition), 600 in the other native cells (5.0e-3). Noise alone under a mask read an
N95 of 2.39 dB on the RTL-SDR path and at most 2.47 dB natively, and no RTL-SDR trial of it read busy. The guard voids
14.6 to 15.0% of the cross group's native readings and 67 of its 462 conditions entirely (3.4% of its readings on the
RTL-SDR path), all of them in its scenes with neighbours.

The raised scenes (each occupancy row with 80, 90, 95 or 99% of the span raised by 1.5, 3, 6 or 10 dB, on one side or
both, the raise reaching the sidebands and leaving only the channel clear; 256 conditions a cell and 4,096 on the
RTL-SDR path, 300 trials each) are reported only: nothing bounds them (see Limits). Quiet readings out of those kept on
the RTL-SDR path (16 rates, judged at 5.0 dB), by the share of the reference bins the raise reached (79.4 to 99.1%):

| Raised share reached | +1.5 dB | +3 dB | +6 dB | +10 dB |
| --- | --- | --- | --- | --- |
| Under 85% | 584 / 70,676 | 2 / 22,250 | all void | all void |
| 85–90% | 4,299 / 75,495 | 26,449 / 74,176 | 45,530 / 73,002 | 63,330 / 72,805 |
| 90–95% | 4,967 / 68,970 | 23,131 / 68,782 | 43,407 / 68,748 | 59,114 / 68,714 |
| 95% and over | 11,654 / 85,795 | 38,102 / 85,783 | 61,429 / 85,768 | 76,183 / 85,783 |

On a native Airspy (judged at 3.2 dB, the four rates together; where the ADC noise leaves the raise less contrast, that
contrast in brackets):

| Response | +1.5 dB | +3 dB | +6 dB | +10 dB |
| --- | --- | --- | --- | --- |
| Nominal | 0 / 75,616 | 276 / 62,067 | 35,559 / 57,330 | 50,170 / 57,365 |
| Steeper | 0 / 75,461 | 261 / 61,813 | 35,555 / 57,327 | 50,159 / 57,354 |
| Mirrored | 0 / 75,616 | 276 / 62,067 | 35,559 / 57,330 | 50,170 / 57,365 |
| Flat | 0 / 75,650 | 274 / 62,075 | 35,593 / 57,370 | 50,165 / 57,359 |
| 2 dB dip | 12,969 / 74,877 | 24,446 / 61,555 | 40,575 / 57,198 | 50,037 / 57,229 |
| ADC −10 dB | 0 / 76,191 (+1.38 dB) | 3 / 65,129 (+2.8 dB) | 34,734 / 57,332 (+5.69 dB) | 50,145 / 57,366 (+9.63 dB) |
| ADC 0 dB | 0 / 76,797 (+0.81 dB) | 0 / 73,821 (+1.75 dB) | 20,061 / 57,477 (+3.96 dB) | 36,067 / 57,371 (+7.4 dB) |
| ADC +10 dB | 0 / 76,800 (+0.16 dB) | 0 / 76,800 (+0.38 dB) | 0 / 76,753 (+1.04 dB) | 0 / 66,624 (+2.6 dB) |

Natively a raise of 1.5 dB read quiet only with the dip. Under the nominal, steeper, mirrored, flat and ADC −10 dB
responses quiet readings start at 3 dB, at ADC 0 dB at 6 dB, and at ADC +10 dB, where the ADC noise leaves a 10 dB raise
2.6 dB of contrast, none read quiet.

### Limits

- The conditions are steady signals, with the deterministic power droop inside a DMR burst; propagation fading was
  not simulated, so a signal that fades through a whole reading can read silent.
- A channel whose capture is raised over much of the reference span (about three quarters or more, though less can
  do it: 70% on a native Airspy with a dip at the channel) and over its own sidebands, with the channel itself clear
  (for example, dense weak transmitters on every channel round it but this one), reads lower by about the raise, and
  the occupancy check does not see it; a raise of 1.5 dB is enough. On the RTL-SDR path, on SoapySDR
  devices and on a native Airspy alike, a weak signal on that channel can then read quiet and be skipped. The
  calibration measures this case only for information (its raised scenes); nothing bounds it.
- A channel whose sideband floor stands more than 8.7 dB over the capture's noise is never skipped, whatever it
  carries: one between transmitters that crowd its sidebands, or on a floor that stands that far over the rest of the
  capture (a strong broad interferer, a sloped floor). That is a speed cost only.
- The ratio leans on the reference standing for the receiver's own noise at the channel, which assumes that noise is
  roughly flat across the capture inside 0.45 of the rate. Two real RTL-SDR noise captures (1.152 Msps at 38.6 dB gain
  and 1.536 Msps at 29.7 dB gain) varied by at most about ±1.6 dB out to 0.45 of the rate, their lower quartile moved
  by at most 0.3 dB, and the floor at the channel's place stood 0.7 dB over the reference, which reads a channel
  busier, not quieter. No real 2.4 Msps or Airspy noise capture was available, so those rates were validated on
  rendered noise only. A front end whose floor at the channel sits lower than across the rest of the band reads the
  channel that much quieter; the threshold leaves 0.54 dB between it and the weakest reading validated (5.54 dB, an
  occupied capture in the follow-up's validation; 0.67 dB to the weakest on clean noise). One whose floor
  varies by more than about 8.7 dB across the span voids requests on its high parts.
- Neighbour scenes were rendered at 1.536 Msps only (the driver renders its neighbour, slope and broad-interferer
  scenes at that rate) and with a C4FM neighbour only, on the RTL path; the native Airspy's cells carry neighbours at
  each of its four rates.
- A native Airspy's figures rest on modelled responses, not measured devices: a front end whose passband dips at the
  channel by more than the modelled 2 dB, or whose ADC noise share lies outside the modelled range, is not covered.
- With the `-8` monitor on, a digital class is judged beside the monitor's analog width. The masks were rendered on a
  plain noise floor at every width, with busy neighbours only beside AM 5 kHz and NFM 25 kHz, and with no sloped
  floor, broad interferer or occupied capture under a mask.
- The calibration covers the nine-window reading only.
- The DMR bound covers an ongoing burst train; a transmission starting late in the measurement, isolated single
  bursts and short data bursts are not covered.
