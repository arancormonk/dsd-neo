<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# DSD-neo on Android

An arm64-v8a app: a Qt Quick UI (shared with the future desktop GUI, `src/ui/qt/`),
a foreground service that owns the decoder, and a small JNI surface between them.
The engine is linked into the app process as native code, so JNI carries only
lifecycle, platform glue, and one read-only status record (the scanner readout the
service renders into its notification).

Supported inputs: a directly attached RTL-SDR or native Airspy R2/Mini over USB-OTG,
`rtl_tcp`, UDP PCM, TCP PCM, and local files. See [native Airspy setup](../docs/airspy.md).
A receiver's IF audio input (`-i ifaudio`) is desktop only: the AAudio backend cannot open a sound card input by name,
so a system whose Advanced arguments name one, or a file system whose path is an `ifaudio:` or `iqtcp:`/`iqudp:`
spec, does not start, and says why.

An Airspy decodes every mode an RTL-SDR does, TETRA included, at the same DSP
bandwidths. With its sample rate on auto, the app picks the Airspy's lowest rate
(2.5 MS/s on an R2, 3 MS/s on a Mini), and the decoder resamples it to the DSP
bandwidth exactly. The add-system wizard shows the bandwidth for an Airspy too;
gain and PPM stay hidden, since the Airspy has receiver controls of its own.

## Gain, PPM and bandwidth

**Automatic gain at every start:** open Settings, then **Radio defaults**, and
under **Tuner gain** choose **Automatic**. The receiver then sets its own gain
for every saved system and scan list whose gain is left on **App default**, and
every scan list entry left on **Inherit**. A system or list with a gain of its
own keeps it. Choose **Set** to type a fixed gain from 1 to 49 dB instead. Tuner
gain is for RTL-SDR and RTL-TCP sources; an Airspy has its own gain controls.

**PPM correction** takes a whole number from -200 to 200. A value outside that
shows an error and is not saved.

**Bandwidth** is a list of the widths every radio can run: 4, 6, 8, 12, 16, 24,
48 and 72 kHz. It is the slice of spectrum the decoder processes, not a
channel's width: an FM channel's width is set in the Radio sheet, under **NFM
channel width**. TETRA needs 72 kHz, which **App default** gives a TETRA system. A
bandwidth saved by an older version, in Settings, a system or a scan list, may
be a width that is not on the list, such as 25 kHz. It stays as it was and shows
as its own entry, with a note of what it really runs at: 48 kHz on an RTL-SDR,
and the nearest width on the list on an Airspy (48 kHz for anything above 72).
Pick a width from the list to change it.

**Going back to the app's settings:** a saved system and a scan list can each
set their own gain, PPM, bandwidth and bias tee. Choose **App default** to drop
one and use the setting from Settings again. A saved system's PPM is a plain
field: leave it empty for the same. A scan list entry's gain has **Inherit**:
the entry then uses its saved system's gain, else the list's. A system's or
list's own PPM and bias tee apply only while Settings → **Receiver** is **As
saved** (see [App receiver](#app-receiver)).

## App receiver

Settings → **Receiver** (the **Receiver · next start** panel, between Listening
and Decoding) chooses one receiver for every radio start, for when you move
between an RTL-SDR, an Airspy and an rtl_tcp server and do not want to edit each
saved system, scan list, Explore and Signal search. Tap the row to open the
Receiver sheet and pick one:

- **As saved**, the default: "Each system, scan list and Explore use the
  receiver saved with it." This is how the app worked before, and what an
  upgrade or a backup from an older version gives.
- **RTL-SDR**, with "Serial (empty selects any available dongle)". Empty takes
  any RTL-SDR, one the app already has USB permission for first.
- **Airspy**, with the Airspy's own settings: serial ("Serial (empty selects any
  available Airspy)", empty or 16 hexadecimal digits), sample rate, gain mode
  and gains, the AGCs and the bias tee.
- **RTL-TCP**, with the server's **Host** and **Port**.

The row's subtitle names the choice: "As saved",
"RTL-SDR · any available dongle", "RTL-SDR · 00000102",
"Airspy · any available", "Airspy · 0123456789ABCDEF" or
"RTL-TCP · 192.168.1.5:1234". **Save** is offered only for a complete, valid
choice; **Cancel** or Back asks before dropping a change. Nothing is stored
while the sheet is open, and auto-start starts nothing while it is: a dongle
plugged in meanwhile is not started on and its attach is used up, so start the
session yourself after **Save**, or unplug the dongle and plug it in again. Each
kind's fields are kept when you pick another kind, so switching back to the
Airspy brings its settings back.

**Switching on Listen.** The **Receiver · next start** row near the top of
Listen (under a status card such as a restore result, when one shows), on every
tab, shows the same choice and switches it in two taps: tap the row, then pick
**As saved**, **RTL-SDR**, **RTL-TCP** or **Airspy** (the current choice is
checked). The pick is stored at once with that kind's details as Settings →
Receiver last kept them: the dongle serial (or any dongle), the rtl_tcp host and
port, the Airspy's settings, and the shared bias tee unchanged. A kind that is
not set up yet (RTL-TCP with no host reads "RTL-TCP · set up a server") opens
the Receiver sheet on that kind instead. While the stored choice is damaged
nothing is checked, and any pick opens the sheet to repair it. The details are still edited in Settings → Receiver. If the choice
cannot be stored, the old one stays and the sheet's message says why. Like a
change in Settings it applies at the next start, and auto-start starts nothing
while the choice is open.

**What it replaces.** While a receiver is set, every start whose own receiver is
a radio (an RTL-SDR, an Airspy or an rtl_tcp server) runs on it: a saved system
from its card, a pin or the site chooser, Retry, a start that waited for USB
permission, GPS roaming and auto-start; scan lists and the lists that scan with
them; Explore, Explore here and Signal search. Systems on UDP audio, TCP audio
or a file keep their own input. From each system and scan list the receiver
takes the source, serial, host, port, PPM, bias tee and Airspy settings. Kept
with each system: its RTL gain (the entry, system, list and app order is
unchanged), its bandwidth, and everything else about it. On an Airspy the gain
comes from the Receiver's Airspy settings. TETRA and AM bandwidth checks judge
the receiver the start runs on. Nothing saved is rewritten: set Receiver back to
**As saved** and every system, list, Explore and Signal search starts on its own
receiver again.

**PPM, bias tee and default gain** for RTL-SDR and RTL-TCP are the shared Radio
defaults in Settings (**Tuner gain**, and **PPM correction** and **Bias tee**,
both marked "For RTL-SDR and RTL-TCP"), not values kept for one dongle or
server. The sheet shows that same bias tee switch for both RTL kinds,
"Bias tee (antenna power)", and notes "PPM and default gain come from Radio
defaults". A system saved with its bias tee off does not keep it off on the app
receiver: the receiver owns its antenna power. The wizard's bias tee note says
so: "Off wins over the app-wide setting while Receiver is As saved." An Airspy's
bias tee is the Receiver's own Airspy setting. With the bias tee off, an rtl_tcp
server gets no command to turn its tee off, as on any rtl_tcp start, so a tee
something else turned on stays on.

**When it applies.** At the next start. A running session keeps the receiver it
started on, also through a squelch save, an edit of the system it runs, and
Android recreating the screen; **Save as system** from the spectrum saves that
receiver, its serial included. Retry starts on the receiver set when you tap it.
Changing Receiver while a start waits for USB permission drops that start (a GPS
roam switch waiting on it ends with no notice), and a permission granted
afterwards starts nothing.

**Advanced arguments.** On a start the app receiver runs, its options come last,
after the decode mode, the system's or list's Advanced arguments and Settings'
Extra decoder arguments. So none of those can choose another input, serial or
bias tee, not even through a `--config` file; options such as `-c` and
`--rtl-udp-control` still work. A start is refused when one of those fields
picks an input the receiver cannot replace (`-r`, `--iq-replay`, `-fU`, `-fB`,
`-fP`), or holds `--`, a word that is no option, or an option without its value,
since any of those could hide the receiver's options. The message names the
field, for example "This system's Advanced arguments choose another input (-r,
--iq-replay, -fU, -fB or -fP), which can't run on the app receiver. Remove it,
or set Receiver to As saved in Settings."

**Checks before the USB prompt.** A start is checked before any USB permission
is asked for: the receiver's fields, the options above, and the frequency rules
of the receiver it runs on. An Airspy tunes 24 to 1700 MHz, so a system, scan
target or enabled Signal search range outside that is refused, naming it. These
checks run before the prompt for As saved starts too. A refused start asks for
no permission.

They judge the receiver the app sets up: the saved one, or the app receiver.
When an As saved system's Advanced arguments choose the input themselves (an
`-i` or `--iq-replay`), the decoder judges that input when it starts, as it did
before the app receiver: an Advanced `-i airspy:145M` on a system saved at
10 MHz starts. The first USB prompt still asks for the saved receiver; when
the start then takes its dongle, the service follows the final arguments, so an
Advanced `-i rtl:serial=B` switches to B or asks for B's permission (see the
USB broker, below). Before the prompt, the app also builds the start's decoder
arguments and checks them as the decoder will: an option where a value belongs,
an option the decoder does not know or a stray word in the Extra decoder
arguments (the system's or Settings'), decode options that would end the
options, or a `--profile` with no `--config` to read it from, are refused on the
failure card, which names the field and the decoder's reason, and no USB device
is asked for or opened. A switch from a
running session (the site chooser, Signal search, Listen with its settings, a
GPS roam) is checked the same way before the session stops. For a
scan, only quick checks run before the prompt; a target ID shared by two lists
is still found after USB access, when the lists are prepared.

**Fixing a failed start.** On a start the app receiver ran, **Edit** on the
failure card goes to the fix: the Receiver sheet for the receiver's own problems
(a serial, host or port, a receiver not found, opened or reached), Settings'
Extra decoder arguments for a problem there, and the system's or scan list's
editor for its own (frequency, bandwidth, keys, files, its Advanced arguments).
As saved, Edit opens the system or list as before, except for a problem in
Settings' Extra decoder arguments, which Edit opens there on every start (the
button then reads **Edit arguments**). Whatever the receiver, Edit
on a site refused as avoided opens its site list, where the avoid can be
cleared. A stored choice that cannot be read (from a damaged backup, say) shows
"Damaged settings · choose again"; radio starts are refused until you choose a
receiver, or As saved, and save it.

**Editors.** The add-system wizard and the scan-list editor show, under the
radio chips, "Starts on the app receiver (Airspy · any available) while it is
set in Settings." The fields below are what the system or list runs on As saved,
and are checked as saved data. A new system or list starts out on the app
receiver's settings, so saving it as it opens stores what it runs on today;
editing one keeps its own receiver, and so do onboarding's network path and a
Signal search detection's **Save as system**. The RTL gain shows when either the
saved receiver or the app receiver is an RTL-SDR or rtl_tcp server, and the
bandwidth notes describe the receiver the next start runs on.

**Explore and Signal search.** While a receiver is set, Explore setup and Signal
search show "Starts on the app receiver: Airspy · any available" in place of the
radio choice and host and port. They no longer follow the kind of receiver
plugged in (see [Signal search](../docs/signal-search.md)), and a start
remembers only Explore's frequency: the radio each one remembers stays for As
saved. Home's Explore card and its pin start at once when a frequency is
remembered, else they open Explore setup.

**Cards and identity.** Cards, pins, site groups and GPS roaming go by what is
saved with each system, and setting Receiver changes none of them. The sites of
one RadioReference system are one card whatever receiver each is saved on; a
card whose sites use more than one receiver names the receiver of the site it
shows and says "Sites use N receivers". Systems saved outside RadioReference
under one name on two receivers stay two cards, each naming its receiver. While
a receiver is set, a receiver line reads "Saved on USB 00000102", and a card's
line drops its "RTL-TCP" marker, since every radio card starts on the app
receiver. GPS roaming switches only between sites saved on the receiver of the
site you started, with or without an app receiver. A pinned site saved on a
radio starts that site on the app receiver; one on network audio or a file
keeps its own input.

**One site's receiver.** To move one saved site to another receiver for good,
use **Receiver** on its row in the site chooser, or **More → Receiver…** on a
card with one site, instead of its editor. The sheet offers RTL-SDR, RTL-TCP and
Airspy for that site only and saves into the site, which stays on its card;
the change applies at the next start. While a receiver is set in Settings, the sheet says that starts use the app
receiver until Receiver is As saved. See [Changing a site's
receiver](../docs/radioreference-import.md#changing-a-sites-receiver).

**Backup.** Receiver is a setting, so a backup carries it (see [Backup and
restore](#backup-and-restore)), as one setting holding the whole choice. A
choice that cannot be read stays "Damaged settings" after a restore, and a
backup from a version without Receiver restores As saved. A backup restored
from another phone can name that phone's dongle serial or rtl_tcp server: check
Settings → Receiver after restoring one.

Limits:

- Saved identity stays as it is, as described under Cards and identity: GPS
  roaming keeps to the sites saved on one receiver, and systems saved outside
  RadioReference on different receivers stay separate cards.
- PPM and bias tee for RTL-SDR and RTL-TCP are one shared setting, not one per
  dongle or server.
- An rtl_tcp server is never told to turn its bias tee off.
- Auto-start with a dongle whose serial the app cannot read yet (no USB
  permission) behaves as before: it can start, prompt for permission and then
  say "Requested RTL-SDR serial not found" (see [Auto-start on USB
  attachment](#auto-start-on-usb-attachment)).
- Listen's pill keeps showing USB access only. Listen's Receiver row switches
  the kind; a kind's details are changed only in Settings.

## Squelch

**The default:** analog FM and AM channels run with the squelch on: **Noise**, at
+10 dB (`noise+10`). An idle channel stays quiet. Noise makes its first decision
40 ms into a transmission, so on FM a transmission opens the squelch within its
first 40 ms. AM channels, NFM at the 8 and 10 kHz widths, and NFM left on its
default width at a Bandwidth of 16 kHz or less on an RTL-SDR, rtl_tcp or Airspy
source, run it as Auto instead, which has other limits (see below). To change
it, open Settings, then **Radio defaults · next start**, and under **Squelch**
choose **Off**, **Auto** or **Noise**, with its margin for Auto and Noise. The
change applies from the next start.

The app hands the setting to the decoder with every session, and when the input
is a radio (an RTL-SDR, rtl_tcp, an Airspy, or one that Extra decoder arguments
choose) the decoder runs it on each analog channel until a squelch is set:

- a saved system or pin set to NFM or AM, unless it has a squelch of its own,
  saved from the Radio sheet while listening, which always wins;
- Explore once you pick NFM or AM in the Radio sheet, at the same moment as the
  switch. Explore starts on Auto decode, a digital decode, with the squelch off;
  picking a digital mode again turns the default off again;
- each NFM and AM entry of a scan list that has no squelch of its own (an AM entry
  runs it as Auto), in lists the app builds and in target CSVs you import alike;
- Signal search's **Explore here** on a detection it heard as NFM or AM. A
  running search uses each range's listening squelch instead.

A squelch you set while listening (the Radio or Squelch sheet, the terminal, the
control API), a saved squelch, or a `--squelch` in Extra decoder arguments is
yours for the rest of the session: picking a mode never changes it, Off included.
While the default is the squelch in force, the Radio sheet marks it **default**
under the squelch reading, on **This channel** of a scan entry that uses it too.

It does not apply to digital decodes (P25, DMR, NXDN, TETRA and the rest, EDACS's
analog calls included), which run with the squelch off as before, or to audio and
file inputs (a switch to one takes it out).

AM has no FM noise to measure, so on AM channels, and on NFM at the 8 and 10 kHz
widths, Noise runs as **Auto** with the same margin, and the reading says so.
Auto has two limits there:

- When the stream starts over (a switch between FM and AM, a retune to the same
  frequency, a PPM change, or a gap in the input), a transmission that goes on
  through it is muted for up to 40 ms, 80 ms at worst, before it plays again
  (Noise on FM mutes it for its first 40 ms), plus the few ms a new channel
  stays muted until its squelch is set.
- Auto first learns the channel's noise. While it is learning, it opens only for
  what sounds like a carrier, so a transmission already on the air plays at once,
  and so does a steady carrier or spur (a dongle's birdie, or a distant carrier a
  few dB over the noise). Auto never learns such a channel's noise and keeps
  playing it, as with the squelch off: lock the channel out, or use a level.

**What changes when you update** from a version without this setting (an older
backup restores to this default too):

- Weak NFM signals, about 7 to 8 dB over the noise on a 12.5 kHz channel or
  weaker, no longer play. Lower the margin, or choose Off, for such a channel.
- Analog call history now fills in: with the squelch off, analog calls are not
  kept. With **Record calls** on (or per-call recording turned on with `-P` in
  Extra decoder arguments), analog calls are recorded too.
- Analog scan entries no longer hold the scan on noise.
- The first 40 ms of a channel's audio after each start or tune stays closed (up
  to 80 ms where Auto runs). A new analog channel also stays muted until the
  squelch for it is set, a few ms after the tune lands.
- AM channels, NFM at the 8 and 10 kHz widths, and NFM left on its default width
  at a Bandwidth of 16 kHz or less on an RTL-SDR, rtl_tcp or Airspy source, run
  it as Auto: Auto learns each new channel's noise in its first moments.
  Meanwhile noise stays quiet, but a transmission already on the air plays, and
  so can a steady carrier or spur (see above).
- Digital decodes are unchanged.

## Saved encryption keys

Saved systems store `encKeyType` (`""`, `basic`, `hex`, `rc4`, or `scrambler`),
`encKeyValue`, and `encForceKey` (0 normal, 1 force privacy, 2 force RC4).
Keys rest **unencrypted** in the app-private systems store, `saved_systems.json`. Android's own backup is off
(`allowBackup=false`), so they leave the phone only inside a backup you export, encrypted under your passphrase (see
[Backup and restore](#backup-and-restore)). On desktop the same file is under Qt's `AppDataLocation`, with
owner-only read/write permissions on POSIX at creation and replacement. Retained keys are
resolved and passed to the host entirely in C++; QML validation/start results contain no key arguments.
QString/QML copies cannot promise erasure. Native command payloads, parsed key
sets, and owned JNI argv allocations are securely erased after use.

Session assembly refuses a direct key together with a key CSV. Direct values
become discrete `-b`/`-H`/`-1`/`-R` arguments; force modes use `-4`/`-0`.
Startup and live commands share validation and overlay semantics: basic changes
K, RC4 changes R/RR, scrambler changes R, and hex changes the Hytera/AES block.
Other keys remain installed. Any valid value, including zero, arms decryption;
encrypted-lockout policy still decides whether a call plays. Direct-key CLI
messages and command toasts never echo key values, including with `--show-keys`.
During a keyed scan row, a live direct-key command updates the saved global key
baseline; the row's own key remains effective until rotation restores globals.
Force mode similarly updates configuration while an explicit row override wins.
The encryption wizard and live entry sheet are supplied by a later UI package.

### Remembered talkgroups

A saved system remembers the talkgroups heard on it, so its Talkgroups screen shows them again in the next session,
even when the system has no talkgroup list. A remembered card's second line reads **Last heard** and how long ago.
**Remember heard talkgroups** in the saved-system editor turns this on or off for that system. It is on by default,
for systems saved before this version too. Turning it off keeps what was remembered; **Clear remembered talkgroups…**
at the foot of the Talkgroups screen removes it, and stays available while the switch is off.

Only a talkgroup the decoder verified from the call itself is remembered: the checked voice header of a P25 Phase 1
or Phase 2 call, of a DMR call (Tier II and III, Capacity Plus, Connect Plus, Hytera XPT) or of an NXDN call, or a
TETRA trunked group call setup followed by its speech. A grant alone, a call joined late without a header the decoder
could check, and traffic the receive filters (NAC, color code, RAN) reject are not remembered, nor are EDACS, dPMR,
D-STAR, YSF, M17, X2-TDMA, ProVoice or TETRA DMO calls, or reserved and all-call ids. The call must come from a live
receiver while the session listens to a saved system: replays, Explore, a frequency you tuned by hand, `-Y` rows,
imported trunk scan targets and frequency entries remember nothing, nor does anything heard once the session's tuning
changed while it ran (another frequency, channel, control channel, input, decode mode or channel map, from the app or
the control API). A dropout on the same frequency, a scan list's own steps and a trunked system's own voice and control
channels do not count. In a scan list, a talkgroup heard on a target
counts for the one saved system that target came from; an id that also belongs to another system or to an imported
target counts for none.

Each saved system keeps up to 2000 talkgroups. When it holds more, the one heard longest ago goes. **Forget this
talkgroup** in a card's edit sheet (two taps) removes one; a later call adds it back. Remembering keeps only the
number, its protocol and when it was first and last heard. Names and listen settings belong to the talkgroup list, so
**Save talkgroup list** (below) keeps them. Deleting a saved system removes its remembered talkgroups, and editing a
system's frequency or mode in place keeps them. The list is written about every 30 seconds while listening, and at
Stop, when the app goes to the background and when it quits; if Android kills the app first, the last few calls can
be missing from it. Remembered talkgroups are kept on this device only and are not part of a backup (see
[Backup and restore](#backup-and-restore)).

### Editing and saving talkgroups

Long-press a talkgroup card to rename it, change Listening/Not tuned, set
priority (0/25/50/100 presets and ±5 steps), or turn **Record** off for call recordings (see
[Record and Listening](#record-and-listening)). **Apply** changes only the fields you
edited; renaming or changing priority preserves custom audio/record/stream policy.
Priority changes also update current calls immediately, preserving their dwell and cooldown ages.
Preempt is available above priority zero: a preempt talkgroup interrupts a lower-priority call when the system
announces it on the channel being received (P25, TETRA, DMR trunking, NXDN; see
[Priority and preemption](../docs/csv-formats.md#priority-and-preemption)). The sheet says so, and says that a Not tuned
row's priority does nothing. The card shows `P<n>` and a lightning badge when preempt is set. Heard-only rows offer
**Add to list**; listed rows require two taps on **Remove**. A digit-pattern row (such as `12xx` or `*`, see
[Digit patterns](../docs/csv-formats.md#digit-patterns)) shows its pattern as its ID and is edited like a range;
patterns come only from the imported file. Heard talkgroups a pattern matches have no card of their own, except
beside the `*` catch-all, which leaves each its card, showing whether the `*` row tunes and records it. An accepted submit closes the sheet; a decoder refusal
appears in the screen's message line. Over-the-air radio aliases learned while the sheet is open do not make an edit
stale; a list reload, an edit from another frontend or a scan rotation does, and then the sheet must be reopened.

When the running session has no group file, **Save talkgroup list** exports the
canonical policy, including aliases and ranges, to app-owned Imports storage. The
export saves the table the edit sheet was opened on. The UI waits for the
decoder's retained successful result, then adds the file to Imports, then sets it
as the saved system's group list. Setting the list changes nothing else about
the system: a RadioReference site keeps its site details, group and avoid. Later
edits write that same file. Each step reports its own result. If a step after
the export fails, the message says which and where the list got to: the
exported file, and Imports if adding it there worked. Nothing is retried. If
the saved system was deleted, retuned, moved to another receiver or acquired
another group file while saving, or the decoder no longer ran the tuning the
session started with when it wrote the export (another frequency, channel,
control channel, input, decode mode, channel map or configuration, or a
frequency you tuned by hand; a dropout on the same frequency does not count),
the export remains in Imports without changing that system.
Explore sessions, scan lists and operator holds save to Imports for later
selection in a saved system. Scan-row exports are refused by the decoder, so
Save is not offered there. A pending save survives the session ending: a result
that arrives after Stop still completes it. After 15 seconds without a result,
**Try again** allows a new request with a new path, and the earlier request's
late result is ignored. If more exports finish at once than the app can read
back, the message says the result was not received.

Removing a talkgroup list you saved from Imports clears it from the systems that
use it and keeps their RadioReference site details. Removing a RadioReference
file still clears the site details of the systems that use it, which for the
talkgroup list a multi-site import shares is every site of that import.

## The two-mode UI

The shell has two modes, switched on `DecoderHost::sessionState` — a phone cannot
do both at once:

- **Idle** (`Idle`, `Failed`) — the tab shell: Listen (Home), with its **Systems**,
  **Scan lists** and **Explore** tabs (a saved system is one tap to listen,
  long-press to edit or remove), the persistent call log on History, Settings,
  plus the add-system wizard and a failure banner when a start was abandoned.
- **Monitor** (`Starting`, `Running`, `Stopping`) — the live session takes the
  screen: the hero call, mute, hold, skip and avoid, the signal strip, and the session's
  recent calls. On a radio source the signal strip opens with **FREQ**, the frequency
  the receiver is tuned to: the saved system's frequency, a scan target's park
  frequency, or the voice channel while a trunked target follows a call. It shows
  while scanning and holding as well, and an I/Q replay shows the frequency each part
  of the capture was recorded on.

**Compact view** (Settings → **Appearance**, off by default) makes the Monitor's calls,
History, Listen's recent activity and the system and scan-list cards denser, so more
fit on the screen. During a session the session menu's **Turn on compact view** (or
**Turn off compact view**) switches it without leaving the Monitor. The setting stays
on this device: a backup does not carry it.

When the receiver's input level is too strong, the Monitor says so in its header in
orange: **RF CLIP 1.9% · lower RF gain or add filtering/attenuation** while the
receiver measured it within the last 2 s, then **Recent RF CLIP …** until 10 s after
it last did, so clipping that
happens only on a voice channel or one scan target stays on screen after the
receiver moves on (narrow screens show a shorter form such as **RF CLIP · lower
gain**). It takes the place of the frequency and source line, or of the scan timing
line while scanning, so nothing below it moves. **Signal & site** shows the level
(**LEVEL**, **RMS**, **PEAK**, **CLIP**, or **No recent samples** when the receiver
stops delivering) with what to do about it, and the Radio sheet shows it live under
**Gain**, so stepping the gain down shows the clipping clear. A low level on a radio
input is shown but is not a warning: it mostly measures the noise floor and the
gain, so a weak station shows up as a low SNR instead. With a screen reader, a new
or worse warning is read once, and "RF level OK" when it clears.

On an RTL-SDR the warning also depends on how the gain is set. With the gain on **auto**
the app turns on the dongle's digital AGC, which raises even a quiet band until its
peaks reach full scale, so that level is no sign of too much gain: the Monitor
shows no warning for it, and **Signal & site** and the Radio sheet show the reading
(it can say HOT or CLIP) with no advice. With a fixed gain, or with the digital AGC
turned off, HOT and CLIP warn as before. While the digital AGC is on, an overloaded
front end is not warned about. A gain change that restarts the stream, as most gain
edits on the Radio sheet do, drops a held warning at once, with no "RF level OK". An
edit that does not restart it (the **All channels** default while a scan target's own
gain is on air), or a gain change within one stream (a scan target with its own
gain), leaves the hold to its timer: a warning held from a fixed gain ages out on its
usual ten-second timer after the gain goes to auto, and "RF level OK" follows only if
the reading it ends on is OK. Replays, SoapySDR
and Airspy warn from their samples as before.

On a two-slot TDMA carrier (DMR, P25 Phase 2, X2-TDMA) the second slot's strip
stays in place under the hero card, reading **SLOT 2 · idle** (or **SLOT 1 · idle**
while slot 2 leads) between that slot's calls, so the screen below it does not jump
when the other slot keys up or drops. It appears once the decoder has decoded a
checked frame of a two-slot protocol and goes on a retune, a scan step, a decode-mode
change or a P25 Phase 1 frame; an FDMA carrier shows it only for a call on the other
slot.

**Hold TG** holds the talkgroup of the call on screen: only its calls are followed
and heard until you tap it again to release the hold. With no call on screen that can
be held, it opens **Hold talkgroup**, where you type a talkgroup or radio ID (1 to
16777215) and tap **Hold**. The same form is in the session menu (**Hold talkgroup**)
at any time, filled with the ID held, to hold another one without releasing first or
to **Release hold**. A radio ID holds that radio's private calls. While a hold is set
and the site is quiet, the monitor reads **waiting for ID 1234…**. A hold lasts for
the session: stopping, or a new session, clears it. It does not pause a scan, and
it pauses site roaming. M17, D-STAR and YSF calls are addressed by callsign, so they
offer no hold, skip or lockout, and a hold set mutes D-STAR and YSF calls; M17 calls and
conventional analog audio still play.

**Skip** leaves this call without changing the talkgroup list. On P25 a group-call
skip lasts while the receiver keeps seeing the talkgroup's call: control-channel
grant updates, or the call on the voice channel it is parked on for the other slot.
It expires 15 s after the receiver last saw it and after 10 minutes at most. Quick
replies and new calls within that 15 s window are skipped together. Following a
call on another carrier for longer than 15 s lets the skipped call be followed
again when next seen; tap **Skip** again. DMR, NXDN and P25 private-call skips
last 15 s from the tap in this version. EDACS and ProVoice calls have no skip and no
lockout, so **Skip** and **Avoid TG** / **Lock out** are off for them. **Skip** needs a
number to act on, the talkgroup or, on a private call, the destination radio, so it
stays on for a private call whose destination is known and is off for a call with no
such number (a DMR call whose IDs could not be read, an X2-TDMA call). **Avoid TG** /
**Lock out** blocks talkgroups only, so it is off for those calls and for every private
call too. Both are off for a call that has ended; the button's spoken name says why.

**Avoid TG** blocks the talkgroup for the session, until stop or a list reload or
replacement that works (a refused one keeps the block).
**Lock out** saves the block to the configured talkgroup list. **Settings → Listening
→ Save avoided talkgroups** selects **Lock out** when on (the default) and **Avoid TG**
when off. Without a group file, or on a scan row's own list, lockouts stay in memory.
A private call has no talkgroup to avoid, so both are off for it; its **Hold** holds
calls with that radio, and a radio is blocked from the radio ID list. History and the
recent calls say who each call was to the same way: **TG** for a talkgroup, **TO RADIO**
for a private call (its details say "Sent to radio" and offer **Hold radio**), and just
the number when the decoder did not say which. A radio heard only in private calls gets no
card on Talkgroups, and the History export's last column, `call_kind`, says the same.
**Skip** is unaffected by this setting and never saves. Avoids and unexpired call
skips survive scan-target revisits; **Clear temporary avoids and call skips — current
list** clears both in the active list. List reload/replacement or stopping the decoder
also clears them; reopening the Activity while the service runs does not.

The Monitor's decode-quality row sits below the tuner strip and also works with
PCM, network, and file inputs. `CC FEC` and P2 `RS` show successful blocks as a
percentage; no blocks (0/0) means no reading. `VOICE x.x err/fr` is the average
corrected-error count per voice frame, using only populated samples in the current
call's ring (P1, or the lead P2 slot). It is not BER. A fresh call waits for its
first voice sample; an unsampled slot never borrows the other slot's average.
Non-P25 calls show the lead slot's last-frame `ERR a/b` instead. The row wraps
inside the scrolling Monitor body on short screens and clears with the session.
Protocol-specific true BER and DMR/NXDN windowed error rings remain follow-up work.

Both layers stay instantiated and cross-fade, so nothing typed or scrolled is
lost when a session ends. The live readings exist *only* in the monitoring view:
nothing upstream invalidates the published snapshot on stop, so
`MetricsModel::clear()` is what stops the last live SNR and carrier lock from
sitting on screen for a decoder that is no longer running. `UiController` drives
it from the session-state edges. The call history is deliberately different — it
is persistent and never cleared on session boundaries, only fed. Its two stores
are rewritten whole, so their saves are paced by size: a small history saves 3 s
after a change, a full one about once a minute (at most 16 KiB/s of flash; it
was ~1 GB/hour on a busy system before issue #745). A stop, a failed session, the
app going to the background and quitting all save at once, so a hard crash or a
phone restart can lose at most the last minute of rows.

The service state machine, the native `g_running` atomic and the failure path are
folded into that one phase by `session_state_map.h`, which is deliberately free of
Qt and JNI so `UI_QT_SESSION_STATE` can test it on the host. Each accepted start
has a monotonically increasing session id. `nativeLifecycleStatus` retains the
post-initialization edge and terminal reason (pending/completed/cancelled/failed),
run return code, and native USB open/claim error after cleanup. It also carries why
the run ended (the first cause accepted: the user's Stop, a USB detach, the receiver's
committed ending, a teardown) and the session's configured receiver, published while
the run's cleanup still goes, so a lost receiver moves the UI to Stopping at once and
holds it there until that session ends. The service folds
these into one `lifecycleStatus` record, including `lastError`; the existing UI
tick reads it without consuming a decoder snapshot. Failures remain visible even
when the run ends between polls or fails well after startup. While a native terminal
result is present but the service is still RUNNING/STOPPING, the UI stays Stopping.
Tapping **Stop listening** shows Stopping (the button reads "Stopping…" and is
disabled) at once, before the service has handled the intent; the RUNNING polls
that arrive before its STOPPING keep it. If the service still reports RUNNING
two seconds after the tap, the stop is taken as lost: Running comes back with the
button enabled, and the diagnostics log records it.
For a configured run, the app now signals native cancellation synchronously before
dispatching the intent. Delayed service callbacks, a missing Activity context, or a
rejected intent do not prevent that cancellation request. The deferred intent carries its
session id so it cannot stop a later run; a start still being configured is stopped
through ordered intent delivery, after configuration has reset the native flags.
Notification Stop also signals cancellation before updating notifications. Diagnostics
record the session, stop cause and native result, and any dispatch failure. The record a
stop writes once it has asked the engine to stop also says when, on the uptime clock of
the other host records (`Stop session 3 cause=user state=RUNNING nativeStop=0 at uptime
512.345 s`), so it can be placed against a restart (#963).
Any stop or restart you start from the app does not wait for rdio-scanner uploads
still pending: Stop listening (in the app or the notification), switching
systems, retrying after a failure, leaving Signal search or its Stop, Back or
closing the window with background listening off, and "Dismiss failure and choose
a site". Removing the app's task from Recents also stops through the service, without
waiting for Activity destruction. The transfer in flight is abandoned, queued uploads
are not sent (one log line gives the count), and their recordings and sidecars stay on
disk. A session that ends on its own, or whose receiver is unplugged, still waits for
its uploads, as does an Activity or service teardown. A later user Stop can abandon
an ongoing drain.
Restart remains disabled until the service releases its wake lock and publishes
IDLE; the host also checks a fresh service record before accepting a retry.
USB claim error -6
is surfaced as `DeviceBusy` without discarding the original code.

`sessionInitialized()` comes from the engine lifecycle callback after initialization,
not from `g_running`. Saved-system recency and `prefs.lastStartedKind/Uid` are
written only on that edge. `nativeRun()` raises `g_running` before
`dsd_app_frontend_runtime_start()` opens command admission, so Running alone does not
mean the decoder takes commands: Signal search keeps a start refused there and submits it
again on this edge. Saved systems carry stable UUIDs, so deleting another
row during startup cannot stamp the wrong system. Starting/Idle/Failed and
trunk-scan target changes clear live model caches; history remains persistent.

The shared host provides location requests/cancellation, content-based diagnostics
sharing, device-attach signals and a diagnostic sink. Location and sharing default to
unsupported until their platform packages supply implementations. USB/lifecycle diagnostics
enter the process capture directly, including when no Activity exists. Before Qt initialization
installs the tap, bounded redacted host records wait in memory. The optional last location fix
uses milliseconds since epoch and expires after 24 hours. Android's `LocationSupport.kt`
brokers **Use my location** for RadioReference with coarse foreground permission on
the Android main thread. API 30+ uses `getCurrentLocation`; API 29 uses
`requestSingleUpdate` and removes its listener on completion/cancellation. After
permission is granted, it checks enabled providers for a cached fix up to ten minutes
old with reported accuracy within 10 km, using monotonic time for freshness and retaining
the original fix timestamp. API 31+ requests both platform fused and network providers
when no usable cached fix exists, accepting the first usable result and cancelling the
remaining requests; API 29–30 uses the network provider. Fix acquisition and worker-thread
reverse geocoding each have a separate 20-second timeout. Request IDs and
separate fix/geocode status preserve a usable fix when geocoding fails and prevent
late responses from replacing a newer search. Activity teardown cancels the request.
The Sites chooser and Listen's Nearest order use a separate coordinate-only request: at most 30-second-old fixes,
an accurate recent cache or fresh provider updates, and no reverse-geocoding wait. It offers
fine and coarse foreground permission together when permission is first needed, respects
existing approximate access, and adds GPS when fine permission is granted. A coarse result
waits for a more accurate pending provider, up to the 20-second deadline. With precise location allowed, the fused provider is
asked for high accuracy, only GPS's own recent fix is taken from the cache, and another provider's answer settles the
request only from 10 seconds after it started, unless GPS answered first: Google's fused provider answers at once with
the position it already holds, so without the wait a second lookup came back where the first one was. The answer used
is the most accurate one still fresh when the request settles. Accuracy and saved
location are visible in the chooser. Existing users can enable precise location in Android's
app permission settings; background location is never requested.
Desktop location defaults to unsupported.

GPS roaming (#786; user guide in
[RadioReference import](../docs/radioreference-import.md#gps-roaming-android)) has its own feed, `LocationStream.kt`,
which never touches the one-shot requests above. Qt starts it over JNI only while roaming needs a location and stops
it when it does not, and polls its newest record on the 250 ms tick. It registers only for precise access: the GPS
provider, plus the fused provider on Android 12 and later, every 10 seconds with no minimum distance (Android 10–11
take the GPS provider alone). With approximate access only it registers nothing and reports that, so roaming can say
"Roaming needs precise location". The poll answers the most accurate fix at most 15 seconds old, else the newest, so
a rough fused fix never pushes out a fresh GPS one. Each start that registers gets its own generation, and callbacks
from an older one are dropped. `LocationPermission.kt` owns the app's one location prompt for both features: a
caller that arrives while a prompt is open waits for the same answer, and every waiter is answered inside
`onRequestPermissionsResult()` itself. Roaming always asks for precise and approximate together, also when
approximate is already allowed, since that is how Android offers the upgrade to precise; an interrupted prompt
changes nothing. It also opens App info (**Open app settings**) and Android's location settings (**Turn on
location**). Lifecycle: the feed starts only while the Activity is visible. `onStop` stops it from Kotlin (Qt's
thread is frozen then) and advances a foreground epoch that Qt reads over JNI at each step of a switch; a moved
epoch cancels a switch the service has not taken yet and drops the dwell readings. `onDestroy` stops it too. Qt
starts it again on return. The manifest is unchanged: no background location and no `location` foreground service
type, so roaming works only while DSD-neo is on screen. Revoking location, or lowering it from precise to
approximate, while the app runs makes Android end the process; that stops listening and nothing restarts it.
USB/lifecycle diagnostics use the runtime log surface, including when no Activity
exists. The optional last location fix includes accuracy in metres, uses milliseconds since epoch and is deleted
after 24 hours, on load/read and by a foreground timer. Location producers use
`AppPrefs::setLocationFix` to publish the tuple with one coherent notification; the coordinate
and timestamp properties are read-only to QML. The map's Locate me goes through the same coordinate-only request, as
requester "map" of the shared broker (`LocationRequests`), but offers precise location when only approximate is
allowed (`LocationSupport.requestPreciseLocation`); the map's opening fix never prompts
(`LocationSupport.requestQuietLocation`), and its Follow my position takes the "map" lease of the
stream roaming uses (`LocationFeed`): the stream runs while either needs it, and a followed fix is never saved. The
device's coordinates and direct key fields must never be included in diagnostic exports, and neither may a tile URL or
the tile server address: nothing on the map's path logs one, and errors never carry the URL. Received positions are
removed
too: `DiagnosticsLog::redact()` drops every record that shows a decoded position or
carries a producer's position label in `kPositionMarkers` (a position, a position message
or a part of a received report), with any payload bytes printed on it, in exports and in
stored logs. Raw payload dumps that the payload option (`-Z`, off
by default) prints under generic prefixes (M17 LSF, DMR PDU, DMR short data, NXDN UDCH
and P25 MBT bytes) are kept, and can hold an encoded position. QString/QML secret
copies cannot guarantee erasure; command-owned key bytes are securely erased.

The Monitor keeps its hero fixed and scrolls the rows below it; recent calls have
a minimum pane height. Modal sheets constrain their height to the space above the
keyboard, scroll their contents, and reveal the focused field.

## Choosing files

DSD-neo opens and saves files through Android's file picker. On a device without one (some car head units ship
none), opening a file offers the apps that can pick documents instead, such as a file manager or Drive, and leaves out
the photo pickers, which cannot open DSD-neo's files. With no such app, DSD-neo says **No compatible file picker on
this device. Install a file manager app, then try again.** A file manager that hands back a plain file path rather
than a document reads **That app gave DSD-neo a file it can't open. Pick the file from another app.** DSD-neo reads or
writes a picked file while the app is open and keeps no lasting permission to it. A pick that comes back after Android
closed DSD-neo in the background is ignored: open the screen again and pick the file.

With no save picker, a save (Back up, Export as zip, Save to file, Export detections or avoids, Export history) goes
straight to the phone's **Download/DSD-neo** folder, which Files and other file managers show. The file appears there
only once it is completely written; a save that fails or is cancelled leaves nothing behind. When a file of that name
is already there, Android adds a number, as in `dsd-neo-backup-2026-11-08 (1).dsdbak`. When even the Download folder
cannot be written, the save says **This device has no save picker, and DSD-neo could not save to the Download
folder.** Files saved there stay after DSD-neo is uninstalled; a backup there stays encrypted with its passphrase.

At start DSD-neo gives back any lasting file permissions an earlier version kept from picks, since it no longer uses
them and Android limits how many an app may hold.

### Choosing files without a file picker

Some devices, car head units most of all, have no file picker that can open DSD-neo's files. When Restore, a CSV
import or a replay file finds none, DSD-neo opens its own file browser instead (#830). **Settings › Libraries ›
Choose files in DSD-neo** opens it first even where Android has a picker; **Choose with another app** in the browser
then hands the pick to Android's picker, and backing out of that picker returns to the browser, at its list of places.
The browser lists only the files the pick can use (CSV and `.txt` for imports, `.dsdbak` for Restore, `.wav` and symbol
captures for replay); **Show all files** lists the rest, hidden files included. Back goes up one folder, and from the
list of places it ends the pick. The folder's path is one line above it that scrolls sideways; on a short screen (a
car's) it sits beside Back in place of the title. A file that takes a moment to check (a slow USB drive) shows
**Opening `name`…**, and further taps on files wait for it.

The places it lists:

- **DSD-neo inbox** is the app's own folder, so reading it needs no permission on any build. Its row shows the exact
  path, `/storage/emulated/<user>/Android/data/io.github.arancormonk.dsdneo/files/Inbox`. `<user>` is 0 on a phone
  and often 10 or more on a car head unit; use the number the app shows. Copy files there from a computer over USB,
  where the device offers file transfer, or with adb:
  `adb push FILE /storage/emulated/<user>/Android/data/io.github.arancormonk.dsdneo/files/Inbox/`. An empty inbox
  shows the same path and line with a Copy button. On a head unit with several users, `adb push` to `/sdcard/...`
  reaches user 0, not the user DSD-neo runs as, and on some it cannot reach the inbox at all. Uninstalling DSD-neo or
  clearing its storage empties the inbox.
- **Saved by DSD-neo** lists the files this install saved to Download/DSD-neo (backups, exports, saves made without
  a save picker). Files an earlier install saved there are not listed after a reinstall or a Clear storage.
- **Device storage**, and a row per SD card or USB drive (named as Android describes it, else "Removable storage"),
  need storage access:
  - In the sideload APK on Android 11 and later, **Allow access** opens Android's All files access screen for
    DSD-neo. When Settings has no such screen or no switch for DSD-neo (car settings often have none), the browser
    shows how else to allow it. On Android 11 and 12: App info › Permissions › Files and media › "Allow management of
    all files". From a computer, on any version:
    `adb shell appops set --uid io.github.arancormonk.dsdneo MANAGE_EXTERNAL_STORAGE allow`. On Android 13 and later
    car head units the adb line may be the only way. The grant shows up when DSD-neo is back in front.
  - On Android 10, in every build, **Allow access** asks with Android's storage dialog, and device storage is then
    read-only. After a plain "Don't allow" the browser says **Access was not allowed. Allow access asks again.** After
    "Don't allow" with "Don't ask again", App info opens: allow Files and media (Storage) there and come back. USB
    drives stay with Android's picker on Android 10.
  - The Play bundle has no All files access (Google Play allows it only for apps that need it at their core), so a
    Play install lists the inbox and Saved by DSD-neo, plus device storage on Android 10. Anything else comes through
    Choose with another app or a copy into the inbox.

Turning All files access off later closes DSD-neo; Android does that to every app whose access is taken away. Open
DSD-neo again.

**The restart.** Android lets an app read some USB drives only when the app started while it already had All files
access. Those are the drives Android mounts outside shared storage, seen for USB drives on stock Android; a drive
mounted as shared storage, such as an SD card, opens right away. Such a drive's row says **DSD-neo can open this drive
after it restarts.** with a **Close DSD-neo** button; then open DSD-neo again. The close waits while an import, a replay
copy or a backup is still copying (**Wait for the copy to finish, then close DSD-neo.**). Otherwise it asks first and
names what ends: listening stops, an open CSV import or the restore being chosen is dropped, a system being added or
edited with changes not yet saved is dropped, and a restore already confirmed applies when DSD-neo opens again. While it
closes, files can't be picked (**DSD-neo is closing, so files can't be picked now.**), and a copy that began anyway
stops the close with the same wait line. Listening is stopped and allowed to finish before the app closes; if it does
not stop within ten seconds, Android does not close the app, or the app is still running five seconds after it was told
to close (some launchers keep it), DSD-neo stays open and says **DSD-neo could not close itself. Close it from Android's
recent apps, then open it again.** A drive pulled out while the browser shows it goes back to the list of places with
**The drive was removed.**, which clears once the drive is listed again. A file tapped just as the device's drives
change (a drive plugged in) is checked once more, quietly.

Limits:

- Files that exist only in the cloud need another app (Choose with another app).
- A file or folder whose name is not valid UTF-8 (possible on an ext4 drive) is not listed; the folder says how many it
  left out. Rename it on a computer to pick it.
- A folder with more than 50,000 items says **This folder has too many items to show.** Long folders show 500 items
  at a time, with Show more below.
- The inbox is emptied by uninstalling DSD-neo or clearing its storage, and Saved by DSD-neo shows this install's
  saves only.
- A file replaced by a link between the moment it is picked and the moment it is copied, inside a folder of the app's
  own, is not checked again.

## Opening files from other apps

**Open with** or **Share** on a file in another app (a file manager, a chat or mail app) hands it to DSD-neo (#831).
DSD-neo shows it once nothing on screen could lose work: the first-run screen is done, no sheet is open, no editor,
wizard, Explore setup, RadioReference screen or Signal search is open, and no import, backup task, recording export,
decryption apply, file picker, USB permission prompt, listen restart or close for a restart is still running. Just after
DSD-neo starts, it also waits until it knows whether a session is running. So after a new install the file waits until
**Get started** is tapped. Screens that only show things (Imported files, Diagnostics, Licenses, Call recordings,
Spectrum, Talkgroups, and History or Settings during a session) may stay open. When the file goes on, they close, except
Imported files, which an import opens or keeps open (over the session's Settings during a session). A file sent while
another is being handled waits for it; a newer one replaces one still waiting.

DSD-neo first reads the start of the file (**Checking the file…**) and decides by what it holds, not by its name:

- **A DSD-neo backup** offers **Restore…**, which goes on as Settings → Backup → **Restore from backup** does after its
  picker: the passphrase, then **Replace your setup?**. While a session runs, the sheet says **Stop listening before
  restoring.** and offers **Stop listening** (**Stop replay** for a replay), and **Restore…** becomes available once
  the session has stopped. DSD-neo never stops a session by itself. While another backup task runs, the sheet says
  **Another backup task is still running. Try again in a moment.** and **Restore…** comes back once it ends. A backup
  made by a newer DSD-neo, a damaged one, a file too large to be one, or a restore already waiting is named, with
  **Close**.
- **Anything else** asks **What does this file contain?** with the kinds of Imported files → **Import file**, and for
  **Keys** whether they are decimal or hex. **Import** copies it into Imported files as a picked file would; during a
  session Imported files opens over the session's Settings. **Target CSV** instead starts a new scan list with those
  targets in the scan list editor, to name and save (Imported files' own Target CSV only keeps the file).
- A file DSD-neo cannot read says **Couldn't read that file. Open it again from the other app.**

**Cancel**, Back or a tap outside the sheet drops the file; send it again to start over. If the screen the file was
going to cannot take it at that moment (a session started meanwhile, say), the sheet stays with **Couldn't open that
now. Try again.**

Limits:

- **File types.** Open with lists DSD-neo for files the other app labels `text/csv`, `text/comma-separated-values`,
  `text/plain` or `application/octet-stream`; Share for the same types except `text/plain`, which would list DSD-neo for
  every shared link or piece of text. Apps that offer a file to any app list it too. A file the other app labels with
  another type (an upper-case or parameterised type, `application/vnd.ms-excel`, `text/x-csv`, or a download that kept
  the server's own type) does not list DSD-neo: open it from a file manager that labels files by their extension, or
  pick it in Imported files or **Restore from backup**.
- **What DSD-neo takes.** One `content:` document the other app gave DSD-neo permission to read, and never one of
  DSD-neo's own files. Anything else (a `file:` path, several files, shared text with no file, a document no read
  permission was recorded for) is ignored, with one line in Diagnostics and nothing on screen.
- An app that lets a file be read only once fails the second read (the check, then the import or restore) as **Couldn't
  read that file**. No such app is known.
- The other app shares only the file itself: a channel map's companion files are asked for on the companion sheet, as
  for a picked file.
- The check and a restore's read of the backup run on the import worker with library and replay imports, one job at a
  time. An app that is slow, or that ignores Cancel, delays the next import, check or restore read until it answers.
- API 29 itself is not tested on a device (its emulator image cannot run the arm64 app); API 30 takes the same paths.

## Imported files (trunking CSVs)

The C core only opens real filesystem paths (`src/runtime/path_policy.c` requires
a regular file, `O_NOFOLLOW`), so SAF content URIs are always copied first. The
import worker makes every copy (`src/ui/qt/import_service.cpp`), never the UI
thread: for a `content://` reference it calls `DocumentCopies.copyImportDocument`
on the application `ContentResolver`, which writes into the request's own folder
under `files/import-staging/` (removed whole at each start), counts the bytes it
reads against a cap and stops at the next chunk when the import is cancelled. A CSV
library file (channel maps, talkgroup lists, key files, P25 band plans, source ID
lists, target lists) is checked there and only then moved into `files/imports/`:
at most 32 MiB per file, and 64 MiB for a CSV with the companion files it names. A
name already taken gets a free one (`chan.csv` → `chan (2).csv`); an update moves
the checked copy over the stored file in one step, so a half-copied CSV is never
seen there. These copies must survive restarts — saved systems reference the path,
and the engine appends learned talkgroup rows to the group list in place — so none
of them goes to the evictable cache. While a file copies, its sheet shows its name
and **Cancel**, which closes the sheet at once even if the provider has not let go
of the copy yet; the copy then stores nothing. Copies run one at a time, so a
provider that ignores the cancel delays later imports until its copy returns.

The wizard's audio/capture **File** source copies a replay the same way into
`files/replays/`, as long as the free space less 512 MiB holds it, with
"Copying <name>…", how much is copied of how much, and **Cancel copy** under the
row. A file picked in DSD-neo's own file browser (see
[Choosing files without a file picker](#choosing-files-without-a-file-picker)) is
copied the same way, even though DSD-neo could read it where it is: a USB drive can
be pulled out and the inbox cleared, and a saved system must still play. Systems
saved before keep the file they name. `replay_copies.json` lists each copy as
pending until a saved system names it, and a pending copy no system names is
deleted at the next start; a copy a system once named is kept, also after a restore
clears that system's file. Copies older versions made in `files/imports/` are never
touched.

Embedded `single_key_dec`/`single_key_hex` values in a channel map travel with that copied file and therefore work on
Android. The companion selection flow copies referenced files into a private bundle
and rewrites the stored paths. A target CSV additionally includes its channel maps,
band plans, scoped policy/mapping files, and dependencies inside channel maps.
A CSV picked with Android's picker has no folder DSD-neo can look in, so the sheet asks
for each file it names, saying how many the CSV needs. A file that is not on the device
yet (a band plan exported on a computer, say) is copied there first, then the CSV is
imported again. A CSV picked in DSD-neo's file browser does: the files it names
are found beside it, but only by a relative name and only inside the CSV's folder or a
folder below it. An absolute path, a `../` that leaves the folder, or a link that points
out of it is asked for on the sheet instead, so a CSV cannot pull in any file the app can
read. A file you choose on the sheet is used wherever it is. While the browser is open
over the sheet, Back at its list of places returns to the sheet with your choices kept.

Picks go through the app's document picker (issue #829), and the picked document is then copied by the import worker
as above. A pick belongs to the screen that asked for it: leaving Imported files, the scan list editor or the wizard, or
reopening the editor or the wizard for another item, cancels it, and so does a copy still running. A file or "None"
chosen for the same field while the picker is out wins over the pick that comes back later, and "Update" replaces the
file it was started on, or says "That file changed while you were picking. Try again." when that file was removed
meanwhile. A device with no picker gets DSD-neo's file browser instead; when the picker fails otherwise, the import
ends with the reason; on the companion sheet the reason shows above the companions and the files already chosen stay.
On the wizard's **File** source the reason shows under the Replay file row, where a failed replay copy says why too,
and the earlier file stays. A scan list's target CSV can also come from another app: open the file with Open with or
Share and choose **Target CSV**, which starts a new scan list with it.

The library itself (one JSON-persisted
row per stored file, with dry-run validation counts from
`<dsd-neo/core/csv_validate.h>`) is `src/ui/qt/imported_files_model.{h,cpp}`,
surfaced as Settings → Imported files and the wizard's Trunking data pickers.
The imported-file kinds include `chan`, `group`, `keysDec`, `keysHex`, `p25Bandplan`,
`src` (the **Radio IDs** picker), and `trunkTargets` (**Trunk scan targets**). Source
ID lists use `id,name[,tags]` and supply labels; a list whose header is `id,name,mode,...` also blocks, mutes or stops
recording calls by radio (see [Source ID List CSV](../docs/csv-formats.md#source-id-list-csv---src-csv-file--trunking-src_csv)).
They can be applied or cleared in a running session. A group
list and a source ID list cannot be distinguished by content: validation uses the kind selected by the user.
With Android's picker no storage permissions are involved: the picker grants access to the one document picked, and
DSD-neo copies it right away. DSD-neo's file browser reads the inbox without one and other storage with the access
described in [Choosing files without a file picker](#choosing-files-without-a-file-picker); it copies the file the
same way. A CSV can also be opened from another app with Open with or Share (see "Opening files from other apps").

## DMR Tier III channels

On a DMR Tier III system, the control channel tells radios which channel each call is on. Many systems send only the
channel number, not its frequency. If DSD-neo does not know that channel's frequency, it cannot follow the call.

- **NO FREQ on Monitor.** Monitor shows **NO FREQ** and a number in the alert colour when calls went to channels with
  no frequency. The number is how many such channels were heard. It is hidden when there are none. Tap it to open the
  channels list.
- **Site → Channels.** On a DMR Tier III site, the Site sheet has a **Channels** button. It opens the same list:
  **No frequency** (the channels calls went to, with the talkgroup or radios and when each was last heard) and
  **Channels** (every channel that has a frequency, and where it came from: from file, yours, heard from site,
  unchecked, from a neighbour site, estimated, or hidden). The button also shows while you have channels of your own
  in the list. **Channels** lists 50 at a time, by number; **Show more channels** adds the next 50.
- **Adding a frequency.** Tap a row under **No frequency**, or **Add channel**, and type the frequency in MHz. Use the
  channel number DSD-neo shows. If your list counts each timeslot (DSD+, some RadioReference lists), take
  (number − 1) ÷ 2 and drop the remainder: 603 and 604 are both channel 301. Calls on that channel are followed from
  the next call; a call already in progress stays where it is. If the channel changed while you were typing (a
  reloaded channel map, say), nothing is changed: the editor closes and the list says so. Open the channel again to
  see what it holds now.
- **Use control channel frequency.** Some systems give the control channel its own channel number too. When DSD-neo
  has checked that it is on the control channel right now, **Use control channel frequency** fills in that frequency.
  Otherwise the button is greyed out.
- **Hide, Restore, Remove.** Tap a row under **Channels** to change it. **Hide** stops DSD-neo following calls on a
  channel (for example one whose frequency is wrong); the channel stays listed as hidden. **Restore** brings a hidden
  channel back. **Remove** (tap twice) takes away a frequency you entered; the channel goes back to the frequency the
  channel map or the site gives it, if any.
- **Kept per saved system.** What you enter is saved with the saved system you are listening to, and applied again
  every time that system starts. It never changes your channel map file. In Explore, or anything that is not a saved
  system, a change lasts only until you stop listening, and the sheet says so. If a change could not be saved, the
  sheet says so and offers **Try saving again**; until it is saved, Monitor keeps a **Tier III channels** row that
  opens the list. If the system's extra decoder arguments (or the app's) also name a channels file with
  `--dmr-chan-overrides`, the channels you saved with the system are used instead of that file whenever the system
  has any. If the system's extra decoder arguments, or the app's, end with an option that still needs its value (a
  `--profile` or `-C` with nothing after it) or contain a bare `--`, the system does not start: the app says so, and
  you can give the option its value or remove it. Restoring or removing a channel that nothing saved with the system
  sets lasts until you stop listening, and
  the sheet says so. If DSD-neo can't write your channels when the system starts (the device is out of storage, say),
  the system starts without them and Home says so until a start passes them again.
- **Not under trunk scan.** While a trunk scan runs, the channels can be viewed but not changed. If you switch the
  session to a mode that does not decode DMR, the channels can't be changed until DMR is decoded again.

The same channels can be given to the command-line decoder with `--dmr-chan-overrides` (see
[DMR Tier III](../docs/csv-formats.md#dmr-tier-iii)).

## Call recordings

Settings → **Call recording** → **Record calls** saves each call you hear as a WAV file, so you can play it again from
History. It is off until you turn it on. **Only unknown talkgroups** skips talkgroups that have a row in your talkgroup
list (a `*` row that catches every other talkgroup does not count), and private calls when either radio has a row of
its own (radio names learned over the air, radio ID list rows and talkgroup rows in mode D do not count); a talkgroup
you hold still records. A talkgroup's own **Record** switch, under **Listening** in its editor (long-press
its card), keeps its calls out of the recordings.

Both switches, and **Analog pause hold** and **NFM pre-roll** below, also change a running session: Settings reads
**Applying…** until the decoder confirms. A change the session cannot take (while Signal search runs, while the session
is still starting, with no storage for recordings, or when the session's Extra decoder arguments record to one file with
`-w`) is saved and applies at the next start, and Settings says so. A call that could not be recorded (the phone's
storage is full, or the file could not be written) is reported under the switches.

### Pauses in analog calls

An analog call ends 0.2 seconds after the signal drops, so each pause in an exchange starts a new recording and a new
History row. **Analog pause hold** keeps the call going through a pause of up to 0.5, 1, 2, 3, 5 or 10 seconds: one
exchange is then one recording and one History row. When the signal comes back in time, the pause is saved as silence,
so the recording keeps time (with **NFM pre-roll** on, its last moments are saved as heard, below); a longer pause ends
the call at its last audio. It is **Off** until you choose a time. It works only while Record calls is on, so it is
disabled while Record calls is off, and turning Record calls off ends a paused call at its last audio. Digital calls are
not affected.

- While a call is paused it still shows as active, and its timer keeps running, until the pause is decided.
- Under a tone filter, the tone is checked again each time the signal comes back. That takes about 0.4 to 0.8 seconds
  and counts as part of the pause, so allow for it: 0.5 seconds rarely joins anything there.
- A feed that stops sending between transmissions (a UDP or TCP audio stream with nothing in the pauses) is not a pause
  in the signal, and still ends the call. Its recordings also miss the first moment of each transmission (a fraction of
  a second), even with **NFM pre-roll**. Keep the stream running while the channel is quiet.
- `--analog-record-max-gap-ms` in Extra decoder arguments wins over this setting at every start. Settings then shows
  the row disabled, with a line that says so, and turning Record calls on leaves the session's own hold alone. A saved
  system's own Extra decoder arguments win the same way, but Settings cannot see them. The details are in
  [Pauses in an analog recording](../docs/cli.md#pauses-in-an-analog-recording---analog-record-max-gap-ms).

### The start of an NFM call

An NFM call is picked up a moment after the signal starts, so a recording can miss the first word. **NFM pre-roll**
starts each new recording with up to 0.1, 0.2, 0.3, 0.5 or 1 second of what was heard just before the call. It is 0.2
seconds unless you choose another time; **Off** starts recordings when the call is picked up, as before. Like the pause
hold, it works only while Record calls is on, so it is disabled while Record calls is off. Digital calls are not
affected.

- With a radio that keeps its squelch open, or a dongle, the time before a call is mostly noise, so a long pre-roll
  puts a short hiss at the start of each recording. From a radio that squelches itself, it is silence.
- Under a tone filter, only audio the filter has allowed is kept. Audio it is still checking, or has rejected, is
  never saved, so a recording under a tone filter usually still starts once the tone is confirmed.
- When a paused call resumes (see **Analog pause hold**), the end of the pause is saved as heard rather than as silence.
  Under a tone filter the tone check when the signal comes back makes the whole pause silence, as before.
- A very short burst whose signal is gone before it is picked up (or before its tone is confirmed) leaves no
  recording and no History row.
- Someone who keys up again within 0.2 seconds of letting go is part of the same call, not a new one, so their first
  word can still be cut short.
- A recording's own start time, which the app keeps with it, is the time of its first sample, pre-roll included, in
  whole seconds, so it can be a second or two earlier than its History row's.
- Choosing a time in a running session, even the one already set, drops the audio held so far, so the next call may
  start without it. So do turning Record calls off and on, and changing the decoder's input or channel.
- `--analog-record-preroll-ms` in Extra decoder arguments wins over this setting at every start. Settings then shows
  the row disabled, with a line that says so, and turning Record calls on leaves the session's own pre-roll alone. A
  saved system's own Extra decoder arguments win the same way, but Settings cannot see them.

### Where the files are

Recordings go to DSD-neo's own folder on the phone's storage (reachable over USB):
`Android/data/io.github.arancormonk.dsdneo/files/Call recordings/`. Each saved system and scan list has a folder named
after it with a short ID, for example `County P25 (1a2b3c4d)`; Explore and Signal search sessions share `Explore`.
Renaming a system keeps its folder, and the folder keeps its first name. A digital call's file is named with the date,
time, system, talkgroup and radio, and an analog FM call's with the date, time, `NFM`, frequency and received tone
(see [`-P`](../docs/cli.md)): 8 kHz mono for digital voice, 48 kHz for analog FM.

- **From a computer:** connect the phone over USB, choose **File transfer** on the phone, and open
  `Android/data/io.github.arancormonk.dsdneo/files/Call recordings` on the computer. On Android 11 and later, file
  manager apps on the phone cannot open that folder; use Share, Save to file or Export as zip instead.
- No storage permission is needed. Uninstalling DSD-neo, or clearing its storage in Android's app settings, deletes
  every recording: export the ones you want to keep first.
- When that storage is not available, new recordings go to DSD-neo's private storage instead, which a computer cannot
  reach (Share, Save to file and Export still can). Recordings on storage that is away stay listed and are never
  deleted; Settings and **Call recordings** say the storage is not available. A delete that includes any of them (one
  recording, a system's, **Delete all** or **Delete unfinished**) deletes nothing and says "That storage isn't
  connected. Delete again once it's back." The same goes for a recordings folder renamed or removed while its storage
  is connected: its recordings stay listed and can't be played or deleted (their files aren't there to delete). They
  play again once the folder is back. A new recording, which makes the folder again, or a restart of DSD-neo takes
  them off the list instead; after a restart, the folder's return lists them again.
- DSD-neo manages only the recordings it made. A file you copy into these folders is never listed, counted or deleted,
  unless it is named like an unfinished recording (`TEMP_…`, below). A recording you delete from a computer leaves the
  app's list the next time DSD-neo starts or tries to play, share or export it. DSD-neo doesn't watch for other changes
  to these folders while it runs (files replaced, folders swapped, permissions changed). Right before a delete or the
  storage limit removes a recording, it checks the file's size and modification time and leaves a file that doesn't
  match; the screen then says "Some files weren't deleted because they changed after they were recorded. They were
  left as they are." A delete still waiting when the storage was read again (disconnected and back) is dropped, and
  the screen says "Some recordings weren't deleted because their storage changed. Delete them again." The storage
  limit waits until every recordings folder on connected storage has been read.

### Playing a recording

A call row (in History, the Monitor's Recent calls or Home's Recent activity) whose call has a recording shows a small
play mark before its time (TalkBack adds "has a recording"). Open the row: the **Call recording** block above Hold
plays, pauses and seeks. A call heard in several parts (the signal faded and came back) lists each part, with **Play all
parts**, which plays the parts that can be played now one after another and stops at a part that fails. A part on
storage that isn't connected can still be picked, to see its line, but does not play. When a recording can't be played,
the sheet says why under the block, and TalkBack reads it out once. **Share** opens Android's share sheet with read-only
access to a copy of that one file, so the app you pick can still open it if the storage limit or a delete removes the
recording meanwhile; DSD-neo removes the copy a day later, when it next shares or starts. **Save to file** copies it to
a place you pick, and **Delete recording** deletes the file; the call stays in History. A recording whose write failed
part-way says the end may be missing.

Live audio keeps playing while a recording plays, and decoding and recording go on. A recording played from its sheet
(one part, or **Play all parts**) pauses when DSD-neo leaves the screen, and closing the call's sheet stops it; only a
History playlist (below) plays on in the background. While another app holds the audio (a phone call), it reads
**Can't play right now. Another app has the audio, such as a phone call.** A short interruption (a navigation prompt,
a notification sound) reads **Paused for another app's audio**, and playback carries on by itself when it ends; press
**Pause** to keep it paused. Unplugging headphones pauses it (**Paused: headphones unplugged**). On a device whose
Android has no media player, the block says **Recordings can't be played on this device.**, and Share, Save to file
and Delete still work.

### Playing History as a playlist

History can play its recorded calls one after another, like a scanner's call player (issue #909):

- **Play all**, the play glyph beside **Map** at the top of History, plays the recorded calls History shows (the search
  and the System and Activity pills apply), oldest first. TalkBack names it "Play all" ("Plays the recorded calls
  shown, oldest first").
- **Play from here**, in a History row's sheet under its recording, plays that call, then each newer call History
  shows. The sheet closes and the bar below takes over. It is on History's sheets only, not on the Monitor's or Home's.

The playlist is taken when you press: calls recorded after the press are not added, and changing the search or the
filters afterwards does not change it. It ends after the newest call it took; press again for calls heard since (with
a session running, the live audio plays each new call anyway). A call heard in several parts plays each part, oldest
first, with no pause between parts, then one second of silence before the next call. Calls with no recording that can
be played now (not recorded, on storage that isn't connected, still being written, or waiting to be deleted) are left
out. When none of the shown calls has one, the line under the buttons says **None of the shown calls has a recording
that can be played now.**; from a sheet whose row the search has just hidden, **This call isn't in the list now.**

While a playlist is open, a bar sits at the bottom of both History screens (History, and History in the session tools):
the call's name over **Call 3 of 41 · 0:12 / 0:31** (a call of several parts adds **· part 2 of 3**), a thin progress
line along its top edge, and **Previous call**, **Pause**/**Resume**, **Next call** and **Stop playing** (✕). The name
and line are one button, **Show in list**: it scrolls the call's row into view and opens its sheet, which then follows
what plays (pause, resume and seek there drive the playlist; playing another part there, or Play all parts, plays on its
own from the sheet instead and ends the playlist). If the row is no longer listed, the bar says **This call isn't in the
list now.** until the playlist moves on or a later Show in list finds the row. The row playing shows two magenta bars
in place of its play mark (TalkBack: "playing" or "paused"), in History, the Monitor's Recent calls and Home's Recent
activity.

- **Next call** goes to the next call at once, also during the second between calls. It is not offered on the last
  call, nor while every later call has already failed to play.
- **Previous call** goes back to the start of the call playing when more than 3 seconds of it have played or a later
  part plays; otherwise it goes to the previous call (on the first call, it starts it again). During the second after
  a call, it plays that call again.
- Next and Previous while paused move and stay paused.
- The bar says what it is doing in place of the time: **Opening…**, **Paused**, **Paused: headphones unplugged**,
  **Paused for another app's audio**, and, on the call after one, **Skipped 1 recording that couldn't be played** (or
  **Skipped 2 recordings…**).
- When it ends, the bar stays with how it ended until you press ✕ (**Close**) or start another playlist: **Finished · 41
  calls** (with **· 2 skipped** when any were), **Stopped** (stopped from the media controls), **Stopped: another app
  started playing**, **Stopped after 10 minutes paused**, **Couldn't play these recordings.** (none of them played), or
  **Couldn't start playing. Try again.** Stop playing in the app closes the bar at once.
- TalkBack reads **Playing 41 calls** once audio starts, and how the playlist ended, once, when you next see History; it
  does not talk over the calls as they change. While the on-screen keyboard is up, the bar hides (the media controls
  keep theirs).

A playlist holds on to no files: deleting a recording (from its sheet or Call recordings) and the storage limit go ahead
as if nothing played. A recording that is gone or was replaced by its turn is skipped, and DSD-neo reads its folder
again; one that does not open within 10 seconds is skipped too (also by **Play all parts**, which otherwise stops at a
part it can't play, and says **Skipped 1 recording that couldn't be played** under the part that plays next, or when the
play ends if no part plays after it); the recording playing when it is deleted plays to its end (Previous then finds it
gone and skips it, as Previous always opens the recording again). **Clear history** ends a playlist. Each recording is
opened in the background, apart from the controls, so storage that stalls never holds them up: Stop works at once, and a
recording stuck opening is skipped after its 10 seconds.

### Playlists in the background and on the lock screen

A History playlist keeps playing when DSD-neo leaves the screen or the screen locks, beside the live audio and a
running session. Android shows it in its media controls, in the quick settings and on the lock screen: the call's
name, its date and time and **Call 3 of 41**, with **Previous**, **Play**/**Pause**, **Next** and **Stop** (up to
Android 12L, Stop is in the expanded quick settings player), and a tap opens DSD-neo. Its notification channel is
**Call recordings**. The lock screen's media controls show the call's name and time, also on a secure lock screen.
Android shows these controls even when DSD-neo is not allowed to post notifications. Media buttons work too while a
playlist is open, with DSD-neo on screen or not: a headset's button pauses and resumes (pressed twice quickly, it goes
to the next call), and Bluetooth headsets and car systems can pause, resume and skip calls; a button pressed right
after another acts on what the first one did. With no playlist open, or while one is still starting, DSD-neo leaves the
media buttons alone, as before.

- **Pause** anywhere (the bar, the sheet, the notification, the lock screen, a media button or a headset tap) keeps the
  position and the notification, with Play to go on. A playlist left paused ends after 10 minutes (**Stopped after 10
  minutes paused**); moving with Next or Previous while paused does not add time, and neither does Play until a call
  is actually playing again: paused again while the next call is still opening, it ends on the same 10 minutes.
- Unplugging headphones pauses it (**Paused: headphones unplugged**).
- A phone call, a navigation prompt or another app's short sound pauses it, and it carries on by itself when that ends
  (**Paused for another app's audio**). Meanwhile the lock screen shows Play, which changes nothing; to keep it from
  carrying on, press **Pause** in DSD-neo or **Stop**. That pause counts towards the 10 minutes too. Resume pressed
  during a phone call stays paused (**Paused: another app has the audio.**).
- Another app starting to play music or video ends it (**Stopped: another app started playing**).
- **Stop** in the media controls ends it; History then shows **Stopped** on the bar until ✕. Hiding the media player
  (long-press it in the quick settings, where Android 13 and later offer **Hide**) stops it too.
- Swiping DSD-neo away from Recents ends the playlist and its notification. Back out of DSD-neo only leaves the
  screen, and the playlist plays on.

While DSD-neo is in the background its screens do not update; the bar and History catch up when you come back, and
the media controls are current all along. After a playlist ends, a media button no longer starts it again.

### Playlist limits

- If an SD card or USB drive, or the recordings folder itself, is removed, renamed or put back at the very moment
  DSD-neo checks its storage or starts listening (the recordings folder is chosen when a session starts, and every
  call in that session goes there), DSD-neo can get it wrong: that session's calls can be recorded into a second
  folder for the same system, or, if its folder was renamed away in that moment, may not be saved at all; a card
  swapped out and back can show its recordings as they were; and a card put back can take about a minute to show its
  recordings. A change DSD-neo noticed is normally put right at its next check of its storage, within about a
  minute; a swap it did not notice can leave the list out of date until it reads the storage in full again, for
  example after DSD-neo restarts.
- **Play all** and **Play from here** go by what DSD-neo knows of its storage. Pressed in the moment after the storage
  goes away (an SD card removed, the recordings folder renamed), before DSD-neo has noticed, a playlist can replace
  what plays and then end with "Couldn't play these recordings", as when files vanish just after a press. Storage that
  comes back is picked up within about a minute.
- A playlist holds no files, so the storage limit can delete calls that have not played yet: with Record calls on near
  the limit while an old backlog plays, the limit (oldest first) can take the next calls, which are then skipped.
- If Android closed DSD-neo while a playlist was still starting, it may show the **Call recordings** notification for a
  moment the next time it starts the playback service; nothing plays.
- The 10-minute timer counts the time the phone is awake. The end is also checked when the screen turns on and at
  every control, so a playlist left paused in a phone in deep sleep ends when you next turn the screen on.
- Which headset and Bluetooth buttons reach DSD-neo, and whether the media player can be hidden, depends on the
  phone and its Android version.
- A seek on the lock screen or in the media controls moves the call part playing when it arrives: one made in the
  instant a part ends lands on the next part.
- A Pause in the last fraction of a second of a part can let that part play to its end: the phone had already handed
  that audio on. The playlist stays paused on that part, at its end, and Resume goes on to what follows it; the same
  holds while another app has the audio (the part goes on once it is back), and for a recording played from its sheet.
  A part held at its end cannot be scrubbed from the bar or the sheet.
- If the phone's player takes more than 2 seconds to confirm a seek, the bar and sheet go on showing where the call
  was; the seek still shows once the player confirms it, unless you seek again before then, when the newer seek can
  show as done a moment before it is. Two seeks made within about a quarter of a second on a call's sheet can also
  show the first seek's position for a moment before the second lands.
- A button pressed on a car's screen or the lock screen in the instant you start another playlist can act on the new
  playlist instead.
- If the storage stops responding after a call has started playing (an SD card or USB drive that hangs), the
  playlist can wait on that call, keeping the phone awake, until you press **Stop**. Opening a call and starting it
  each have their own 10-second limit, but a call that stalls after it started has no time limit.
- While a call is still starting, Android 13 and later show a loading spinner in the media controls where Play and
  Pause would be, so there is no Pause there until it plays; **Stop** stays available, and a call that does not start
  within 10 seconds stops with an error.
- A call starts only once the one before it has gone quiet, also when you start another playlist or play a recording
  from its sheet over one, or play again after a playlist stopped or finished. If the phone's player for the call before
  stops answering, the new call stops with an error after 10 seconds, and the next one you play does not wait for that
  player again.

### Exporting and deleting

Settings → **Manage call recordings** opens **Call recordings**: one row per system, scan list and Explore, with its
count, size and dates. A row's menu has **Export as zip** and **Delete all for this system** (for this scan list, or
from Explore); **Export all** and **Delete all** sit below the rows. An export first asks for the range: **Today**,
**Yesterday**, **Last 7 days**, **Last 30 days** or **All**, by the day each call started on the phone's calendar. Then
the save picker opens. The ZIP holds one folder per system with its WAV files, stored without compression (voice
gains little from it, at a large CPU cost), so it is about as large as the recordings it holds; it has no size or count
limit. A progress line with **Cancel export** shows while it runs, one export at a time: **Export all** and a row's
**Export as zip** wait from the moment the save picker opens. On a phone with no save picker, the export (and **Save to
file**) goes to Download/DSD-neo ("Choosing files"), and the result names the file there: **Exported 12 recordings to
Download/DSD-neo as** the file's name (for Save to file, **Saved to Download/DSD-neo as** its name); TalkBack reads
that result out. Cancel still stops it until the file is finished, and a cancelled or failed export leaves nothing
there. When the file can't be saved anywhere, the screen (or the call's sheet) says why and the recordings are free
again, as they are when you back out of the picker or leave the screen while it is open. A recording deleted meanwhile
is left out, and the result says how many. Each recording is opened once and checked before it goes into the file: if
one was replaced by another file meanwhile, or the storage was disconnected and read again after you chose them (even
while the export runs), nothing is saved and the screen says **Those recordings changed. Export again.** (for Save to
file, **This recording changed. Save it again.**); DSD-neo reads that recording's folder again, so the next export
takes what is there now. While DSD-neo is still reading the recordings (just after the storage comes back), Export and
Save to file say **Recordings are still loading. Try again in a moment.** A recording that is playing on its own from
its sheet, being exported or still waiting for an rdio-scanner upload is deleted once it is free; one that Play all
parts or a History playlist plays is deleted at once, and plays on to its end.

### Storage limit

**Storage limit** is 1 GB unless you choose 250 MB, 500 MB, 2 GB, 5 GB or **No limit** (1 GB holds about 17 hours of
digital voice, or about 3 hours of analog FM). Over the limit, DSD-neo deletes the oldest recordings until they take 95%
of it, and Settings says how many it removed. A recording that is playing on its own from its sheet, being saved or
exported, or being uploaded is skipped (Play all parts and History playlists hold no files), and deleted once it is let
go if the recordings are still over the limit. A recording that a saved system plays as its file is never deleted for
the limit; it counts towards it. When such recordings, with those skipped for now, take more than 95% of it by themselves,
the others are held to the limit on their own. While Record calls is on and the phone has less than 200 MB free,
Settings warns. A full phone stops the call being recorded where it was, keeps what was written, and is reported;
recording starts again with the next call once there is room.

### Unfinished recordings

A recording that was still open when DSD-neo ended without stopping (it crashed, was force-stopped, or the phone shut
down) keeps its temporary `TEMP_…` name and may be cut short. **Call recordings** lists these under **Unfinished
recordings**: they count towards the storage limit, which removes them oldest first, and **Delete unfinished** deletes
them. They cannot be played or exported in the app; copy one from a computer if you need it. A recording that couldn't
be finished while DSD-neo ran (Settings says so) keeps its `TEMP_…` name too, and shows here after DSD-neo restarts.

### History in the background

History keeps every call heard while DSD-neo is in the background or the screen is off, however busy the system. Once a
second, a background thread reads the calls the decoder logged and writes new ones to a small file, which History takes
in when you come back, or at the next start if Android closed DSD-neo meanwhile. While that file cannot be written (the
phone is full), DSD-neo holds only the newest 508 calls it found, so History can miss older ones from that time.

### Exporting History

**Export…** on History saves the rows the list shows as a CSV file for a spreadsheet on a computer. The search and the
filters apply, so the file holds only what you see, newest first. The save picker suggests `Call history <date>.csv`
(the date is today's, as `yyyy-MM-dd`). On a device with no save picker, the file goes to **Download/DSD-neo** instead.
The result shows as a line under the buttons and is read out once by a screen reader: **Exported 12 entries.**,
**Exported 1 entry.**, **Exported 5 of 12 entries. The search and filters left out the rest.**, **No entries to
export.**, **The export couldn't be written. Try another location.**, or, for a save to the Download folder,
**Exported 12 entries to Download/DSD-neo as <name>.** (the singular for one entry) and its **5 of 12** form. The file
is built when you press **Export…**, so calls that arrive while the picker is open are not in it. See
[History file](../docs/csv-formats.md#history-file) for the columns. A History export is not part of a backup.

### Activity

During a session, **Activity** in the session menu lists what a trunked system's control channel says about its
radios, newest first: logins and logouts, talkgroup joins, denied and queued requests, radio commands (inhibit, stun,
kill and their answers) and status messages. It covers P25 Phase 1 and 2, DMR Tier III, NXDN Type C and TETRA. Each row
shows the radio (with its name when a list or an over-the-air alias names it on that system), what happened with its
talkgroup, the reason and the system it was heard on, and the time. A message the system repeats counts up on its row
(**×3**) instead of adding rows. Inhibit and kill commands are the only rows in colour. The pills at the top show one
kind at a time: **Logins**, **Talkgroups**, **Refused & queued**, **Radio commands** or **Other**.

A row says what was sent, never more: **Kill sent** means the system sent the command, not that the radio was killed.
Some of it never reaches a listener: what the control channel sends while the receiver follows a voice call isn't heard
(messages the voice channel itself carries still show), DMR and TETRA radios don't announce logging off, and whether a
radio carried out a command isn't sent. The list is for the session only: it is empty at the next start. It keeps the
newest 1,024 events; when more arrived while DSD-neo was in the background than it could keep, a row says **Earlier
activity was not kept** where they were.

### Extra decoder arguments the app refuses

DSD-neo decides where call recordings are saved and when they are deleted, so a start is refused, with a message that
names the option, when Extra decoder arguments contain:

- `-7` (the per-call WAV folder), `--wav-journal`, or `--rdio-api-delete-after-upload`. The storage limit does the
  deleting, so no file can vanish while it plays or exports.
- `-w` (record to one file) while Record calls is on: the two cannot run together.
- `-P` when there is no storage for call recordings, since it would record outside the app's folders.

A `-P` in Extra decoder arguments with Record calls off still records, into the session's own folder.

A scan list also owns its scan settings, so a scan list's start is refused when Extra decoder arguments contain one of
them: input, decoder and modulation options (`-i`, `-f`, `-m`), trunking and scan modes (`-T`, `-Y`, `-C`,
`--trunk-scan`, `--p25-bandplan`, `--iq-replay`), and the switches of the list's **Voice only** and **Skip silent
channels** checkboxes: `--scan-voice-only`, `--no-scan-voice-only`, `--scan-skip-silent` and `--no-scan-skip-silent`.
Any option that starts with one of them is refused too, such as `-fa` or `--trunk-scan-dwell-ms`, except
`--scan-skip-silent-ms <ms>` (or `--scan-skip-silent-ms=<ms>`): the checkbox does not set how long the check reads,
so Extra decoder arguments may set it for the whole session, and the decoder checks its range. This refusal says
only that a prohibited option is present. A saved system's own Extra decoder arguments still take the four scan
switches, since a saved conventional system can run `-Y`.

### Record and Listening

A talkgroup that is not tuned (**Listening** off) records nothing, and its talkgroup list file cannot keep a Record
setting for it. So the editor shows Record off and disabled while Listening is off, and turning Listening back on turns
Record back on. Switch Record off again before **Apply** if that talkgroup should stay unrecorded.

### Limits

- Only DSD-neo should record into its Call recordings folders. Another decoder writing there while DSD-neo runs would
  have its temporary files treated as unfinished recordings.
- Encrypted calls record only as far as DSD-neo can play them, as before: a call it decrypts is recorded, and one it
  cannot decrypt records nothing; its History row shows ENC without a recording.
- A backup carries the Record calls, Only unknown talkgroups, Analog pause hold, NFM pre-roll and Storage limit
  settings, never the recordings. A restored Storage limit lower than what the recordings on the phone take removes the
  oldest of them when DSD-neo next opens.

## Record I/Q

**Start and record I/Q**, in a saved system's **More** menu on Listen, starts the system and saves its receiver's raw
signal (its I/Q samples) to replay later, the files `dsd-neo --iq-capture` writes: a `.iq` data file and its `.iq.json`
description. It is offered for a system that plays on an RTL-SDR, an rtl_tcp server or an Airspy, and records in the
receiver's own sample format (8-bit for an RTL-SDR, 32-bit float for an Airspy).

- A capture belongs to the start that made it: nothing restarts to begin or end one. It ends when listening stops (Stop,
  the notification's Stop, or any end of the session), at its limit, or when the decoder has to end it. Every other
  start records nothing: Retry, a site switch, GPS roaming, a receiver change and a restart for a setting.
- The action is greyed out, with the reason, while a session runs (stop listening first) and when an ordinary start of
  the system would be refused. A recording start carries nothing typed: the action works only when the system's
  **Extra decoder arguments** and the ones in Settings are both empty, and the system's decode mode is one of the
  modes the editor offers; otherwise the reason says which field to clear. For an RTL-SDR or Airspy on USB it is greyed out until DSD-neo has
  access to that receiver: start listening to the system once, then start recording. A recording start never waits on
  a USB permission prompt. It is not offered on a card that asks which of several sites to play.
- While it records, **Radio → Record I/Q** shows how long it has run, its size and its limit, and that stopping
  listening finishes the capture. At the limit it says **Limit reached** with the size, here and in the capture list;
  how long it recorded is shown once listening stops and the finished file is read. **Settings → I/Q captures → Capture limit** sets the limit: 256 MiB, 512 MiB, 1 GiB
  (the default) or 2 GiB. At the limit the capture stops growing and listening goes on; stop listening to finish the
  file. A capture does not start when the phone has less free storage than the limit plus 200 MiB, or when the free
  space cannot be read; Listen says so, and the capture's empty folder lists as Did not start. An RTL-SDR at the default bandwidth writes about 3 MB a second, so 1 GiB lasts
  about 6 minutes; an Airspy writes 20 MB a second or more.
- A capture the decoder has to end early (a retune that changes the receiver's sample rate, a restart of the receiver)
  says why, and the file is kept; once finished, its row in the capture list says so too, until DSD-neo is closed (a
  rate change's reason stays for good: the file records it). If DSD-neo's window was closed and opened again meanwhile,
  the row says only that it ended early. While a capture is being written, its row shows no frequency or length. When the file stops growing for 5 seconds below its limit (a full or failing
  storage), the row says that no samples are being saved.
- Typing `--iq-capture`, `--iq-capture-format` or `--iq-capture-max-mb` into Extra decoder arguments refuses the start:
  use Start and record I/Q. A File source cannot play a capture either, whatever its decode mode: picking a `.iq` or
  `.iq.json` file as a system's recording says so and keeps the file it had. Only `--iq-replay` typed into its extra
  decoder arguments replays one.

**Settings → I/Q captures → Manage I/Q captures** lists each capture with its start, frequency, length, size and state:
Complete, Recording, Interrupted (listening stopped before the file was finished), Incomplete (one of its two files is
missing), Did not start, Not checked (its description is longer than DSD-neo reads to check one), or Unreadable. A
capture is deleted from its row, both files at once. A complete capture can
always be deleted; any other can't while listening is on, since it may be the one being written, nor one whose start
is still under way. DSD-neo deletes no
capture on its own. Captures are in
`Android/data/io.github.arancormonk.dsdneo/files/IQ-captures/`, a folder each (a capture an earlier version made in
`I-Q captures/` is still listed there), which a computer reaches over USB as it
does call recordings (the app's private storage when shared storage is away). The description names the receiver it
came from: the dongle's serial number, or the rtl_tcp server's host and port. A saved or shared capture keeps it. The
capture limit stays on this device: a backup carries neither it nor the captures.

A complete capture's row also offers:

- **Save as ZIP…**: one ZIP holding the two files under their own names, written where you pick (or to
  `Download/DSD-neo` when no picker can ask), with its progress and **Cancel save** on the screen. Unzip it on a
  computer and replay the `.iq` file with `dsd-neo --iq-replay`. Both files must be the ones the list checked, and are
  checked again before and after each is copied and before the ZIP is kept: if either is gone, replaced, changed or
  cut short, the save fails. Saving over an existing file replaces it, and if the save fails that file may be
  incomplete or gone. A file rewritten in place, keeping its size and time, and put back before its last check is not
  told apart, as file contents are not compared. A capture whose ZIP would be 4 GiB or more is not saved (share its
  files instead). One save or export runs at a time, call recordings' included: Save says so instead of asking where.
  A save that ends while the screen is closed is said on Settings → Manage I/Q captures until you open the screen
  again.
- **Share…**: both files to another app, read-only, straight from the capture's folder with no copy. The capture can
  still be deleted afterwards; an app that opens a file after that gets an error.

Any other capture (recording, about to record, ended but not yet finished, interrupted, incomplete, not checked, or
unreadable) offers Delete alone, and a capture being saved or shared is not deleted until that ends.

## Map

**Map** in the session menu, or the **Map** button at the top of History, shows where radios that sent their position
are. A History row with a position also has **Show on map** in its detail sheet; Back from the map opens that row
again. The map keeps its radios after Stop, for as long as the app runs, so History's **Map** button still reaches
them.

Each radio is a marker with a trail of its last positions. What a marker looks like says how much to trust it, and the
detail sheet and the List say the same in words:

- A faded marker is an older position. The pills at the top show only the last 15 minutes, the last hour, or all.
- A dashed outline is a radio that is not confirmed (its ID was hidden or not checked). It gets no trail and no name,
  and each of its reports is a point of its own, so it can be shown on the map but not followed.
- An empty ring is a position that may be old or invalid: the radio reported that it may have no current fix.
- A double outline and a dashed trail mean the report's format is not confirmed by a published specification.
- An emergency is in the alert colour with the word **Emergency** in its label. The radio you picked is in cyan.

**List** shows the same radios as rows, with every state in words, and your own dot as a row of its own (where it is
and how accurate). A screen reader uses the List; the map itself is not read. Every map action has a button: zoom in
and out, **Show every radio**, **Locate me**.

### Map tiles

Until you turn tiles on, the map is a plain grid and the app sends nothing. **Load map tiles** (on the empty map, or in
the prompt on the map) or the switch in **Map settings** (the menu at the top right) turns them on. The prompt and the
settings name the server first: OpenStreetMap's (`tile.openstreetmap.org`) unless you enter another `https://` address
for PNG tiles with `{z}`, `{x}` and `{y}` in it once each, and the attribution that server asks for. OpenStreetMap's
own tiles always need **© OpenStreetMap contributors** in the attribution. The attribution stays at the bottom of the
map, above any open sheet, and for OpenStreetMap it opens its copyright page.

With tiles on, the app asks the server only for the tiles of the area on screen, over HTTPS, with the User-Agent
`dsd-neo/<version> (+https://github.com/arancormonk/dsd-neo)`. The server sees which area you look at, your IP address
and that User-Agent (see `PRIVACY_POLICY.md`, "Map"). It never gets positions, radio IDs or anything else the app
decoded. Tiles of areas you looked at by hand are kept in the app's cache, each with the time it was fetched or last
shown, until newer tiles push them out (up to 50 MB) or the cache is cleared. They follow the server's cache rules, or 7
days when it gives none. Once your own position has placed the map (Locate me, Follow my position, **Show every radio**
when it took in your dot, or a map that opened around you), the tiles of the rest of that run of the app stay in memory
and are never written to the cache. There is no download for offline use: OpenStreetMap's tile policy does not allow it.
When the server cannot be reached, a small line on the map says **Map tiles unavailable — retrying** and the app tries
again later, waiting longer each time (up to 5 minutes). A tile the server does not have stays blank, and the rest still
load. If the server sends something other than PNG tiles (or PNGs larger than 512×512), the line says **The tile server
sent no PNG tiles the map can use. Check Map settings.**

### Your own position

When location is allowed, the map opens on your position, close enough to see the streets around you: with precise
location on your saved location at once, then on a fresh fix it asks for without a prompt. **Locate me** asks for your location again, puts
the dot there and zooms in to it. If DSD-neo only has approximate location, Locate me first offers precise location; kept
approximate, the map zooms to show the whole area you may be in and says **Your location is approximate. Allow precise
location for a closer fix.**, with a Settings button. The fix is saved like the nearby-site chooser's and dropped after
24 hours. With precise location, press the button again while the map is still on the dot to **Follow my position**:
the map then moves with you, only while the map is on screen. With approximate location the button stays Locate me, so
each press finds you again. With the phone's location switched off, the map opens as without location and Locate me
says **Location is off on this device.**, with a Settings button. Leaving the map, moving it by hand or
pressing the button a third time stops it, and those live positions are never saved. Nor are the map tiles fetched
around you: they stay in memory (see "Map tiles"). Without precise location the map says **Live position needs precise
location.** When the phone has had no new fix for a minute (a tunnel), the dot stays where it last was, distances say
**from your last known position**, and the map says **Finding your position…** until a new fix comes. Showing another
radio, a History row's position or your located dot stops any follow first, so the map stays where you asked.

### What the map keeps

The map remembers, on this phone only, whether tiles are on, the tile server and its attribution, the age filter and
the area you last looked at. None of these go into a backup, and a restore leaves them as they are. Leaving the map
and coming back shows it as you left it. The saved area is never one centred on you: once Locate me, Follow my
position or **Show every radio** has used your dot, or the map opened around you, the map saves no area for the rest
of that run of the app. The saved area is only where the map opens when location is not allowed; without one it
shows every radio. Following a radio is never saved. Tracks are kept in memory
only; History rows keep their own position.

## Backup and restore

Settings → **Backup** saves your setup as one encrypted file, to keep a copy or to move it to another phone.

This section is about the phone. In the desktop window the same is under Settings → **Backup and lists**, and a restore
there asks whether to add the backup to the lists that it shares with the terminal program or to replace everything. It
is done at once, without closing the window.

A backup carries your saved systems (with their saved keys), scan lists, imported files (channel maps, talkgroup lists,
key files, band plans, source ID lists, trunk scan targets, and the companion files bundled with them), decryption
profiles with their keys, Signal search ranges and permanent avoids, and your settings, including the app-wide Extra
decoder arguments, Settings → **Receiver** (see [App receiver](#app-receiver); a backup from a version without it
restores **As saved**) and the RadioReference username and application-key override.

It does not carry: call history, the talkgroups saved systems remember (see
[Remembered talkgroups](#remembered-talkgroups); a restore keeps the phone's own for each saved system the restored
setup still has, and removes the rest), call recordings, replay recordings (the files replay systems play), Signal search's
detection history, diagnostics, the last location fix, whether GPS roaming is on (its two distances are carried), the
Listen tab the phone opens on and the order Listen sorts saved systems in (each phone remembers its own, and a restore
keeps them), the receiver the running session started on (the phone's own record, which a restore keeps), the Map
settings, age filter and saved map area (a tile server address can hold a key; a restore keeps the phone's own) and
first-run state. A remembered RadioReference password ([Remembered RadioReference
password](#remembered-radioreference-password)) is no setting and stays on the phone, so it is never in a backup.
Generated scan-list CSVs and compiled decryption files are not carried either; the restoring phone makes them again,
and neither are temporary files an import left behind in a bundle folder (only when nothing uses them). An imported
file is carried whatever it is called. A
file that a saved system, scan list or profile names outside DSD-neo's imported files cannot be carried: the export
leaves that reference out and lists it under **Not included** on the Settings card.

### Exporting

**Export backup** works while listening too. Type a passphrase of at least 8 characters twice (**Show passphrases**
reveals both fields), then **Encrypt**. The save picker opens with the name `dsd-neo-backup-YYYY-MM-DD.dsdbak` (on a
phone with none, the backup goes to Download/DSD-neo; see "Choosing files"); keep DSD-neo open until Settings reads
**Backup saved.** (**Backup saved to Download/DSD-neo as** the file's name, when it went there). When the picker fails
and the backup has nowhere to go, it is thrown away and the Settings card says why. The passphrase is the only way to
open the backup. DSD-neo keeps no copy of it, and a forgotten passphrase cannot be recovered or reset. A running session
keeps adding to its talkgroup lists; if a file changes while the backup is being made, the export stops with **Your
setup changed while the backup was being made. Try again.**

If one of the lists a backup carries, or your settings, can't be read, **Export backup** stops before asking for a
passphrase and names each one, for example **Saved systems can't be read, so no backup was made. Save a change to
Saved systems, then back up again. That backup holds only what DSD-neo shows now.** A backup would hold that list
empty or cut short, and restoring it would replace what the phone has. Saving a change to the list writes it again
(a file DSD-neo couldn't read when it opened is first kept aside, under a name ending in `.unreadable-1` or the next
free number);
for settings, restart DSD-neo instead. The backup made after that holds only what DSD-neo shows then, never the kept
file, and a restore never touches kept files.

### Restoring

**Restore from backup** replaces this phone's setup with the backup's, so stop listening first (the row reads **Stop
listening to restore** until then). Pick the file in the file picker, or in DSD-neo's file browser (see
[Choosing files without a file picker](#choosing-files-without-a-file-picker); it lists `.dsdbak` files, and Show all
files the rest, since DSD-neo checks the file's contents, not its name), or open the file from another app with Open
with or Share (see "Opening files from other apps"), and enter its passphrase. Back from the browser's list of places
ends the restore, as backing out of the picker does. A wrong passphrase reads the same as a file damaged on the way
(**Wrong passphrase, or the file is damaged.**). When the file itself is the problem (not a DSD-neo backup, made by a
newer DSD-neo, too large, damaged, or unreadable), **Choose another file** opens the picker (or the browser) again and
takes only the file picked there. When the device has no picker, the browser opens instead; when the picker fails
otherwise, either time, the restore stops, the Settings card says why, and **Restore from backup** starts over.
DSD-neo checks the whole backup before it changes anything. An imported file this phone cannot read (a channel map whose
companion files it refuses, say) is left out of the restore rather than refusing the whole backup; whatever named it
loses that reference. Then it asks **Replace your setup?** with the backup's date, app version and counts, how many
replay systems will need their recording chosen again, how many systems carry extra decoder options, and what is **Not
included** (what the export could not carry, and files left out on this phone).

**Replace and close** closes DSD-neo. If DSD-neo is still stopping a session, the confirmation says so and stays open:
confirm again in a moment, or **Cancel** to drop the restore. Open DSD-neo again: the restore is applied before
anything is loaded, and Home shows the result until you **Dismiss** it:

- **Backup restored**, with what the phone now has and what was not included.
- **Restore not applied. Nothing was changed.** Your previous setup is intact.
- The decoder was busy, or there was not enough free storage: the restore waits for the next start, and **Discard
  restore** drops it instead.
- **Restore couldn't finish.** Neither finishing nor undoing it worked, and DSD-neo tries again at the next start. Free
  some storage and reopen DSD-neo.

While a confirmed restore waits (DSD-neo could not close itself, or the restore was put off or could not finish),
Settings → Backup shows **Restore is ready** with **Cancel restore**. Once a restore has started changing files, nothing
can stop it: neither **Cancel restore** nor **Discard restore** is offered, Settings and Home say the restore is
part-way through, and reopening DSD-neo finishes or undoes it.

A backup never carries recordings, so each replay system arrives without its file: open it with Edit and choose the
recording again (until then, starting it says its recording is missing). The copy of a recording DSD-neo made for a
replay system stays in `files/replays/` after a restore, and is not deleted later either. A restore replaces the old
setup as a whole: its saved systems, scan lists, decryption profiles, settings, Signal search ranges and permanent
avoids, and the imported files it used (generated scan-list CSVs and compiled decryption files are made again). It never
deletes a recording or any other file the old setup did not use. When such a file holds a name an incoming file needs,
the incoming file takes a free name instead (`group (1).csv`) and the restored lists point to it. Call recordings stay,
but the restored Storage limit applies to them: when it is lower than what they take, the oldest are removed once
DSD-neo opens again. Signal search's detections stay too, under the backup's two limits (Settings > Signal search). A
limit the backup does not carry, because an earlier version made it or that limit was never changed, is set back to its
default: the newest 1,000 detections, or no age limit.

**Restore only backups you made or trust.** A backup carries every setting, and extra decoder options run exactly as
typed: a crafted backup could, for example, send decoded audio to someone else's server. The confirmation therefore
counts the systems that pass options of their own (anything in their Extra decoder arguments, or a decode mode the app
itself never writes) and says when the app-wide Extra decoder arguments are set. Review them after restoring a backup
you did not make.

Limits:

- Paths typed into Extra decoder arguments are restored as typed; DSD-neo does not adjust them for another phone.
- Paths written inside CSV files are restored exactly as they are. Companion files that an import bundled are named by
  relative paths, so they keep working; a channel map that names a companion by its full path is listed under **Not
  included** when you export. Only the files the decoder reads count: a key column on a row with no channel number
  (and no options) names nothing, so it is not listed.
- The file is encrypted with AES-256-GCM under a key that scrypt derives from the passphrase (N = 2^16, r = 8, p = 2,
  about 64 MiB of memory per attempt). That slows guessing; it cannot protect a short or common passphrase.
- Older DSD-neo versions left out imported files whose names start with `.import` or `.staged-`. A backup made by one
  of them does not hold those files, so restoring it cannot bring them back. Those older versions also refuse a newer
  backup that holds such a file, as damaged: restore it with a current version.
- The sealed backup file is at most 64 MiB. Inside it: up to 4096 files of up to 32 MiB each, and up to 4096 entries
  of each kind (saved systems, scan lists, imported files, profiles, ranges).
- Google Drive has not been tested as a place to save or restore: it cannot be exercised on the test emulators. If it
  fails, save the backup to the phone first, or copy it there before restoring.
- If DSD-neo reopens while its decoder is still running in the background, a confirmed restore waits for a start
  without a running decoder. If that restore had already started changing files (it was interrupted, or could not
  finish), the setup you use meanwhile is partly restored, and changes you make to it can be overwritten when the
  restore completes.
- If DSD-neo cannot delete the restore's own "ready to apply" marker once the new setup is in place, the restore
  counts as couldn't finish rather than being undone: undoing it would end by deleting that same marker, so it could
  not finish either. The next start applies the restore again, which changes nothing that is already in place, and
  deletes the marker then.
- If a part-way restore's undo record is damaged (only tampering or storage corruption can do that, and the settings it
  keeps are checked too), every start says the restore couldn't finish and nothing can cancel it. The way out is to
  clear DSD-neo's storage in Android's app settings, which erases all of its data, and then restore the backup again.
- A channel map you updated with companion files keeps its own file beside the folder of companions and names that
  folder in its contents, which a restore never rewrites, so the folder cannot take a free name. If a folder of the
  same name, left by an earlier import, is already on the phone, the restore fails, changing nothing (**A folder left
  by an earlier import is in the way of a restored channel map.**). Clearing DSD-neo's storage in Android's app
  settings removes that folder, along with all of DSD-neo's data (call history, call recordings and replay recordings
  included); then restore the backup again.
- A restore always fails, changing nothing, while one of DSD-neo's own list files is a symbolic link. DSD-neo never
  makes one; only something with access to its private storage (root, or `adb` on a debuggable build) can, and
  clearing DSD-neo's storage removes it.

## Password managers

The RadioReference sign-in forms (the import screen and Settings → Account) are offered to the phone's autofill
service, as a username and a password field; what that looks like and its limits are in [RadioReference
import](../docs/radioreference-import.md) "Password managers (Android)". Qt draws its own text fields and describes
none of them to Android, so `SignInAutofill.kt` puts a host view of its own behind Qt's layout and describes the two
fields as its virtual children, with `SignInAutofillState.kt` deciding what the Autofill Framework is told;
`QtCursorHandle.kt` takes Qt's text cursor handle off the screen before each request, since some services refuse a
request whose structure has that second window. The C++ side is `DecoderHostAndroid`'s `signInAutofill*` overrides,
and a fill comes back through `DsdNative.nativeSignInFilled`. No value is logged on the way; `docs/code_map.md`
"Sign-in autofill" has the contract.

## Remembered RadioReference password

**Remember password** on the RadioReference sign-in forms keeps an accepted password for the next start; what the user
sees is in [RadioReference import](../docs/radioreference-import.md) "Remember password (Android)". `SavedPassword.kt`
seals it with an AES-256-GCM key in the Android Keystore (alias `rr_password_v1`, no user authentication, no StrongBox)
and `SavedPasswordVault.kt`, plain Kotlin that runs on the JVM, holds the record and its rules. The record is
`rr_password.bin` in the no-backup folder, which Android's backup and its phone-to-phone transfer always leave out;
`allowBackup="false"` alone does not stop the transfer on Android 12 and later. The C++ side is `DecoderHostAndroid`'s
`savedPassword*` overrides, answers come back through `DsdNative.nativeSavedPassword`, and `docs/code_map.md` "Saved
RadioReference password" has the contract.

## Build

Prerequisites:

- Android SDK with build-tools and platform 36
- NDK r28c (`28.2.13676358`), retained by this tree's CI; Qt 6.11's published
  support matrix recommends r27c, so a further NDK upgrade needs separate validation
- JDK 21 for the build tools (Java source/target compatibility remains 17)
- Qt 6.11.3 `android_arm64_v8a` kit **and** the matching host kit (`gcc_64` on Linux)
- vcpkg (the repo's manifest and overlay ports cross-compile mbe-neo, OpenSSL,
  libsndfile, Codec2 and libcurl)
- a host C compiler: Codec2 builds `generate_codebook` for the build machine and
  runs it to generate its codebooks, so a container without one cannot build it

```sh
export VCPKG_ROOT=$HOME/vcpkg
export ANDROID_SDK_ROOT=/opt/android-sdk
export ANDROID_NDK_ROOT=$ANDROID_SDK_ROOT/ndk/28.2.13676358
export QT_ANDROID_ROOT=$HOME/Qt/6.11.3/android_arm64_v8a
export QT_HOST_ROOT=$HOME/Qt/6.11.3/gcc_64

cmake --preset android-app
cmake --build --preset android-app -j          # builds the apk target
```

The APK lands at `build/android-app/android/android-build/dsd-neo-app.apk` and is
unsigned; see [Release signing](#release-signing) for signing and installing it.

CMake is the outer build: vcpkg chainloads Qt's `qt.toolchain.cmake`, which
chainloads the NDK toolchain, and androiddeployqt generates and drives the Gradle
project from `android/package/`. `android/package/build.gradle` is a vendored
copy of Qt's androiddeployqt template — files in `QT_ANDROID_PACKAGE_SOURCE_DIR`
override the Qt template — carrying release R8 optimization and the per-artifact
native-library packaging described under [Google Play](#google-play-the-app-bundle); re-diff it against
`<Qt>/android_arm64_v8a/src/android/templates/build.gradle` whenever the pinned
Qt version changes.

### Release optimization and JNI

Both release APKs and AABs enable R8 code optimization, obfuscation, code shrinking
and Android resource shrinking with `proguard-android-optimize.txt`. Debug builds
remain unminified. R8 affects Java/Kotlin DEX code; the native decoder and Qt `.so`
libraries have their own CMake/compiler optimization settings.

`android/package/proguard-rules.pro` preserves the exact Kotlin methods called by
name from `decoder_host_android.cpp` and the `DsdNative` JNI bindings. Add a matching
rule whenever adding a native upcall. `qt-rules.pro` preserves Qt's native method
registration, `UsedFromNativeCode` annotations and the unannotated bridge types and
methods in Qt 6.11.3. Re-audit it on a Qt upgrade: annotations alone are incomplete.
The app also calls one Qt method by name: `QtDisplayManager.handleScreenDensityChanged`,
Qt's registered native, to hand Qt a display-size change (`docs/code_map.md`
"Display size (density)"); the native-method rule keeps it and the artifact check
verifies it.
This includes the `relativePath`, `size` and `isDir` fields of
`QtApkFileEngine.JFileInfo`: native plugin discovery reads them when libraries stay
inside Play's APK splits. Removing or renaming them prevents the Android platform
plugin from loading even when the standalone APK launches successfully.
`res/raw/dsdneo_keep.xml` protects the resources Qt loads by name, including the
library arrays androiddeployqt generates. QML and `.rcc` assets are separate from
Android resource shrinking.

CI checks the actual release DEX definitions against the app's C++ JNI calls,
selected Qt upcalls and instance fields, and Qt class names referenced by the packaged native libraries.
It requires R8 compiler markers, a nonempty mapping, and, for an AAB, the embedded
`BUNDLE-METADATA/com.android.tools/r8.json` with optimization and shrinking enabled.
The check prints total uncompressed DEX bytes and the bundle's R8 statistics:

```sh
python3 tools/check_android_r8.py path/to/release.apk \
  --dexdump "$ANDROID_SDK_ROOT/build-tools/36.0.0/dexdump" \
  --mapping build/android-app/android/android-build/build/outputs/mapping/release/mapping.txt
python3 tools/check_android_r8.py path/to/release.aab \
  --dexdump "$ANDROID_SDK_ROOT/build-tools/36.0.0/dexdump"
```

Keep `mapping.txt` from each distributed APK to retrace Java/Kotlin crash reports
and the main-thread stacks in diagnostics ("Main-thread watchdog"). Release builds
keep line numbers (`-keepattributes SourceFile,LineNumberTable`, with every source
file name replaced by `SourceFile`), which at minSdk 29 costs no DEX size.

A Kotlin compiler warning in the app's sources fails the build (`allWarningsAsErrors`
in `android/package/build.gradle`). Android lint is a run of its own, after an APK
build; `lint {}` in the same file says which findings fail it:

```sh
tools/android_lint.sh            # or: tools/android_lint.sh <android-app build dir>
```

It runs `lintRelease` in the generated Gradle project twice, for the side-loaded APK
and, with `-PplayPackage`, for the Play bundle, whose manifest differs, and prints
what it finds. It refuses a project made from other sources than `android/package`
holds now.
CI saves the mapping and other R8 reports as `<APK artifact name>.r8` before building
the AAB (90 days for tags, 30 otherwise); archive release mappings before expiry.
An AAB includes its own mapping at
`BUNDLE-METADATA/com.android.tools.build.obfuscation/proguard.map`.

Before publishing an optimized release, exercise it on a device: cold launch,
start/stop/restart decoding, background notification and screen modes, RTL-SDR and
Airspy USB permission/attachment, file import and backup/restore, diagnostics
sharing, and location permission/fix/cancellation. Artifact checks do not exercise
Android lifecycle behavior or every Qt native upcall.

See Android's [R8 configuration guidance](https://developer.android.com/topic/performance/app-optimization/enable-app-optimization),
[JNI keep rules](https://developer.android.com/topic/performance/app-optimization/keep-rule-examples#java-native-interface-jni)
and [DEX optimization measurements](https://developer.android.com/topic/performance/issues/code-optimization).

### Package staging

androiddeployqt is pointed at a staged copy of that directory
(`build/android-app/android/package`) rather than the source tree, because it
packages nothing else and the APK has to carry the same license/notice set as
every other release asset. `cmake/stage_android_package.cmake` copies
`android/package/` plus `LICENSE`, `COPYRIGHT`, `THIRD_PARTY.md` and the vendored
notices into `assets/doc/dsd-neo/`, and runs on every build, so edits under
`android/package/` reach the APK without re-running CMake. Add new package files
to `android/package/` as usual — never to the staged copy, which is overwritten.
Keep them real files: a symbolic link in `android/package/assets/doc/dsd-neo/`,
or on the way to it, `android/package/` or the staged package folder itself
included, fails the staging, which writes nothing through a link. So does a link
among the notices it copies (the repository's `legal/` and `LICENSES/` and
mbelib's installed notices).
A file there at the path of a staged notice, or under it, is left out: the
notices always come from the repository, the build and mbelib, whatever the
file's timestamp.
The staging also writes `assets/doc/dsd-neo/notice-index.txt`, the list of every
file in that folder; the app's "Open source licenses" screen lists the files it
names, after the location of the Qt source code, and opens one at a time; a
package file at that path or under it is left out. The
folder is staged afresh on every build, so a notice dropped from a record's map
leaves an incremental build's APK and index as it leaves a clean build's.

Release builds (`Release`, `RelWithDebInfo`, `MinSizeRel`) leave Qt's QML debugger
and profiler plugins (`qmltooling`) out of the APK; a `Debug` build keeps them for
QML debugging.

For a headless CLI binary (no UI, no APK) use the `android-arm64-release` preset;
it needs only `ANDROID_NDK_HOME` and `VCPKG_ROOT`.

### App identity

The launcher shows **DSD-neo**, from `@string/app_name` in
`android/package/res/values/strings.xml`. That indirection only works because
`android/CMakeLists.txt` sets `QT_ANDROID_APP_NAME` and `QT_ANDROID_APP_ICON`:
without them androiddeployqt substitutes the CMake target name into
`android:label` and deletes `android:icon` outright, so the app installs as
`dsd-neo-app` with the stock Android robot.

The version surfaces both come from `GIT_TAG`, the same `git describe` string the
CLI banner and terminal UI header print — the Qt UI shows no version of its own,
so `android:versionName` is all the app has:

| build | `versionName` | `versionCode` |
| --- | --- | --- |
| tag `v2.5.1` | `2.5.1` | `20501000` |
| nightly, 6 commits later | `2.5.1-6-gfa336d4` | `20501006` |
| next tag `v2.5.2` | `2.5.2` | `20502000` |

`PROJECT_VERSION` only moves at release time and the tag sits on the bump commit
itself, so deriving the code from it alone would give every nightly in a release
window the same code as the release it follows — installable, but invisible to
anything that compares version codes to detect an update. Scaling the release
code up and adding `git describe`'s commit distance keeps tagged builds round,
lets nightlies increment, and has the next release clear every nightly before it.

Minor and patch are assumed to stay below 100 and a release window below 1000
commits; configure fails loudly if the latter is ever exceeded. The scheme tops
out at major version 210, against the platform's 2100000000 ceiling. A tarball
with no git metadata falls back to the plain release version.

The launcher, themed, notification and splash bitmaps under
`android/package/res/mipmap-*` and `res/drawable-*` are generated from
`images/dsd-neo.png` and committed — the Android CI job has no ImageMagick, and
androiddeployqt packages `res/` as-is. Regenerate them only when the logo
changes:

```sh
tools/gen_android_icons.sh
```

The hand-written pieces live alongside them: `mipmap-anydpi/ic_launcher.xml`
(the adaptive icon, including the Android 13 `<monochrome>` layer),
`values/colors.xml` (the one near-black backdrop the transparent logo is drawn
on), `drawable/splash.xml` and `values{,-v31}/themes.xml`.

The NDK, SDK platform, build-tools and Qt versions CI builds against are pinned in
`tools/ci-dependency-pins.env` (`ANDROID_NDK_VERSION`, `ANDROID_COMPILE_SDK`,
`ANDROID_BUILD_TOOLS_VERSION`, `ANDROID_QT_VERSION`); that combination is the one
the tree is known good with. Two of them are audited pins, not minimums (#782), and
`ANDROID_A11Y_BRIDGE_JVM` fails as soon as either moves, until its audit is done:

- **Compile SDK.** `android/CMakeLists.txt` compiles against exactly android-36
  (`QT_ANDROID_COMPILE_SDK_VERSION`), the platform the activity's `configChanges`
  list was audited for, and it must equal `ANDROID_COMPILE_SDK`. A new platform
  usually defines a new configuration flag, and a flag missing from the list
  restarts the app (see "Known limits"), so a bump starts by comparing the new
  platform's flags with the list (`launch_policy` in `tests/android/run_jvm_tests.py`
  says how).
- **Qt.** The accessibility bridge gate and the launch policy depend on how Qt 6.11.3
  reads its accessibility variable and restarts the process. A Qt bump re-audits
  both: run the "Qt upgrade checks" in `docs/code_map.md` again, then make
  `LaunchGuard.QT_RESTART` name the new version. The test reads the CI pin only; a
  local build with another Qt kit has not been through those checks.

## Continuous integration

Three jobs keep this path from rotting, none of which needs a device. They run on
pull requests as well as pushes to `main`:

- **`android-ci` / arm64 CLI (NDK cross build)** — cross-compiles the headless
  `android-arm64-release` preset: engine, AAudio backend, and the vendored libusb
  and librtlsdr below. Asserts the binary is AArch64 with 16 KB page alignment.
- **`android-ci` / APK (Qt Quick app)** — builds the `android-app` preset through
  androiddeployqt, signs the APK, then unpacks it and asserts the same alignment
  for every packaged `.so` (ours and Qt's), that `arm64-v8a` is the only ABI
  inside, that every `.so` is Deflate-compressed with the manifest extracting at
  install (the AAB check asserts the inverse for Play — see
  [Google Play](#google-play-the-app-bundle)), that the license files are
  present, and that the launcher identity is intact (label `DSD-neo`, a declared
  icon, a non-placeholder version code and the icon/splash/theme resources). The APK is uploaded as a build
  artifact, and on `main` and release tags the `Publish APK` job attaches it to a
  release (see [Release signing](#release-signing)). On `main` and release tags
  the same `build-apk` job also builds and signs the Play bundle — the `Publish
  APK` job never touches it, and a separate `AAB status` check reports bundle
  failures (see [Google Play](#google-play-the-app-bundle)).
- **`linux-ci` / android shape (headless, forced radio pipeline)** — the same
  option set on the host without an NDK, and deliberately without PulseAudio or
  ncurses installed. This is the only place the Android configuration gets test
  coverage: `--iq-replay` needs the radio pipeline, so the `DECODE_IQ_*` cases
  only register when it is forced on.

`tools/check_android_elf_alignment.sh` is the alignment check and runs locally
against any ELF (it finds `llvm-readelf` in `$ANDROID_NDK_HOME`):

```sh
tools/check_android_elf_alignment.sh build/android-arm64-release/apps/dsd-cli/dsd-neo
```

What CI does not cover is everything that needs hardware — decoding, audio, the
USB descriptor path, and battery/thermal behavior are verified by hand on a
device.

## Release signing

androiddeployqt emits a release APK that Gradle leaves **unsigned**
(`build/outputs/apk/release/android-build-release-unsigned.apk`, copied alongside
it as `dsd-neo-app.apk`), and an unsigned APK cannot be installed. Sign it with
the release keystore before pushing it to a device:

```sh
"$ANDROID_SDK_ROOT/build-tools/$ANDROID_BUILD_TOOLS_VERSION/apksigner" sign \
  --ks /path/to/dsd-neo-release.jks --ks-key-alias "$ANDROID_KEY_ALIAS" \
  --out /tmp/dsd-neo-app.apk \
  build/android-app/android/android-build/dsd-neo-app.apk
adb install -r /tmp/dsd-neo-app.apk
```

The alias is whatever the keystore was generated with — the same value CI passes as
`ANDROID_KEY_ALIAS` — so read it off the keystore rather than assuming, since a wrong
alias fails only after the password prompt:

```sh
keytool -list -keystore /path/to/dsd-neo-release.jks
```

`apksigner` prompts for the keystore password when no `--ks-pass` is given, which
keeps it out of shell history; `--ks-pass env:VAR` works for scripted signing.
Prefer `env:` over `file:` — `file:` sources are read sequentially, so pointing
both `--ks-pass` and `--key-pass` at one file fails with "end of file reached"
unless the password is repeated on a second line.
Use the release key rather than `~/.android/debug.keystore` even locally, so a
device tracking local builds keeps upgrading in place instead of hitting a
signature mismatch against published APKs. Switching an already-installed
debug-signed build over is a one-time
`adb uninstall io.github.arancormonk.dsdneo` first — Android refuses an in-place
update across a signing identity change.

CI signs the same way with the project release key and publishes the result as
`dsd-neo-android-arm64-app-<version>.apk` (`-nightly` off `main`). It needs four
signing secrets, plus one optional secret for the RadioReference import:

| Secret | Value |
| --- | --- |
| `ANDROID_KEYSTORE_BASE64` | `base64 -w0 release.jks` of the release keystore |
| `ANDROID_KEYSTORE_PASSWORD` | keystore password |
| `ANDROID_KEY_ALIAS` | key alias inside the keystore |
| `ANDROID_KEY_PASSWORD` | key password |
| `RADIOREFERENCE_APP_KEY` | RadioReference application key, baked into the APK |

`RADIOREFERENCE_APP_KEY` reaches the build through the `Configure (android-app)`
step's environment as `DSD_RR_APP_KEY`, which keeps it out of
`build/android-app/CMakeCache.txt`. It is optional in every sense: unset, the
secret expands to the empty string, the build succeeds, and the app asks the
user for a key instead. It is also not a secret in the shipped artifact --
`strings` recovers it from any APK. Set it the same way as the others,
`gh secret set RADIOREFERENCE_APP_KEY` reading from stdin, so it stays out of
shell history. See `docs/radioreference-import.md`.

Generate the keystore once, outside the working tree so no `git add` can reach
it, and back it up somewhere durable before uploading anything. Android has no
key rotation: losing the keystore or its password means every installed copy has
to be uninstalled before an upgrade will apply, and there is no recovery path.

```sh
keytool -genkeypair -v -keystore dsd-neo-release.jks -alias dsd-neo \
  -keyalg RSA -keysize 4096 -validity 10000
chmod 600 dsd-neo-release.jks
base64 -w0 dsd-neo-release.jks | gh secret set ANDROID_KEYSTORE_BASE64
```

Piping into `gh secret set` keeps the encoded key out of shell history and off
disk; the three remaining secrets read from stdin the same way (`gh secret set
ANDROID_KEYSTORE_PASSWORD`, …) rather than taking `--body`. `keytool` accepts an
empty key password to reuse the store password, in which case
`ANDROID_KEY_PASSWORD` is that same value — `apksigner` still wants both.

Without the secrets the workflow still builds and uploads the APK as a build
artifact, but it stays unsigned, logs a warning, and the publish job is skipped;
on a release tag the missing keystore is a hard failure instead, because a
release must not ship an APK nobody can install. CI deliberately does not re-run
`zipalign`: the Gradle output is already 16 KB page aligned and `apksigner`
preserves that, so it only verifies the alignment (`zipalign -c -P 16 4`) after
signing.

## Google Play: the app bundle

Play will not accept an APK for a new app, so releases also produce an Android
App Bundle. Qt's Android macros already define a global `aab` target next to
`apk`; it sits outside `ALL`, so it has to be named explicitly, and the
`android-app` build preset pins its targets to `apk`. Point the build at the
directory instead:

```sh
export QT_ANDROID_KEYSTORE_PATH=/path/to/dsd-neo-release.jks
export QT_ANDROID_KEYSTORE_ALIAS="$ANDROID_KEY_ALIAS"
export QT_ANDROID_KEYSTORE_STORE_PASS=...
export QT_ANDROID_KEYSTORE_KEY_PASS="$QT_ANDROID_KEYSTORE_STORE_PASS"

cmake --preset android-app -DQT_ANDROID_SIGN_AAB=ON
cmake --build build/android-app --target aab -j
find build/android-app -name '*.aab'
```

`QT_ANDROID_SIGN_AAB` only adds `--sign` to the `aab` target — the APK target
stays governed by `QT_ANDROID_SIGN_APK` — but building `aab` re-runs
androiddeployqt with `--sign`, which also apksigner-signs the APK and overwrites
the build-tree `dsd-neo-app.apk` with the signed copy in passing. That overwrite
is also *Play-shaped*: the bundle invocation packages the in-passing APK with
uncompressed libraries and `extractNativeLibs=false` (see
[Native libraries](#native-libraries-sideload-apk-vs-play-bundle)), roughly
doubling it. It also lacks All files access: the bundle invocation leaves out
the sideload manifest overlay (see
[Permissions](#permissions-sideload-apk-vs-play-bundle)), so its file browser
cannot reach Download, device storage or USB drives on Android 11 and later.
A plain rebuild of the apk target will not undo this — the aab
build changes no inputs the apk target's depfile tracks, so it is a no-op.
Delete the build-tree APK first to force androiddeployqt to re-run:

```sh
rm build/android-app/android/android-build/dsd-neo-app.apk
cmake --build --preset android-app -j
``` Signing
happens in the build because androiddeployqt signs a bundle with `jarsigner`;
`apksigner` cannot sign an AAB at all, so the post-hoc recipe above does not
transfer. The four `QT_ANDROID_KEYSTORE_*` variables keep the passwords out of
your shell history and off the command line *you* type, but androiddeployqt
still forwards them to `jarsigner` as `-storepass`/`-keypass` arguments, so they
are visible in the local process table while the bundle signs.

CI builds the bundle in the same `build-apk` job, reusing the native libraries
the APK build already produced, and uploads it as the workflow artifact
`dsd-neo-android-arm64-app-<tag>.aab` (`-nightly` off `main`). Nothing consumes
it automatically, so retention is sized for hand-fetching: 90 days for a tag
bundle, 30 for a nightly. Fetch a release bundle within that window — re-running
the tag workflow after expiry rebuilds against the current toolchain rather than
restoring the same bytes. The bundle path runs on `main` as well as on tags so
it is exercised every merge rather than for the first time on a release, and
every AAB step is `continue-on-error`: a bundle-only failure surfaces through
the separate `AAB status` check instead of failing `build-apk` and taking the
APK publish down with it. Building consumes no `versionCode`, only an upload to
a Play track does. Without the signing secrets a tag fails hard at the shared
keystore step and a nightly just warns and skips, matching how the APK is
treated. Every bundle gets an SPDX SBOM artifact, and a tag bundle additionally
gets GitHub provenance/SBOM attestations — verify with `gh attestation verify`
before handing it to the Play Console
(see `docs/release-verification.md`). It is deliberately **not** a release asset:
an AAB cannot be installed, so beside the APK it only misleads, and under Play
App Signing the uploaded bundle carries the upload key while Google re-signs what
users install — it corresponds to no shipped binary. Download it by hand when
updating a Play track.

### Permissions: sideload APK vs Play bundle

`android/package/AndroidManifest.xml` declares every permission itself; it has no
`%%INSERT_PERMISSIONS` marker, so androiddeployqt adds none (Qt Core's rules would
add `WRITE_EXTERNAL_STORAGE`). Every build reads device storage on Android 10 in
the file browser (`READ_EXTERNAL_STORAGE` up to API 29 and
`requestLegacyExternalStorage`). All files access (`MANAGE_EXTERNAL_STORAGE`) is
in the overlay `android/package/sideload/AndroidManifest.xml`, which also raises
READ to API 32 so Android 11 and 12 offer "Allow management of all files" under
App info. The vendored `build.gradle` merges the overlay into every invocation
that builds no bundle — the apk target, debug builds included — and leaves it out
of the aab target. Google Play allows All files access only for apps whose core
purpose needs it, so the bundle never asks for it; a Play install browses its
own inbox and the files it saved, plus device storage on Android 10. CI asserts
both sides: the published APK declares All files access and READ up to API 32,
the AAB's base manifest declares neither All files access nor
`WRITE_EXTERNAL_STORAGE`, and neither artifact declares `WRITE_EXTERNAL_STORAGE`.

### Native libraries: sideload APK vs Play bundle

The app's 79 `.so` files (the monolithic app library plus Qt) total ~67 MiB
uncompressed, so how they are packaged dominates artifact size, and the two
artifacts deliberately differ. The bundle keeps them stored uncompressed
(`extractNativeLibs=false`): Play's delta patching diffs the raw ELF bytes, so
updates download only what changed, and the installed app loads the libraries
straight out of the APK with no second on-disk copy. The sideload APK instead
uses legacy packaging — Deflate-compressed entries with
`android:extractNativeLibs="true"` — which roughly halves the GitHub release
download (~77 MB → ~31 MB) at the cost of the platform extracting the ~67 MB of
libraries at install. Sideload updates are full downloads either way, so
download size wins there; Play installs never pay the extraction cost.

The switch lives in the vendored `android/package/build.gradle`, keyed on the
Gradle invocation androiddeployqt hardcodes: `assembleRelease` (the apk target)
gets legacy packaging, `assembleRelease bundle` (the aab target) honors the
non-legacy default. CI asserts both sides — every `.so` in the published APK is
compressed, and the AAB's base manifest keeps `extractNativeLibs=false`.

Two consequences worth knowing before enrolling in Play App Signing:

- The release keystore becomes the *upload* key. Play installs and GitHub release
  APKs then have different signatures and cannot upgrade into each other, so a
  tester on a sideloaded build has to uninstall first.
- A `versionCode` is consumed permanently the moment a bundle reaches any track
  and can never be re-uploaded. Whether a nightly bundle is safe to upload
  depends on when it was built, because the version part of the code moves at
  the version-bump commit while the distance part counts from the previous tag:
  - **After a release, before the next version bump** (most nightlies): the code
    is the last release's round thousand plus the commit distance —
    `20600042` sits above `v2.6.0` but below `v2.6.1`'s `20601000`, so the next
    release still outranks it. Uploading one to a closed testing track works
    and burns nothing the release will need.
  - **After the version bump, before its tag**: the code is the *upcoming*
    release's round thousand plus a distance that has not reset — a nightly
    after the 2.6.1 bump was `20601001`, above `v2.6.1`'s `20601000`. Uploading
    that bundle to any track permanently burns a code above the release and
    makes the release unuploadable.

  The safe habit is to upload only release-tag bundles; before uploading a
  nightly, check its `versionCode` is below the next release's round thousand.
  A respin is: once `v2.6.0`'s `20600000` is on a track, correcting that
  release means cutting `v2.6.1`, not rebuilding the tag.

## USB-OTG: native receiver descriptors

An Android application cannot open `/dev/bus/usb` nodes, so librtlsdr cannot
enumerate or open a dongle the way it does everywhere else. The descriptor is
obtained in Java and injected:

1. `UsbSourceManager.kt` matches an attached device against the RTL2832U and Airspy
   vendor/product table (`UsbReceiverKind.kt`), requests permission if it does not already have it, calls
   `UsbManager.openDevice()` and takes `UsbDeviceConnection.getFileDescriptor()`.
2. That descriptor goes to `DsdNative.nativeSetUsbFd(fd, resetFirst)` →
   `rtl_device_publish_preopened_fd()` (`src/io/radio/rtl_device.cpp`), with
   whether the attachment owes a USB reset (below).
3. `rtl_device_create()` sees the injected descriptor and calls `rtlsdr_open_fd()`
   instead of `rtlsdr_open()`. That entry point — added by the patch below — turns
   libusb device discovery off and wraps the descriptor with
   `libusb_wrap_sys_device()`, then runs the normal claim/probe sequence.
4. Because discovery is off, `rtlsdr_get_device_count()` reports zero. The engine
   would read that as "no supported devices" and abort the run, so
   `dsd_engine_setup_enumerate_rtl_devices()` short-circuits to a single device at
   index 0 whenever a descriptor is set. The app is what selected the device.

For Airspy, the broker recognizes `1d50:60a1` and routes the descriptor through
`nativeSetAirspyUsbFd()` to the native adapter's `airspy_open_fd()` path. Source
kind and an explicit serial are checked before a session starts. Readiness and
native descriptor-in-use reporting cover both drivers; switching between USB
receivers requires the current session to have ended (one still configured, or
still holding its descriptor, counts). Both drivers share the vendored
libusb target, and Java retains descriptor ownership until native transfers end.

An RTL-SDR can be chosen by its USB serial, for several dongles whose order on
the bus changes: a saved system's, scan list's or the app receiver's "Serial
(empty selects any available dongle)" field, which starts the session with
`-i rtl:serial=<sn>`. The broker
asks for that dongle and compares its whole serial exactly, as the engine does
(an Airspy's last 16 characters still compare without case); a request for one
not attached says "Requested RTL-SDR serial not found". Two dongles the app may
read with the same serial are refused ("2 RTL-SDRs carry serial 00000001; give
each its own with rtl_eeprom -s"), when found, when already connected and when
a grant makes the second readable; a dongle without permission reads no serial
and never counts. A start takes the dongle its final arguments name
(`UsbReceiverKind.rtlSerialOfArgs()`), so an Advanced `-i rtl:serial=B` wins over
the saved serial: a connection to another dongle is switched for it at once
while permission holds, or the start fails with the broker's reason and a
permission prompt for it. A start whose serial two readable dongles carry, or no
attached dongle carries, fails with its own kind (`usb_serial_duplicate`,
`usb_serial_missing`), and the failure card leads with the reason and the fix
("2 RTL-SDRs have serial 00000001, so the app cannot tell which one to open.
Unplug the extra one, or give each its own serial with rtl_eeprom -s on a
computer."). The engine checks the descriptor's serial again.
On a USB system, the app waits for the saved USB dongle before the start even
when the Advanced arguments name another input: another `-i rtl:serial=...`, or
an `-i rtltcp:...` or `--iq-replay` that needs no dongle at all. The decoder
judges those arguments when the session starts. Set the source in the system's
settings, not in its Advanced arguments. While Settings → **Receiver** names a
receiver, the app waits for that receiver, and its own `-i` comes after the
Advanced arguments, so they never choose the input (see
[App receiver](#app-receiver)).

### Receiver status on Listen

Listen keeps the receiver's status in a pill beside the title, in a header that
stays put while the list scrolls (the desktop has no pill; its title stays put
above the Pinned row or Listen tabs that stay put, and otherwise leads the list).
One shared reading (`DeviceStatus.qml`) names the receiver —
RTL-SDR, Airspy, or "receiver" when it cannot tell — for Listen, Onboarding and
the Monitor:

| Pill | Meaning | Tap |
| --- | --- | --- |
| `RTL-SDR READY` | connected and permitted | — |
| `CONNECT RTL-SDR` / `CONNECT RECEIVER` | plugged in, not opened yet | Connect |
| `RTL-SDR WAITING` | Android's permission prompt is up | — (Connect returns after 60 s without an answer) |
| `NO RTL-SDR` / `NO RECEIVER` | the requested receiver (or any) is not attached | Retry / Connect |
| `RTL-SDR NO ACCESS` | permission denied | Retry |
| `RTL-SDR ERROR` | Android could not open or claim it | Retry |
| `RTL-SDR LOST` | it was unplugged or stopped sending samples during the last session | Retry |

An Airspy reads `AIRSPY` in place of `RTL-SDR`. Which receiver is named: the
connected one, else the one the last session lost, else the one last requested,
else the only kind on the bus. With both kinds attached and nothing requested it
reads `CONNECT RECEIVER`. The pill and the details card under it only ask for
access; they start nothing, and they act only while no session runs. When the
label does not fit beside the title (narrow screens, large fonts) the pill moves
under it and wraps instead of cutting the label off. Onboarding words its card
from the same reading ("Airspy detected", "No receiver detected", …).

### When a receiver ends a session

A session whose receiver is unplugged, or stops delivering samples (its reader
returns, or no samples arrive for 5 s), ends by itself. The Monitor's LIVE pill
turns to `LOST` at once, while the session still saves and uploads its last calls;
tapping it explains that the session is finishing and offers **Stop now**, which
drops the uploads still waiting. On a short landscape Monitor, where the header
scrolls away, a fixed `RTL-SDR LOST` line above Stop does the same. A stalled
RTL-SDR is reset and reopened in place, once per stall, as on the desktop
(`docs/cli.md`, "Stall recovery"), and the Monitor shows "RTL-SDR stopped sending
samples; reset and reopened" for 5 s while the session goes on (#782). The app
resets it through its own USB descriptor, after the 2 s grace below lets a detach
broadcast own an unplug; the descriptor's own VID:PID and strings identify the
dongle, so no unique serial is needed. Only when that does not bring samples back
(or the dongle stalls again within 60 s) does the session end; an Airspy, which is
never reset, ends as before. If the descriptor's identity cannot be read, the open
logs `RTL-SDR: stall recovery is off for this receiver: its descriptor's USB
identity could not be read (errno <n>)` and a stall ends the session.

Once the session has ended, Listen shows a notice in place of the receiver card:
"RTL-SDR was unplugged, so <system> stopped. Plug it back in, then tap Reconnect."
or "RTL-SDR stopped sending samples, so <system> stopped. Tap Reconnect to reset it
and start again." (an Airspy's: "… Tap Reconnect to start again."). **Reconnect**
runs the usual USB access (a permission prompt if one is needed) and then starts
the same system, scan list or Explore session; the RTL-SDR's open resets it first.
With Signal search open, its screen says to plug the receiver back in and start
the search again. **Dismiss** clears the notice and cancels a Reconnect still
waiting. A UI created over a service that is still running could not prove which
saved system the service runs, so Reconnect there would only ask for access, and
the notice would end "…tap Reconnect, then start it again." Under Qt 6.11.3 that
never happens: closing the app, or Android reclaiming it, ends the process and the
session with it, and a recreated Activity restarts the process (see "Known limits").

A stop you ask for first wins: Stop and then an unplug while the session winds
down shows no notice; an unplug and then Stop now keeps it. The receiver's own
end is detected natively — see `docs/code_map.md` "USB reader exit" and "USB
sample-progress monitor" — with a 2 s grace that lets the detach broadcast own an
unplug, so an unplug reads "unplugged" rather than "stopped sending samples".

An ending acknowledged by a new start, or by an access request (Reconnect, the
pill) once its session ended, is also kept by the service
(`DecoderService.acknowledgeReceiverEnding()`, published as `endingAcknowledged` in
its lifecycle record), so a UI created over the same service would not read `LOST`
again over a receiver that is connected and ready.

Known limits: the notice names only the receiver's kind; the pill names, and
Connect asks for, the last requested kind before the kind on the bus, so after an
RTL-SDR request with only an Airspy plugged in it reads `NO RTL-SDR` and Retry
answers "No RTL-SDR attached" until an Airspy system is started; **Dismiss** hides
the notice without acknowledging the ending, as it does any failure.
A saved system's or scan list's receiver pill opens the receiver sheet as before;
an Explore session's pill shows LIVE with no sheet until you have tuned
somewhere. LOST still shows if the session ends.

### What a failed start says

A start that fails says why on Home's failure card (#782), and the card's own
failure stays until the next start, Retry or Dismiss, or until the system or
scan list it names is saved, so a poll of an older session can never put that
session's failure back:

- **The previous session is still stopping:** "The previous session is still
  stopping. Tap Retry to start this one once it has stopped."
- **The decoder service did not take the start within 2 s:** "The decoder did not
  respond in time, so the session was not started. Tap Retry, or open Details if
  this keeps happening."
- **The receiver's USB permission was revoked:** "RTL-SDR needs USB permission
  again, so the session was not started. Tap Retry, then allow access when asked."
- **Android could not open the receiver again for this session:** "RTL-SDR could
  not be reopened, so the session was not started. Tap Retry, or unplug it and plug
  it back in if this keeps happening."
- **The receiver is no longer connected:** "RTL-SDR is no longer connected, so the
  session was not started. Plug it back in, then tap Retry."
- **The RTL-SDR or Airspy failed to open in the decoder:** "The receiver could not
  be opened or stopped receiving. Check its USB connection and settings."

An Airspy is named "Airspy", and a start the app cannot tie to a receiver says "The
receiver". For the three USB cases, Signal search's own screen says the search was
not started and to start it again. A start that timed out can never run later:
Dismiss gives it up, and Retry or another start replaces it. Settings → Diagnostics
keeps the line behind each (`Start attempt N refused: the decoder service is
STOPPING`, `Start was not delivered to the decoder service within N ms (service
state X)`, `usb: <device> is no longer attached; not reopened`, ...).

### Permission requests and detaches

`UsbSourceManager.kt` keeps its request bookkeeping in the plain-Kotlin
`UsbRequestState.kt`. Each permission prompt is a new generation: its
`PendingIntent` uses the generation as request code (`FLAG_CANCEL_CURRENT`) and
carries it as an extra, and a reply for another generation or device is ignored.
The serial search's hop to the next device (an Airspy's or an RTL-SDR's) keeps the request's generation
and restarts its wait. A prompt left unanswered for 60 s expires on the host's
250 ms status poll: the record says "No answer to the permission request",
Connect comes back, and nothing prompts again until asked; a late answer is
ignored. Unplugging the requested device retires its prompt and says "Device
detached: <device>", so a re-plug can prompt at once. While a prompt is
outstanding, auto-start waits.

A plain Connect asks for the last requested receiver (kind and serial), then the
connected kind, then the first known receiver on the bus. A request that names no
serial opens a receiver of its kind the app already has permission for before it
prompts for another, whatever the bus order. An attachment replaces
the card's text only when nothing is connected and either nothing was requested or
it is the requested receiver (an RTL-SDR plugged in never clears "Requested Airspy
serial not found"); a request
that finds its receiver already open rewrites "Ready: <device>". Asking for
another receiver while a session runs (the other kind, or another serial)
is refused with "Stop the current receiver before switching USB devices", which is
request feedback, not a device failure.

A detach of the connected receiver (or one whose device Android does not name)
releases the connection; unplugging some other device releases nothing. It stops
the engine only when the session uses that receiver: configured or running on a
local RTL-SDR or Airspy (`nativeSessionUsesLocalReceiver()`), or holding its
descriptor (`nativeIsUsbFdInUse()`). A detach during a start is handled after
configure returns, by this same path: configure and the detach broadcast both run
on the main thread, and by then the native record names the session's receiver.
Unplugging a retained receiver no session uses, or one during an rtl_tcp session,
stops nothing.

One serialized owner holds the broker's state (#782): changes run on the main
thread, where the USB broadcasts and the service's start arrive, and the Qt
thread's Connect, Retry and pill requests are posted there. Two reads of the Qt
thread's poll also change state, each in one step under the broker's lock:
`deviceStatus()` retires a permission request whose answer never came, and
`takeAttachment()` takes the attach edge. Otherwise the lock only makes the record
readable from the poll, and it is never held across a binder call: the bus listing
and the serial reads come first, and the poll's own listing for an attachment is
dropped when an attach or detach was applied while it was taken, so it can never
clear a newer attachment. While a session reopens its receiver, the poll reads the
record from before the reopen, never the moment between the old connection's close
and the new one's publish as a receiver that is not ready.

Each session gets a connection of its own (#782). The first session after an open
takes that connection; every later start of a local receiver, on the main thread
between STARTING and `nativeConfigure()`, closes the connection the last session
used, opens the same `UsbDevice` again (no prompt while permission holds) and
publishes the new descriptor, so a descriptor a session left unusable (the
reporter's "Failed to open rtlsdr device from descriptor") is never handed on.
A start finding the previous session still configured or still holding its
descriptor is refused as "previous session still stopping". If the device is no
longer listed (or another serial now carries its name), permission was revoked, or
Android cannot open it, the start fails before configure (`usb_gone`,
`usb_permission`, `usb_open_failed`), the broker reads not ready, and Connect or
Retry takes the normal request path. A switch to another receiver is refused while
a session is configured, not only while it runs. The broker's record names the
ready connection (`device`, `epoch`: the attach it came from, `connection`), each
session's record names the connection it took, and the host shows a session's claim
error only while that same connection is ready: two dongles with the same or no
serial, or a replacement connection to the same dongle, never show another's.
libusb's own error and warning lines reach the diagnostics through its log callback
(`rtl_usb_log_install()`, set before every descriptor open).

A stalled RTL-SDR owes a USB reset before its next open (#782): reopening the same
dongle does not clear a wedged bulk stream, and `USBDEVFS_RESET` on the app's own
descriptor does. The engine sets the obligation for the descriptor it holds when
the stall is detected (before the grace, so a Stop then keeps it), or when its
reader gives up by itself, and clears it once samples arrive after that (also in a
session whose descriptor came owing one and was refused its reset) or a reset
succeeds (`nativeUsbResetOwed()`). So every "stopped sending samples" ending of an
RTL-SDR leaves it owing the reset its notice promises. The broker records it on the
physical attachment (`UsbResetObligations.kt`: the device name, with VID:PID and
serial, compared exactly; a record stored in the older four-field format kept
the last 16 characters of a serial and still matches a longer serial that ends
with it, while a record this version stores is marked whole and never does; a
device keeps its name while it stays attached, so only a detach ends the
attachment) after each run, and before it lets a connection go, and hands it with
the next descriptor of that attachment; the open resets first. A refused reset keeps
it; a detach drops it. Selecting another receiver never applies one attachment's to
another. The obligations are kept in app-private storage
(`noBackupFilesDir/usb-reset-owed`), read and written on a storage thread of their
own, in order, never on the main thread; the record in memory is authoritative. The
read starts at process start, and the first open applies it (waiting up to 1 s for
the read if it has not finished) before it publishes a descriptor; nothing is
written before it was applied. An entry whose device is no longer attached is
dropped then, and one still attached is honoured on its first open (the worst a
stale one costs is one reset that was not needed). An open that outwaits the read
goes without it; when the read lands, an obligation recorded or cleared meanwhile
wins over the stored one and the merged record is written, and a stored obligation
that loaded too late for that descriptor is kept for the next one, whatever the
engine says about a descriptor it never received it with.

A receiver can also stop handing back its USB transfers altogether (#963): the
kernel lost a completion, so libusb would wait for it for ever, and Stop would
hang in STOPPING. The vendored libraries give up after a deadline and keep that
receiver's USB objects for the life of the process, never touching it again. For
the bulk stream the deadline is 6 s from the reader's first cancellation after the
stop, not from the stop: an RTL-SDR's stopped stream first has up to 500 ms to
finish its transfers before anything is cancelled, and the drain allows a short
late window past its deadline, so neither figure bounds how long the reader takes
to return. A control's deadline is its own timeout plus 6 s. The
engine then logs one line (`RTL-SDR: the receiver stopped completing USB transfers
(<where>); its USB connection is retired, and nothing more is read from it`, or
`Airspy: ...`), ends the session as a receiver that stopped sending samples (a Stop
you asked for first stays yours), never resets and reopens it in place, and
retires the connection it took: the engine never opens that connection again, and
an RTL-SDR's attachment owes a USB reset, as above. After the run, and before any
session takes a connection, the broker asks the engine which published connection
is retired (`nativeRetiredUsbFds()`) and replaces one: it closes it and opens the
same attachment again (no prompt while permission holds), with the reset. That also
covers a session started from settings alone, which takes the descriptor in the
engine without the broker's take. A fresh connection that happens to get the same
descriptor number is not retired. The kept objects cost a few MB per wedge until the
app restarts; whether the receiver answers again depends on the device, and
unplugging it, or a powered OTG hub, may be needed.

`ANDROID_USB_BROKER_JVM` runs `UsbRequestState.kt` and the real
`UsbSourceManager.kt` on the JVM against stubs of the USB service and its prompts.
The request-code identity itself is checked against the Android documentation and
these stubs only: the emulator exposes no USB device to ask permission for.

### USB diagnostics and Retry

Onboarding and Home's receiver card show the USB diagnostic and a **Retry**
button. If `UsbManager.openDevice()` returns null, the app rechecks the device
list and permission: the result is `detached`, `permission`, or `open_failed`,
in that order. A null return with permission still granted says
“Android could not open <device> (open_failed).” Android supplies no numeric error
or owner information for that return, so it cannot establish that another app
holds the dongle. Only a native librtlsdr claim failure with libusb code `-6`
is classified as `DeviceBusy` and says: “Android could not claim <device>. It may
be held by another SDR app, or the OTG port may be under-powered — try a powered
hub.” Other native failures say “Android could not open or claim <device>
(code <code>).” Retry rechecks USB access (and can request permission again);
after access is ready, tap Play to retry the native claim. The original run
failure remains available in session diagnostics. Retry is disabled until the
session has stopped. Detach and permission failures take precedence over an old
native claim diagnostic; a successful new session clears that native error.

Java keeps ownership of the descriptor throughout: `libusb_wrap_sys_device()` does
not take it over. Closing the `UsbDeviceConnection` while the engine still has the
descriptor wrapped is a use-after-close, so `UsbSourceManager.release()` clears the
native slot immediately — that only affects the *next* open — and then hands the
close to a background thread. That thread waits only while the engine holds that
connection's own descriptor (`nativeHeldUsbFds()`, #782): native marks a descriptor
held in the same locked step that takes it from the slot, so once the slot is
cleared a session that has not taken it never will, and a later session on a
replacement connection, holding another descriptor, keeps nothing waiting. An
rtl_tcp, UDP or file session never takes it, so a receiver unplugged during one is
closed at once. Both callers (a detach broadcast, a source
switch while stopped) therefore return without blocking. If the engine never lets
go within 10 s, the connection is deliberately leaked: one
descriptor held for the rest of the process's life beats pulling it out from under
an in-flight USB transfer.

Note that discovery does not come back. `rtlsdr_open_fd()` sets libusb's
process-global `LIBUSB_OPTION_NO_DEVICE_DISCOVERY`, which has no counterpart —
and costs nothing here, since an app cannot enumerate `/dev/bus/usb` anyway.

`rtlsdr_open_fd()` exists only in the vendored tree, so configuring an Android
build with `DSD_ENABLE_RTLSDR=ON` and `DSD_ANDROID_VENDORED_RTLSDR=OFF` fails at
configure time rather than at link time or on the device.

Attaching a listed dongle launches the app through the manifest's
`USB_DEVICE_ATTACHED` filter, which is the only way Android grants device
permission without a prompt. `res/xml/device_filter.xml` holds the same ids as the
Kotlin table in `UsbReceiverKind.kt`; add rebadged dongles to both.

Before any permission is asked, `UsbSourceManager.attachedSource()` reads the kind of
receiver plugged in (`usb`, `airspy`, `both`, or empty) from `UsbManager.deviceList`,
which needs no permission, counting only devices in that table. The host polls it into
`DecoderHost::attachedDeviceSource`, and Explore and Signal search start on the
attached kind when the remembered USB kind is not plugged in, unless Settings →
**Receiver** names a receiver, which they start on instead.

## Auto-start on USB attachment

Settings → Listening → **Start when a dongle is attached** is off by default and
appears only on hosts that broker local USB access ("Resume the last
USB-receiver system or scan list"). When enabled, an attachment resumes the last
successfully initialized saved system or scan list if it still exists, uses an
RTL-SDR or an Airspy, and is on the kind of receiver that just attached: an
Airspy plugged in resumes an Airspy target and never an RTL-SDR one, whatever
else is on the bus. The kind and serial are those of the receiver the app sets
up for the start: the app receiver while Settings → **Receiver** names one (see
[App receiver](#app-receiver)), else the saved one, which the start's USB
request names first too. An As saved system whose Advanced arguments name
another dongle (`-i rtl:serial=B` on a system saved on A) is matched as A, and
its first USB request asks for A; when the start then takes its dongle, the
service follows the final arguments and switches to B, or asks for B's
permission and fails that start while it waits. When the
attached receiver's serial is readable (permission granted at the attach) and
differs, the target is skipped; an unreadable serial keeps the kind decision.
Explore and network/file sources are never selected. The
app must have completed onboarding, be Idle (Failed does not qualify), and have
no overlay or USB permission request open; a permission request that expires
unanswered lifts the block. A suppressed attachment is consumed;
closing a sheet or enabling the preference does not retry it. Existing start and
permission failures use the normal banner, and a site avoided in its site list
is refused there with the reason instead of being started. Last-started
identity changes only on confirmed session initialization, never when the
service queues a start.

Activity cold-start/new intents and receiver broadcasts share one dedupe tracker.
A relaunch from Recents hands the Activity its first launch intent again; it is not
a new attachment, so the Activity reports its launch intent only on a fresh start
(no saved state, no launched-from-history flag) and never attaches the dongle again.
It validates deviceName and VID/PID against the current USB device list, retains
one pending attachment (newest wins), and forgets suppression on detach. Polling
consumes that pending identity, including on the first host refresh. App-specific
intent input supplies no decoder configuration or bypass of the opt-in policy.

Host regressions: `UI_QT_AUTO_START_POLICY`, `UI_QT_CONTROLLER`,
`UI_QT_PERSISTENCE`, `UI_QT_QML_CALL_LISTS` and `UI_QT_QML_MAIN_RECEIVER_NOTICE`.
The Android-free Kotlin tracker reports each attachment as `<kind>:<device>` and
runs on the JVM in `ANDROID_USB_BROKER_JVM`; verify the rest on a device:

- Cold launch from the USB intent followed by the receiver's duplicate report
  starts exactly once; a duplicate new intent, which `singleTask` hands to the
  running Activity's `onNewIntent`, does not restart it. Detach and reattach permits
  one new start. A relaunch from Recents, after `am kill` or after the app was closed
  while its task stayed in Recents, reports no attachment.
- Mismatched deviceName or VID/PID, unknown devices, and a device removed before
  polling produce no start. With two devices, only the newest pending attachment
  is delivered; detaching it cancels the pending delivery.
- Opt-out, incomplete onboarding, Starting/Running/Stopping/Failed, an open
  overlay, a pending permission request, a deleted target, an Explore,
  network or file target, and a target on the other receiver kind suppress the
  start. Removing the blocker alone does not retry.
- Saved RTL-SDR and Airspy systems and scan lists resume through the existing permission
  flow. Denial, invalid configuration, or failed tuner initialization shows the
  existing banner and leaves last-started identity unchanged; successful
  initialization updates it. Test both cold and already-running Activity intents.

## Power

An RTL-SDR draws roughly 300 mA, and many phones cap what they will supply over
OTG — some silently, some by dropping the device mid-stream. If the dongle
enumerates but the run dies or never starts, try a **powered OTG hub** before
suspecting the software. A powered hub is the recommended setup for anything
longer than a quick test; it also keeps the phone from discharging into the
dongle. Bias-tee power for an external LNA comes out of the same budget — the UI
exposes it as a checkbox on the USB source, and it is off by default.

A dongle that is plugged in keeps drawing power when nothing uses it; how much depends on the state its last user
left it in. When a session ends (Stop, or the app closed while it receives) DSD-neo turns the bias tee off and
closes the receiver, and the driver's close switches the demodulator off and puts the tuner into standby where the
tuner has one (the R820T/R828D family and the E4000; the FC0012, FC0013 and FC2580 have none in the driver). When
the app is closed while it receives, it asks the session to stop as soon as its window's event loop ends, and once
its own teardown stages are done waits up to 2 s more for the session to give the receiver up before it exits; if
the receiver is still held then, it is left as it is, with a diagnostics record saying so (issue #979; see
"Teardown markers" under Diagnostics). What it cannot do:

- **An app that is killed sends nothing.** Force stop, a task killer, a phone that kills an app swiped out of
  Recents instead of closing it, or a crash leave the dongle as it was, fully on if it was receiving. On such a
  phone press **Stop** and wait until the session shows Idle before removing the app from Recents (press Stop again
  if it shows Running again), or unplug the dongle: Stop only asks the session to end, and the dongle is powered
  down when its receiver closes, a moment later.
- **A dongle the app has not opened is as it was plugged in**, or as another app left it. DSD-neo writes to the
  dongle only when a session starts.
- On Android 16's emulator image the dongle's USB device is never suspended while it stays plugged in (its
  `power/control` is `on`); whether a given phone's kernel does otherwise is not known, and an app cannot change
  that setting. Unplugging is the only sure way to zero.

### Screen

Settings → Listening → **Screen** sets what the display does while DSD-neo is
open. The row appears only where the host supports it (the Android app):

- **System default** — the phone's own screen timeout, as if DSD-neo set
  nothing.
- **Always on** — the screen stays on while DSD-neo is on screen, listening or
  not. This is what the old **Keep screen awake** switch did. GPS roaming works only
  while DSD-neo is on screen, so use this in a car.
- **Dim between calls** — while listening, the screen dims to minimum
  brightness after the delay with no audible audio or touch, and audio or a tap
  brightens it. While DSD-neo is on screen it never turns off, and it never
  wakes.
- **Off between calls** — while listening, the screen stays on through audible
  audio and for the delay after it, then dims and is left to the phone's own
  timeout. New audible audio turns it back on, under the wake rules below.

**Dim after** (or **Turn off after**, in Off between calls) sets the delay for
the two between-calls modes: 10 s, 30 s, 1 min, 2 min or 5 min, 30 s by default.
With the decoder stopped, both modes behave like System default.

**Audible** means audio DSD-neo actually plays. A muted Monitor, a slot that is
switched off, a blocked, locked-out or skipped talkgroup, and an encrypted call
with no usable key (unless a setting plays it anyway) never count, and neither
do tones or audio with no output to play it on (the `null` output). On the
analog monitor (FM or AM) a channel counts while its carrier is open and passes
the tone filter (CTCSS/DCS); with the squelch off and no tone filter the monitor
plays all the time, so it always counts. An EDACS analog call counts while its
squelch is open, and all the time when the call runs no squelch.

Timing:

- The delay runs from the last audible audio, touch, decoder start, return to
  DSD-neo, or change to these settings.
- In Off between calls the screen goes dark at the later of two points: the end
  of the delay, and the phone's own screen timeout after the last touch or the
  last automatic wake (Android counts a wake as user activity: on an API 34
  emulator the screen went off 15 s, the phone's timeout, after an automatic
  wake). On most phones the lock screen applies its own, shorter timeout.
- The decoder's status is read once a second, so a wake follows the audio by up
  to a second. Audio more than 2 s old when it is read never wakes the screen.
- Audio heard just after the screen goes off with DSD-neo in front, before
  Android has both stopped DSD-neo and announced the screen-off, wakes the screen
  once both have happened, if the audio is no more than 2 s old by then.
- The first readable status of a session, usually from the second read (the
  first only wakes the status publishers), never wakes the screen. The audio it
  reports was played in this session, so it counts for the delay and for a
  power-button snooze.

In Off between calls, new audible audio turns the screen on only when:

- DSD-neo was the app in front, with focus, when the display went off. A
  decoder behind another app never wakes the screen, nor does the unfocused
  side of split screen.
- No phone or VoIP call is active or ringing, and Do Not Disturb is off (any of
  its modes blocks wakes).
- Wakes are not snoozed. Turning the screen off with the power button within
  the delay after audible audio snoozes them until a full delay passes with no
  audible audio. A call that begins after the screen went off is never snoozed
  by that press. Touches and starts never snooze.

A wake only turns the screen on: DSD-neo does not show itself over the lock
screen, so a locked phone wakes to its lock screen. The screen then stays on
through the audio and the delay after it, and then goes off on the phone's timer
(on most phones, the lock screen's own shorter timeout); a phone left alone
wakes again for the next call. A delayed screen-on broadcast still belongs to
the successful wake that caused it; broadcast latency does not stop repeat wakes.
Anything other than DSD-neo's own wake that turns
the screen on stops wakes at once: you, another app or a notification, an
incoming call, or on some phones plugging in the charger. So does unlocking. A
call that arrives in the moment between such a screen-on and Android telling
DSD-neo of it changes nothing: DSD-neo finds the screen already on, leaves it
alone, and does not count that screen-on as its own.
After a wake, so does a screen that goes off more than 5 s after the later of
two points: the end of DSD-neo's hold, and the wake plus the phone's screen
timeout setting. The lock screen's own timeout plays no part; keeping the screen
on by touching the lock screen is what can push the screen-off that late. Either
way, wakes stay stopped until DSD-neo is back in front and the display goes off
there again. That sleep in front arms wakes afresh, however long DSD-neo was in
use after the wake (or, on a phone with no screen lock, after the wake showed
it).

The lock-screen readout is the **Decoder** notification. Allow DSD-neo's
notifications and enable lock-screen display of silent notifications in Android
settings; the channel is deliberately silent. Android can hide silent
notifications on the lock screen even when notifications are allowed, leaving
only the clock after a wake. Channel and lock-screen privacy settings still
control which call details appear. Waking the display does not override them.

Dimming happens only while DSD-neo's window has focus and is not in split screen
or another multi-window mode, because the brightness an app sets applies to the
whole display. Otherwise the screen stays on undimmed (Dim) or goes off on the
phone's timer (Off). The first tap on a dimmed screen only brightens it: the
whole gesture is swallowed, so the tap does not press what is under it. With
TalkBack's touch exploration on, a touch still brightens the screen but is never
swallowed.

If Android refuses a wake and the screen stays off, Settings → Diagnostics
records "Screen wake refused by Android; calls cannot turn the screen on" once
per session, and DSD-neo makes no further wake attempt until a full delay passes
with no audible audio.

Two platform limits are accepted rather than solved:

- Android delivers lifecycle callbacks asynchronously. Home followed quickly by
  Power, with the Home processed late on the main thread, looks exactly like
  DSD-neo going to sleep in front, so later calls wake the screen.
- Quick use of the secure camera from the lock screen soon after a wake gives
  DSD-neo no callback at all, so the next call wakes the screen again.

The wake is a `SCREEN_BRIGHT_WAKE_LOCK` with `ACQUIRE_CAUSES_WAKEUP`. At
targetSdk 36 it needs no permission beyond `WAKE_LOCK`: on an API 34 emulator
the platform logged "Allowing device wake-up without
android.permission.TURN_SCREEN_ON" for this app and turned the screen on. AOSP's
`REQUIRE_TURN_SCREEN_ON_PERMISSION` compatibility change is not enabled for apps
targeting SDK 36, as of Android 16 (API 36); a target SDK bump that enables it
will need `android.permission.TURN_SCREEN_ON` in the manifest and the user's
grant, or every wake is refused.

An install that used **Keep screen awake** reads as **Always on** (switch on) or
**System default** (switch off) until a mode is chosen. The old setting is never
rewritten, so an older build finds the switch as it was.

`ANDROID_SCREEN_POLICY_JVM` runs the policy on the JVM, and `UI_QT_PERSISTENCE`
and `UI_QT_QML_CALL_LISTS` the settings. What only a phone shows, verify on a
device, with a source that has known calls (an I/Q replay works):

- System default and Always on behave as the phone and the old switch did, with
  and without a session.
- Dim between calls: the screen dims after the delay with no audio; a call or a
  tap brightens it; the first tap presses nothing; it never turns off.
- Off between calls: the screen stays on through a call and the delay, then
  goes off at the later of the delay and the phone's timeout; the next call
  wakes it to the lock screen within about a second, and again after the screen
  times out untouched.
- Repeat the wake cycle with delayed `SCREEN_ON` delivery (for example, a test
  build that stalls the Android main looper for 3 s just after a successful
  pulse). The screen must still stay on for the remaining audio delay and wake
  on subsequent calls. A later manual wake must still disarm it.
- Allow notifications but hide silent notifications on the lock screen: a wake
  shows only the clock. Enable silent lock-screen notifications: the Decoder
  readout appears, subject to the phone's privacy settings.
- Each delay choice, with a phone timeout shorter and longer than the delay.
- Power pressed during or just after a call snoozes wakes until a full delay of
  quiet; pressed after a quiet delay, it does not.
- Swipe, PIN and no screen lock: what each wake shows; unlocking stops wakes
  until DSD-neo is in front again.
- Wake, then unlock, use DSD-neo and let it time out in front: the next call
  wakes the screen. With no screen lock, use DSD-neo after the wake shows it,
  then let it time out: the next call wakes.
- A screen-on DSD-neo did not cause (the power button, a notification, a
  charger plug-in where the phone turns the screen on for it) stops wakes.
- Keep touching the lock screen after a wake until it stays on more than 5 s
  past both DSD-neo's hold and the phone's timeout from the wake: further wakes
  stop; a shorter touch does not stop them.
- Split screen: no dimming; the unfocused side never arms wakes.
- Rotation while dimmed, while the screen is held on, and before a sleep:
  nothing sticks or resets.
- TalkBack: a touch on a dimmed screen brightens it and still acts.
- Do Not Disturb, and a phone or VoIP call: no wakes.
- Mute on the Monitor: nothing counts as audible, so no wakes, and the screen
  dims and goes off as between calls.
- Leaving DSD-neo (Home, Recents, another app) before the display goes off: no
  wakes.
- Migration from a build with Keep screen awake on, and off.

## Vendored third-party code

`third_party/` carries trimmed snapshots of three upstream projects. They are **not**
under `src/third_party/`: that perimeter has repo-wide guardrails, and these build
privately for the Android app only.

| Project | Version | Upstream commit | What is vendored |
| --- | --- | --- | --- |
| libusb | v1.0.30 | `87a55632db62c9bdc58cd31d3ccfa673f1bb017f` | The exact source list upstream's own `android/jni/libusb.mk` builds — the `linux_usbfs` backend plus the POSIX event/thread shims — with upstream's `android/config.h` |
| librtlsdr | v2.0.3 (osmocom) | `797f8143266d983c56d8f35d2d442527529dd8a5` | The library only: `librtlsdr.c`, the five tuner drivers and `include/`; the `rtl_*` command-line tools and their helpers are dropped |
| libairspy | 1.0.12 (airspyone_host) | `bd15be38e91ebaa3e0bebb1e320255bde4ccf059` | The library only: `libairspy/src` (`airspy.c`, the IQ converters and their headers); the `airspy_*` command-line tools are dropped |

librtlsdr is GPL-2.0-or-later and libusb is LGPL-2.1-or-later; both upstream
license texts travel with the snapshots (`*/COPYING`) and both are listed in the
repository's `THIRD_PARTY.md`. libairspy (BSD-3-Clause and MIT) keeps its notice
in `libairspy/LICENSE`, also listed there.

These trees keep upstream formatting and are excluded from every repo tool
(`.clang-format-ignore`, `tools/format.sh`, `.githooks/pre-push`), so do not
reformat or "fix" them — the point is that they stay diffable against the release
they came from.

### The librtlsdr patches

The `*-librtlsdr-*` patches in `third_party/patches/` are already applied to the
vendored copy, in order; they are kept as files so the delta stays reviewable and can be re-applied
when the snapshot is refreshed. The desktop release packages (Windows, AppImage, macOS) apply `0002`,
`0003`, `0004`, `0007` and `0008` to the same pinned upstream source, so those five files have a second consumer; see
"Patches the desktop releases share" below.

- `0001-librtlsdr-add-rtlsdr_open_fd.patch` adds `rtlsdr_open_fd()` and splits the
  claim/probe tail of `rtlsdr_open()` into a shared helper so both open paths run
  identical initialisation.
- `0002-librtlsdr-check-async-buffer-allocation.patch` makes the async reader check
  every transfer and buffer allocation: a failure frees what was obtained and
  `rtlsdr_read_async()` returns `-ENOMEM` instead of submitting NULL transfers.
  `VENDORED_LIBRTLSDR_ASYNC_ALLOC` (a desktop test) fails each allocation in turn.
- `0003-librtlsdr-account-for-every-transfer.patch` makes the async reader count
  the transfers libusb owns. A transfer lost to a failed completion or
  resubmission no longer leaves the reader waiting forever: once none is left it
  marks the device lost and `rtlsdr_read_async()` returns `-1`. Every exit
  (cancel, lost device, event error, failed submission) cancels the transfers and
  keeps handling events until each has been called back, and only then frees
  transfers and buffers; the first error is the return value, even when the
  device is lost while the reader drains.
  `VENDORED_LIBRTLSDR_TRANSFERS` (a desktop test) completes, fails and cancels
  transfers from a second thread.
- `0004-librtlsdr-bound-the-transfer-drain.patch` bounds that drain: usbfs drops
  a completion whose copy to user memory faults, so a transfer may never come
  back. `RTLSDR_DRAIN_TIMEOUT_MS` (6 s) after the reader's first cancellation
  following a stop, or at once when libusb retired the handle, the device is wedged: nothing is freed, no further USB
  I/O reaches it, `rtlsdr_read_async()` and `rtlsdr_close()` return `-ETIMEDOUT`
  (close keeps the device, unpowered-down) and `rtlsdr_is_wedged()` says so. It
  also stops "no transfer left" from marking the device lost, marks a
  `NO_DEVICE` resubmission lost, and makes the shared state atomic.
- `0005-librtlsdr-report-a-wedge-while-opening.patch` (Android only, like `0001`)
  makes `rtlsdr_open()` and `rtlsdr_open_fd()` return `-ETIMEDOUT`, keeping the
  device, when a control of the open never came back.
- `0006-librtlsdr-let-a-stopped-stream-finish.patch` (Android only) stops cancelling
  transfers that are still receiving: host controller drivers of the MUSB family,
  on some phones, mishandle that (issue #963). A stream that a stop ended keeps
  handling events for up to `RTLSDR_FINISH_MS` (500 ms) while its transfers
  complete on their own, in polls of at most `RTLSDR_FINISH_POLL_MS` (50 ms), so a
  completion another thread's event handling takes is seen within one poll. Each
  poll takes libusb's event lock itself; while another thread holds it, possibly
  inside a transfer callback, the reader sleeps a millisecond and counts again
  instead of queuing behind that callback. It then reports what is still out on
  stderr, with the error of a failed poll if there was one, and leaves it to the
  `0004` drain, unchanged. A stream that an error, a lost device or an empty pool
  ended is cancelled at once, as before.
  `VENDORED_LIBRTLSDR_TRANSFERS` checks the wait's deadline and exit rules poll by
  poll; `VENDORED_LIBRTLSDR_REAL_LIBUSB` runs `0004`, `0005` and `0006` on the real libusb core.
- `0007-librtlsdr-record-an-r82xx-register-once-written.patch` fixes the R82xx
  tuner driver's register cache: it stored a value before the write and skipped
  any later write of the same value, so a write the tuner did not take was never
  sent again. The cache now takes a register only once its write succeeded, and
  the registers of a failed write are marked: the tuner may hold their old
  values, the new ones or part of a longer write, so the next write of them is
  sent whatever its value. A masked update of a marked register builds on the
  last value the tuner is known to have taken, so it rolls the failed write
  back. Because of that rollback, a band switch's input (the R828D's and the
  Blog V4 and V4L bands) is recorded only once the switch's last write went
  through, so a switch whose tuner register write failed is made again by the
  next tune instead of being undone by the next gain change. That covers
  failures the tuner driver sees: the Blog upconverter GPIO's own transfer
  failures are not reported by the GPIO call this patch keeps. The close's repeated standby (`0008`) relies
  on the cache: a standby write that failed is really sent again, the close's
  standby always sends its first register (so its success means the tuner took
  a write, even when the cache already held the standby values), and a tuner
  whose init stopped part-way counts as initialised, its unsent registers
  unknown, so the close still puts it fully in standby.
- `0008-librtlsdr-repeat-a-refused-tuner-power-down.patch` makes the close power
  the tuner down reliably (issue #979). Once a stream has run and is no longer
  read, the RTL2832U refuses the first demodulator write that follows a pause,
  and the close's power-down began with one, the I2C repeater's enable: the
  tuner's standby then failed on its first register and the tuner stayed on with
  the demodulator off. `rtlsdr_deinit_baseband()` now checks the enable and
  tries up to `RTLSDR_POWER_DOWN_TRIES` (3) times, running the tuner's exit only
  with the repeater on and again when one of its writes failed (after the last
  refused enable it runs all the same, since that enable may have been applied
  and only its status lost, unless the device wedged; the enable's failure stays
  the result unless the tuner confirms its standby), and prints `rtlsdr: tuner
  power-down incomplete (rc=N)` when the last attempt's result is negative and
  the device is not wedged (whoever keeps a wedged device reports the wedge).
  Only the R820T/R828D exit reports a failed write; the E4000's always returns
  0, so an E4000 whose last enable was refused is reported. The FC0012, FC0013
  and FC2580 exits do nothing, so their close stays upstream's single unchecked
  pass. `VENDORED_LIBRTLSDR_REAL_LIBUSB` runs both patches against a modelled
  RTL2832U and tuner: the power-down on an R820T, R828D, E4000, FC0012, FC0013
  and FC2580, the register cache on an R820T, and its input switches on an
  R828D and the Blog V4 and V4L.

To move to a newer librtlsdr:

```sh
git clone https://gitea.osmocom.org/sdr/rtl-sdr.git /tmp/rtlsdr
git -C /tmp/rtlsdr checkout <new-tag>
cd /tmp/rtlsdr && for p in <repo>/android/third_party/patches/*-librtlsdr-*.patch; do patch -p1 < "$p"; done
# then copy src/librtlsdr.c, src/tuner_*.c and include/* over the vendored tree,
# regenerate the patches against the new baseline, and update the table above;
# record the SHA-256 of the new tag's unpatched copy of every file
# LIBRTLSDR_UPSTREAM_HASHES names (tests/tools/test_airspy_packaging.py):
# src/librtlsdr.c, src/tuner_r82xx.c, include/rtl-sdr.h and include/tuner_r82xx.h
```

### The libusb patch

`0001-libusb-bound-the-synchronous-control-wait.patch` is already applied to the
vendored copy (its `config.h` is upstream's `android/config.h`). A synchronous
control transfer waits at most its timeout plus `LIBUSB_SYNC_CONTROL_GRACE_MS`
(6 s); one that never came back is abandoned and kept, and its handle retired
with `libusb_retire_device_handle()`: no further transfer or backend call, out of
the poll set, and kept by `libusb_close()` and `libusb_exit()`. The config also
turns on monotonic condition waits. `VENDORED_LIBUSB_RETIRE` builds the core for
the host over a test backend (`tests/io/usb_test_backend.c`); to move to a newer
libusb, apply the patch to the new tag, copy the files over and update the upstream
hashes in `tests/tools/test_airspy_packaging.py`.

### The libairspy patches

`0001-libairspy-wait-for-cancelled-transfers.patch` and
`0002-libairspy-bound-the-transfer-drain.patch` are already applied to the
vendored copy, like the librtlsdr ones.

- It makes the device count the transfers libusb owns. A stop cancels them and
  keeps handling events until each has been called back, so `airspy_close()`
  never frees, and a restart (a retune's stop and start) never resubmits, a
  transfer libusb still owns. A start whose submission fails gives back the slots
  of the transfers it never submitted, waits for the rest and switches the
  receiver off again before it returns, so a start can follow at once.
  A stream that ended by itself is reaped the same way before a start or a
  packing change reuses its transfers. `streaming` and `stop_requested` become
  atomic too, since the library's own threads share them.
  `VENDORED_LIBAIRSPY_TRANSFERS` (a desktop test) drives the library's threads
  against a stub libusb whose cancellations call back late.
- `0002` bounds that wait at `AIRSPY_DRAIN_TIMEOUT_MS` (6 s) from the stop's first
  cancel: a device whose transfer never came back is kept with no further USB
  I/O, and stop, close, start, a packing change and the open return
  `AIRSPY_ERROR_WEDGED` (`airspy_is_wedged()`). `VENDORED_LIBAIRSPY_REAL_LIBUSB`
  runs it on the real libusb core.

To move to a newer libairspy:

```sh
git clone https://github.com/airspy/airspyone_host.git /tmp/airspy
git -C /tmp/airspy checkout <new-commit>
cd /tmp/airspy && for p in <repo>/android/third_party/patches/*-libairspy-*.patch; do patch -p1 < "$p"; done
# then copy libairspy/src/* over the vendored tree, regenerate the patches against
# the new baseline, and update the table above, README.dsd-neo and the upstream
# hashes in tests/tools/test_airspy_packaging.py
```

### Patches the desktop releases share

The Windows ZIP, the Linux AppImage and the macOS DMG build libairspy and
librtlsdr from the pinned upstream sources with the same patch files:
libairspy's `0001` and `0002` and librtlsdr's `0002`, `0003`, `0004`, `0007` and `0008` (`0001` and
`0005` change the Android-only open path, `0006` the Android-only stop), against vcpkg's or the system libusb,
without the vendored libusb patch. `tools/usb_dependency_patches.sh` names that series and
applies it; the vcpkg overlays in `vcpkg-ports/airspy` and `vcpkg-ports/rtlsdr`
list it with its SHA-256, and the AppImage and macOS jobs key their dependency
caches on it.

So every access the patches add to shared fields goes through a small atomics
shim at the top of the patched file: C11 `<stdatomic.h>`, or the `Interlocked*`
functions under MSVC, which has no `<stdatomic.h>` without
`/experimental:c11atomics`. Keep it that way when a patch changes: no GCC
`__atomic` builtins and no `_Atomic` fields.

After changing a patch, regenerate the vendored file from it, run
`tools/check_vcpkg_overlay_pins.sh --fix` to record the new digest in the
overlays (a stale one fails their build), and run the transfer tests:
`VENDORED_LIBAIRSPY_TRANSFERS`, `VENDORED_LIBRTLSDR_TRANSFERS` and
`VENDORED_LIBRTLSDR_ASYNC_ALLOC` build the vendored copies (MSVC included), and
the `DESKTOP_*` tests build the patched upstream sources when you configure with
`-DDSD_TEST_DESKTOP_USB_SOURCES=<dir>` after
`tools/usb_dependency_patches.sh fetch-all <dir>`. Linux and macOS CI do that.

## Codec2, libcurl and expat

All three come from vcpkg and all three are required by the Android presets
(`DSD_REQUIRE_CODEC2`, `DSD_REQUIRE_CURL`, `DSD_REQUIRE_EXPAT`), so a detection
regression fails configure rather than producing an APK that quietly decodes no
M17 voice or has lost the RadioReference import. The triplet links statically,
so they end up inside `libdsd-neo-app_arm64-v8a.so` — there is no extra `.so` to
package and no `System.loadLibrary` change.

libcurl backs the rdio-scanner upload path, the RadioReference client and the map's
tiles (`src/runtime/tile_fetch.c`, HTTPS only, no redirects), all through
`src/runtime/curl_common.c`. `android.permission.INTERNET` is already
declared, and because OpenSSL's compiled-in `/etc/ssl/certs` does not exist on
Android, that helper supplies the trust store itself.

`CURLOPT_CAPATH` alone does not work here, which cost a device debugging session
to establish: the path is set, the directory exists and is readable, no SELinux
denial is logged, and the same store verifies the same chain on a desktop with
the same OpenSSL — yet in the app process the hashed-directory lookup resolves
nothing and every `https://` request fails with `CURLE_PEER_FAILED_VERIFICATION`.
So the system roots (`/apex/com.android.conscrypt/cacerts`, falling back to
`/system/etc/security/cacerts`) are read once into a single PEM blob and handed
to libcurl through `CURLOPT_CAINFO_BLOB`; only the `BEGIN..END` block of each
file is taken, because Android's are a certificate followed by a text dump.
`CURLOPT_CAPATH` is still set, but only reaches a build older than libcurl
7.77.0 — anywhere `CAINFO_BLOB` exists, the blob is what makes TLS work.

expat parses the RadioReference SOAP responses. It is a pure-C port with no Qt
module behind it, so androiddeployqt has nothing extra to package.

## Known limits

- **A save to Download/DSD-neo cut off by a crash or a forced close** (#829) stays hidden from other apps and is deleted
  by Android about a week later; it never shows as a finished file. On Android 10 the half-written file keeps its
  normal name, and a file manager that reads the folder directly (rather than through Android's media store) can list
  it until then.
- **An empty file when Android closes DSD-neo during a save** (#829). If Android closes DSD-neo in the background while
  a save picker (Back up, Export as zip, Save to file) is open, and a place is then chosen in that picker, the picker
  makes an empty file there and DSD-neo, started again, ignores the pick. Delete that file and save again. While
  DSD-neo runs, a save picker the app stops waiting for (the screen that asked for it closed) is closed too, so it
  makes no file.
- **arm64-v8a only.** armv7 would run scalar-only DSP and is out of scope.
- **The map has no offline tiles and no background location** (#800). Tiles load only for the area on screen while
  the phone is online, and the tile server can block an app it sees misusing it (OpenStreetMap's tile policy). Follow
  my position works only with precise location and only while the map is on screen. A system whose identity is learned
  after its first positions starts a second track for the same radio. The desktop app has no location, so it has no
  Locate me.
- **GPS roaming works only on screen and with precise location** (#786). The app has no
  location in the background (no background location permission and no `location`
  foreground service), so leaving DSD-neo or turning the screen off cancels a switch
  the service has not taken yet. Approximate location is not used. Turning DSD-neo's
  location permission off, or from precise to approximate, while it runs makes
  Android close the app, and listening stops. Sites with Extra decoder arguments of
  their own never roam, and Extra decoder arguments in Settings keep roaming from
  working while they are set. Roaming switches only between sites saved on the
  receiver of the site you started. A switch resets what was changed only for the
  old session, as **Stop and switch** does. If Android reopens DSD-neo's screen while it
  was still listening in the background, roaming stays off for that session; stop and
  start listening to use it again. See
  [GPS roaming](../docs/radioreference-import.md#gps-roaming-android) for the rest.
- **One decoder per process.** The service rejects a start unless it is idle.
- **SoapySDR is not supported** and is not planned.
- **No mic input in the UI.** The AAudio backend implements capture, but
  `RECORD_AUDIO` is deliberately not requested.
- **An open output stream is never idle.** Once a chunk of real audio has played,
  `conceal_has_good` stays set for the life of the stream, so the pump keeps waking
  on its 20 ms cadence and topping the device up with concealment whenever the ring
  is empty and the device queue falls below `DSD_AAUDIO_CONCEAL_LOW_WATER_MS`. That
  is what stops a decoder gap from becoming an audible stutter, and the writes are
  paced by the blocking `AAudioStream_write`, but it does mean the pump plus the
  AAudio mixer stay resident for as long as a run lasts rather than only while a
  call is on air. This is the first thing to measure in the battery soak below.
- **Screen readers: TalkBack only, and only from launch** (#782). Qt's accessibility
  bridge, through which an accessibility service reads the app's screens and acts on
  its controls, is on only when a screen reader's explore-by-touch (TalkBack's) was
  on when the app opened (see "Navigation, accessibility and replay" for why):
  - Unless the bridge is on, Switch Access, Voice Access and Select to Speak, and
    TalkBack with explore-by-touch off, get no labels or named actions from the app.
    Voice Access's "Show grid" and Switch Access's point scanning still work.
  - UI automation that reads the accessibility tree sees no app content unless a
    screen reader was on at launch.
  - Turning TalkBack on while the app runs shows a notice, "Reopen DSD-neo to use
    TalkBack": close DSD-neo from Recent apps, then open it again. Closing stops
    decoding. The app never closes itself; OK or Back dismisses the notice, and it
    does not come back until TalkBack is turned off and on again.
  - Turning TalkBack off while the app runs leaves the bridge on until the app is
    closed and reopened.
- **TalkBack can stay on a text field after a system dialog** (#782). Qt carries out
  TalkBack's "focus this" as a keyboard focus, and tells TalkBack it landed only when
  the keyboard focus moves. After a system dialog (the USB permission prompt) closes,
  Qt gives the keyboard focus back to the control that had it, so TalkBack, coming
  back to that control, gets no answer and each swipe asks again. The app lets go of
  a button's or a row's keyboard focus while the window is behind the dialog, so
  TalkBack comes back at once; a text field keeps its focus for the keyboard, so on a
  field TalkBack can still stay put until the screen is touched.
- **TalkBack can stay on a control after a swipe onto a container** (#782). The same
  Qt behaviour: a swipe from a control onto a node that is not a control (a sheet's
  "Dialog", "Scrollable content", "Recent calls", or the unnamed node for the window
  itself) leaves the control holding Qt's keyboard focus, so the swipe back onto it
  gets no answer and TalkBack stays put until the screen is touched. This is a limit
  of Qt 6.11.2's Android bridge; letting the containers take the focus made other
  swipes stick. With Qt 6.11.3, swiping back and forth over Listen's title, pinned
  shortcuts and list did not stick.
- **The first Spectrum open with TalkBack on stalls for a few seconds** (#782).
  Building the screen makes Qt tell TalkBack about each hidden part, and Android's
  main thread waits on the app for each answer: about 2 seconds on an emulator
  (2.1–2.4 s), and earlier versions stall too. The first start after installing the
  app on a freshly booted phone can wait much longer (26 s once on an emulator).
  Later opens are quick. Building the screen a piece at a time did not shorten the
  wait, so it is built at once.
- **TalkBack can skip controls a disclosure has just shown** (#782). Right after
  expanding a section (the key sheet's "Advanced: session direct override") or
  adding a row, the first forward swipe can pass the new controls; Qt tells TalkBack
  nothing when they appear. A second pass reaches them. Switching Listen tabs is not
  affected: with Qt 6.11.3 the first swipe after a switch reached the new tab's
  controls.
- **TalkBack makes a silent stop at the start and end of a screen** (#782). Swiping
  past the last item or back past the first lands once on the window itself, which
  Qt's bridge gives no name.
- **TalkBack's swipe does not scroll Listen's lists** (#646). On a long Listen tab,
  swiping past the last card on the screen moves on to the bottom bar instead of
  scrolling to the next card. This is a limit of Qt 6.11.3's Android bridge. Other
  long screens may do the same. To reach the rest, scroll the list with a two-finger
  swipe, then touch a card: TalkBack goes on from there.
- **TalkBack reads the Network sheet in a fixed order** (#782). With TalkBack on,
  each section lists its entries by frequency, SGID or radio ID rather than most
  recent first: Qt tells TalkBack nothing when rows change places, and a list that
  kept reordering under it made swiping skip, repeat or loop entries.
- **A recreated Activity restarts the app.** Under Qt 6.11.3, a second instance of
  the app's Activity in the running process makes Qt restart the whole process from
  inside that instance's start, with none of the app's teardown: decoding stops at
  once, as if the app had been killed. Android creates one when a configuration
  change is not handled in place, or when a launch does not reach the running
  instance. The app prevents both: it has one instance (`singleTask`), and it handles
  every configuration change Android 16 defines (rotation, dark mode, font size and
  weight, colour mode, a runtime overlay and the rest) without recreating the
  Activity. A restart that happens anyway is recorded on Android 11 and later and
  appears on the next start's `exit:` line (see "How the previous run ended");
  Android 10 keeps no such record, so there it leaves nothing to report.
- **One instance closes pickers and permission prompts.** Because of `singleTask`, a
  USB attachment, a file another app opens with or shares to DSD-neo, a tap on the
  launcher icon and a tap on the decoding notification all bring the running app
  forward, and each closes a file picker or a permission prompt open over it. The
  flow that opened it ends as if cancelled, quietly: a CSV import, backup, replay
  recording or call recording picker ends with no error, and an interrupted location
  prompt returns the site chooser to its idle text, with nothing reported as denied;
  Android asks again on the next tap. Share sheets open in their own task and are
  not affected.

## Diagnostics

Settings → Diagnostics shows current-process decoder and host diagnostics plus a
bounded redacted persistent tail from previous runs, including how Android says
recent app processes ended. It captures no crash stacks or tombstones; the one
stack it records is the main thread's during a stall (see "Main-thread watchdog").
The process ring holds at most 2000 entries, each at most 512 UTF-8 bytes. Pause
freezes the displayed list while capture continues; Copy and Share
include the current ring, after the host records (see below). Clear removes the ring, the host records, pending earlier
records and both persistent stores; records captured after Clear remain available, and each saved store starts again
with the running process's `process:` line (never the cleared session's). Diagnostics deliberately survive decoder
Starting/Idle/Failed transitions.

Host records arriving before the first decode start do not depend on the runtime sink or
stderr pump. Tap installation drains their bounded buffer to the ring and the tail at
Qt's initialized application-data location. The log itself (its directory and both saved
stores) is loaded on a thread of its own, so the service's `nativeInit` on the main thread
does not wait for flash. Until it is ready, host and decoder records wait in that bounded
buffer, a startup-window request is applied when it is ready, and the teardown flush waits
for it only within its own 500 ms bound.

A process-lifetime runtime log tap, the stderr pump, and host messages all enter
`DiagnosticsLog::submit()`. It filters sensitive records before ring insertion and
queues only redacted bytes to one asynchronous writer. Oversized stderr lines
are omitted rather than split into potentially unlabelled secret fragments, and the
stderr lines after a dropped line that could still be its value (one token, key
characters only, or the rest of a quoted string) are dropped with it.
librtlsdr's, libusb's and dsd-neo's own rtl/usb error lines, and the service's
`engine run returned` and `engine configuration returned` lines, keep their negative codes
(`usb_claim_interface error -1`): a record that is wholly one of those producers' fixed
lines is exempt from the key-option rule. So are the numbers in signed measurements and
settings, but only as fields of the producer's own text, with its label before them
(`Tuner error set to -5 ppm.`, `TX Offset: -25;`; a decoded position's `Lat:` field passes this rule too, but
the position redaction then drops its whole record): a number
is never exempt for its shape or its unit, since `-19 ppm` is also option `-1` with key
`9`. A record that echoes a command line (`args:`, `argv`, `cmd`, a quoted option) gets
no exemption at all.

### The persistent tail

The writer keeps the newest 256 KiB as two append-only segments in
`files/diagnostics/`: `tail.prev.log`, then `tail.log`, at most 128 KiB each.
- **Writing:** records are appended, never rewritten (only the load rewrites a
  segment, to scrub it, below). The writer drains every
  250 ms and syncs at most once a second, so a trunked session that prints about
  70 lines a second writes those lines and nothing more. Before issue #745 the
  whole 256 KiB tail was rewritten and synced for every line, about 12 MB/s on a
  P25 trunk.
- **Rotation:** a full segment is synced and becomes the previous one.
- **Limits:** a segment untouched for seven days is deleted at startup. The bounded
  queue drops its oldest records under sustained storage backpressure, and disk
  failures never stop decoding.
- **Recovery at load:** the loader drops a record a crash left half-written,
  deletes temporaries a kill left behind, and splits an older build's single
  `tail.log` at line starts. It also scrubs the stored records as it loads
  them (issue #800): a segment the scrub changed is written back with its old
  modification time (so its seven days do not restart), or removed when that
  fails, and a segment that exists but cannot be read is removed.

### Host and session records

A fast trunk scan prints hundreds of decoder lines a minute, which push the
`[host]`, `[session]` and `[process]` records out of the 2000-entry ring within
about 90 seconds and out of the persistent tail soon after (issue #782). Those
records, the service's lifecycle, the USB steps and how the previous run ended, are
what explains a failure, so they are also kept in a store of their own:
- **Live:** a ring of at most 500 records, each at most 512 bytes and redacted like
  every other record.
- **Saved:** `host.prev.log`, then `host.log`, in `files/diagnostics/`, at most
  32 KiB each (64 KiB together). The same writer appends them on the same drain and
  sync cadence. They rotate, start each segment with the `process:` and
  `session starting:` lines, recover at load and expire after seven days exactly as
  the tail's segments do.

Copy and Share start with these records under `--- host and session records ---`,
the previous run's first under `--- previous run ---`, then give the full log under
`--- all records ---`. The records therefore appear twice when the ring still holds
them. The screen shows the full log only. Clear removes this store with the rest.
The watchdog, teardown, screen and accessibility records below are host records
too. Written from Kotlin, they can come before the native library is ready; up to
64 wait for it in order (later ones are counted and reported as `diagnostics: N
host records dropped while waiting for native diagnostics`), and each also goes to
logcat at once under the `dsd-neo` tag.

**Durable start.** A phone that restarts while listening loses whatever was not
yet on flash. So a start records itself before it touches the device:
- **When:** a USB access request records a `usb access requested:` line first.
  Before the decoder starts, a `session starting:` line records the source, the
  boot count and, for a dongle, its product and VID:PID. Every Play, the same
  source again included, gets its own `session starting:` line.
- **The window:** for the next 10 s every record is written at once and synced.
  The window opens again at `UsbManager.openDevice` and when the service starts
  decoding, and the steps in between log on entry and on return: the foreground
  promotion, engine configuration, the USB open and the first AAudio open and
  start. A start that never returned from one of them still shows how far it got.
- **Best effort:** the start waits at most 200 ms for its line to reach flash.
  Listening never waits longer. A store that refuses to sync is retried once a
  second, never in a loop.
- **Leaving:** quitting and the Activity's teardown flush the tail, with a bounded
  wait.

**Durable stop.** A phone can also restart within seconds of a Stop (#963), so
every stop opens the same 10 s window: the native stop opens it before it raises
the stop, whichever asked for it (Stop listening, the notification's Stop, a USB
detach, the Activity's teardown). The stop's records are then written at once and
synced as they come. The close of a receiver's USB connection is recorded on
either side (`usb: closing connection 3`, `usb: connection 3 closed`), whether the
connection is closed once the engine has let go of it or by a new session's
reopen; a close given up after 10 s records
`usb: connection 3 stays open: the engine still holds the receiver after 10000 ms`
(`its release could not be confirmed` instead when the engine could not be asked).
Each of these records opens the window again first, since the close can come
after the stop's window has run out and can itself take long. A connection an open failed to set up (no usable
descriptor, the device gone meanwhile, the engine refusing it) is closed with no
such records. They stay best effort: nothing waits for them to reach flash, so a record queued
just before the phone goes down can still be lost.

**How the previous run ended.** Each run starts with a `process:` line: pid,
Android version, boot count (`Settings.Global.BOOT_COUNT`), manufacturer and
model, app version. Android 11 and later add up to three `exit:` lines from
`ActivityManager.getHistoricalProcessExitReasons()`, newest first, each with time,
pid, reason (`CRASH_NATIVE`, `LOW_MEMORY`, `ANR`, `SIGNALED`, ...), importance,
PSS and Android's description. A process that recorded a state summary for Android
to keep with its exit has it in parentheses at the end of its line. The app records
one only for the restart under "Known limits", just before Qt restarts the process
(#782):

```
exit: … EXIT_SELF status 0 … (activity: second instance in a running process; Qt 6.11.3 restarts the process)
```

The reason and the status are Android's; the summary names the Qt of the build that
wrote it and says nothing about cleanup. Android 10 keeps no summary.

Each exit is logged once: a launch skips the ones an earlier launch logged (their
time and pid are kept in `noBackupFilesDir/exit-facts-logged`, written only once
the write that carried the lines and a sync of the host store both succeeded,
whichever flush ran them, so a launch that dies first or a store that failed does
not lose them), so the host store does not fill with the same history. Each new
segment starts again with the current `process:` and `session starting:` lines.
The screen, Copy and Share keep the previous run's and this run's `process:` and
`session starting:` lines at the top, however many records the 2000-row limit
drops after them. Each run keeps its own lines, even when two runs started the
same source and wrote identical ones. So a shared report always says which
process, boot and session its lines belong to.

If the boot count changed since the previous run, the run adds `previous run:
Android has restarted since (boot 5 -> 6)`. That is a fact, not a cause. Android
records no app exit when the phone itself restarts, and the boot count rises for
a full reboot and for a restart of the Android framework alike. Read it together
with the previous run's last lines: a session start or decode lines followed by
nothing, then a higher boot count, means Android restarted while or after that
session ran. An `exit:` line timed inside that run means the app process ended
first, for the reason given. The app cannot read why the device restarted; an
`adb bugreport` taken right after the restart has the boot reason.

Sharing creates a temporary text file in `cacheDir/diagnostics/`, exposed through
our separate, non-exported diagnostics FileProvider with a temporary read grant.
Files more than one hour old (either way of the clock) are removed at the next
app start or share, whichever comes first, so a copy an older build shared with
position lines in it does not wait for a share (`DiagnosticsShare.clean()`, from
the host's transfer worker at start; issue #800). The API accepts text,
not paths; systems, preferences, and imported CSVs are outside that provider.
Qt's own provider paths are unchanged.

The app's argv token gate rejects `--show-keys` (including assignment syntax).
`session_args_extra_safe()` is the shared gate for future scan-list generation.
Malformed CLI key diagnostics report the expected shape, never the value.
QString/QML copies cannot promise erasure; only filtered content enters diagnostics.

### Main-thread watchdog

The records in this and the next two sections were added to diagnose two reports
in issue #782: the dim between calls not lifting, and a relaunch waiting on the
splash screen after the app was closed. They change nothing the app does.

A thread of its own (`dsd-main-watchdog`) posts one ordinary message to the main
thread every 500 ms and waits for it to run. One that waits more than 1.5 s is a
stall, and the first stall in any 30 s is recorded as an incident of up to eight
records, each `watchdog: stall <id>.<n> of <total>: ...`:
- **Header:** how long the main thread has been blocked and in which thread state
  (`BLOCKED`, `WAITING`, `TIMED_WAITING`, or `RUNNABLE`, which a native or binder
  call also shows as), how many touch events Android delivered since the message
  was posted, where the activity stood (`activity 2 resumed, window 3 attached`),
  and how many stack frames follow.
- **Screen:** the screen policy's inputs as last applied, and how long ago.
- **Main stack:** up to six records of the main thread's stack, top frame first,
  numbered (`main stack 1-3: ...`); when not every frame fits, the header says how
  many were recorded (`stack of 120 frames, top 31 recorded`).

When the main thread runs the message again, one more record says `main thread
resumed after N ms` and how many touches arrived while it waited. Touches during a
stall mean input still ran while ordinary messages did not. Stalls the 30 s limit
kept out are counted in the next incident's header. When Android freezes the whole
app in the background, the watchdog is frozen too; that time is not counted as a
stall, and a resume names it (`the watchdog itself was held for N ms, not
counted`). The cost is two short messages every 500 ms, for as long as the app
process lives.

### Teardown markers

When the app's activity is destroyed by closing the app (a rotation or another
configuration change is handled in place and destroys nothing), each stage of the
teardown is recorded with how long it took, so a relaunch that waited for the old
process shows which stage held it:

```
teardown: activity 2 destroying at uptime 1234.567 s
teardown: engine stop request took 0 ms
teardown: stopService took 3 ms
teardown: diagnostics flush request took 0 ms
teardown: nativeQuitUi took 0 ms
teardown: Qt event loop returned at uptime 1234.890 s
teardown: QML engine and its models started
teardown: ~BackupModel started
teardown: ~BackupModel took 0 ms
teardown: ~CallHistoryModel started
teardown: ~CallHistoryModel took 41 ms
teardown: ~SignalSearchModel started
teardown: ~SignalSearchModel took 2 ms
teardown: ~RadioReferenceModel started
teardown: ~RadioReferenceModel took 1012 ms
teardown: QML engine and its models took 1090 ms
teardown: decoder host started
teardown: decoder host took 1 ms
teardown: USB receiver release started
teardown: USB receiver release took 180 ms
teardown: main() returning at uptime 1236.190 s; flushing, at most 500 ms
```

The models whose destructors can wait (`~BackupModel`, `~CallHistoryModel`,
`~SignalSearchModel`, `~RadioReferenceModel`) each mark their stage inside the QML
engine's; `~BackupModel` waits at most 2 s for a backup save, then leaves it behind.
A stage that started and never took is the one that held the teardown;
when the last record is a stage's `took`, the hold is in an object no marker covers
(other models, the app's settings, the QML objects). A watchdog incident during the
wait names the activity `in Qt teardown`. Uptimes on the Kotlin and native sides
are the same clock, so they line up. The teardown waits for one diagnostics flush
only, `main()`'s final one, bounded at 500 ms; the activity's and the quit's only
start one. No record can follow the final flush durably, so its own time is
reported by the next start of the app's screen: `teardown: the previous process's
final diagnostics flush took N ms`, with `, and timed out` when its bound ran out
or `, and failed to write` when the store could not write or sync it.

The `USB receiver release` stage (issue #979) is what powers a dongle down when the app is closed while it
receives. The engine closes its receiver on its own thread, and the process ends as soon as `main()` has returned,
so `main()` asks the engine to stop as soon as its event loop has ended and then, once the stages before this one
are done, waits here at most 2 s more, while the session still owns a local receiver (its run has not ended, or a USB descriptor is still held). A session on
rtl_tcp or a file is not waited for. When the 2 s run out the app exits anyway and says which it was:
`teardown: the USB receiver is still open after N ms; exiting`, or
`teardown: the session's engine has not finished after N ms; exiting` when no descriptor was held at the last
look but the session's run had not ended: its cleanup after the receiver's close was still going (uploads still
queued, for example), or the session had not opened its receiver yet, or its mode opens none. Neither record says
whether the dongle was powered down. For an RTL-SDR the decoder's own records around the close say what happened:
`RTL-SDR: closing the receiver`, then `RTL-SDR: receiver closed in N ms`, and
`rtlsdr: tuner power-down incomplete (rc=N)` when the power-down's last attempt ended negative (a refused enable the
tuner did not confirm by a standby of its own, or a failed tuner exit) and the dongle did not wedge (a wedged dongle
has records of its own). The line reports what the driver was told, not the
chip's state: its absence does not show that the tuner is asleep (the E4000's standby reports no failure, and the
FC0012, FC0013 and FC2580 have no standby). See [Power](#power) for what the app cannot do.

### Screen records

Each time the app writes the screen's brightness for the dim, or the dim it wants
changes without a write, it records `screen: change <n>: ...`: dim on or off, the
brightness requested and read back from the window (or why nothing was written:
`brightness already <v>`, `no attached window`), the policy's inputs (mode, delay,
session, visible, focused, top, multi-window, screen on or off, what it wants, and
what engaged it, such as `engaged by touch 300 ms ago`) and the activity. A written
change is followed to the screen: one more record says `traversal after X ms, draw
after Y ms on window W`, `no draw within 2000 ms`, or that a later change replaced
it. So a change that never drew is told apart from one that drew while the panel
stayed dim, which points at the platform. Change records come at most once a
second; of the changes inside that second, only the latest is recorded, at its
end, saying how late and how many changes it replaced.

A touch that comes down while the screen is dimmed is recorded as well, at most
once every 5 s (the next record counts the ones left out): `screen: touch while
dimmed: swallowed, dim off`, `passed on, dim still on`, or `not taken: the screen
policy follows another activity`. A tap that reached the app but did not lift the
dim leaves this record; a tap that never reached the app leaves none.

### Accessibility records

Each launch records whether Qt's accessibility bridge is on (#782; see "Known
limits"), with flags and counts only, never another app's name:

```
accessibility: bridge off at launch (touch exploration off; accessibility on, 2 services bound)
accessibility: bridge on at launch (touch exploration on; accessibility on, 1 service bound)
```

- `; restart notice pending` follows when touch exploration was on but Qt left the
  bridge off, so the notice is owed: accessibility was not enabled yet, or the app
  could not set Qt's variable and a value left over from elsewhere keeps it off.
- `; not frozen, so Qt follows later changes` follows when the app could not set
  Qt's variable and no value was left over: the record before it says
  `accessibility: setting QT_ANDROID_DISABLE_ACCESSIBILITY failed (errno N); …`. Qt
  then turns the bridge on and off with any accessibility service, as before #782,
  and the edges below read `…; the bridge is not frozen, so Qt follows it`.

Later changes are recorded as they happen: `accessibility: touch exploration turned
on; the bridge stays off until the app restarts` (TalkBack turned on after launch),
`… turned off; the bridge stays on until the app restarts`, or plain `… turned on` /
`… turned off` where the bridge state already matches. The notice adds `accessibility:
notice shown`, `acknowledged` (OK or Back), `dropped` (closed by the app leaving the
screen; it shows again at the next return while TalkBack is still on) and `notice
could not be shown; it waits for the next resume`. `qml: setting QV4_GC_TIMELIMIT
failed (errno N); the collector keeps its time slices` is the one other launch
record (see `docs/code_map.md` "QML garbage collector").

### Reading a shared report

In a release build the app's own stack frames are obfuscated, with line numbers
kept: retrace them with the `mapping.txt` of that exact APK ("Release optimization
and JNI"). In the watchdog and screen records, a word the key filter would drop the
whole record for is broken with a `*` (`dispatchK*yEvent`, `javax.crypto.A*S`), and
a dash that reads like an option becomes `~`. That is deliberate, not corruption:
without it the filter would drop the record and everything correlated with it.

### Monitor site identity

Tap the site row between the Monitor's call panel and action buttons to open the
site details. The row and the sheet follow the carrier being decoded: they show
only what this carrier sent in a message that passed its own check (CRC, FEC or
a confirmed transmission), never a Phase 2 seed, a `--tetra-net` preset no
checked block proved, a control channel the decoder returns to, or a value
another carrier left. P25 NAC, WACN, SYS, RFSS/SITE and LRA each appear once
received; a conventional Phase 1 NAC alone is useful identity even without the
complete Phase 2 parameter set. The sheet also shows DMR color code/site
text/rest LSN/Hytera XPT free LCN/trunking type/Tier III system code, NXDN RAN
and location codes (Area, site code and Type-D system for IDAS), EDACS site,
system, area and control channel LCN, the dPMR color code or M17 CAN, TETRA
MCC, MNC, color code and location area, the control channel frequency where
this receiver heard the control channel, and the voice frequency being followed.

A DMR carrier confirmed as RAS (Restricted Access to System: its control and data
fail the standard CRC, two bursts with that signature on this carrier) shows
**Access RAS** in the sheet. RAS bursts that verify under the default access key
Capacity Max systems have been seen to use decode without Relaxed CRC, and the
sheet says so while every RAS burst heard verified. Once the
carrier also sent RAS bursts that do not verify, and while Relaxed CRC is off, the
sheet explains it in the terminal notice's words and offers **Turn on Relaxed
CRC**, which sets the running session and the app preference below; under a scan row whose own `--strict-crc`
decides for the channel it says so instead. Once Relaxed CRC is on it says the
system's control and data decode.

The sheet's **Phase 2 seed** row shows the WACN.SYS.NAC triple the Phase 2
descrambler runs on (for example `BEE00.348.293`), marked "(set)" when `-X` or
the menu set it by hand. It is configuration, not received identity, so it never
takes the NAC row's place; **Phase 2 parameters** says whether it is complete.

When sync is lost the identity stays as last heard on this carrier: the row
dims and the sheet labels it as retained. Any change of carrier (a retune, a
scan step, an input switch, a trunk-scan target switch) clears it, and the next
carrier shows only what it sends. A trunking follow keeps the system and drops
the access code until the new channel sends its own. Starting, stopping to Idle
and failure clear it too. Unknown fields are omitted; the row is hidden when no
identity fields are available.
Emergency calls carry an EMERGENCY badge on the monitor (including the other TDMA
slot), recent calls, and history. The notification title prefixes the lead call
with EMERGENCY. Native notification records and `DecoderStatus.kt` use wire v4:
each of the two slot records ends with emergency, priority, the call kind, the
target's own label and the protocol's name (14 slot fields), and the header carries
the audible-audio stamp and its age at indices 9 and 10, which the screen modes read
(see [Screen](#screen)).
Call-history JSON stores `"em": true` only for emergency rows; older history
without that optional key remains readable. Emergency indication persists when
later fragments enrich a history row. The notification channel remains
`IMPORTANCE_LOW`; an opt-in heads-up channel is a follow-up.
### P25 network announcements

During P25 reception, the Monitor's **P25 Site → Network** entry opens a read-only
sheet with Neighbours, Patches, Affiliations and Radios. Empty sections show
“(none announced)”. Neighbours show the current control channel `[CC]`, candidate
`[C]`, frequency, site identity and CFVA status. Each list shows at most 100 recent
records and refreshes only while the sheet is open. Starting, Idle, Failed and
trunk-scan target changes clear these live records. An Affiliations or Radios row
names its radio and talkgroup after the ID, `RID:1234567 (Engine 7) · TG:100 (Fire
Dispatch)`, when a list or an over-the-air alias names them for the system on the air,
as the Activity screen does.

The Monitor entry is the WP-F2 fallback until WP-F1's SiteSheet is integrated;
move the entry there with the `siteProtocol === "P25"` guard. There is no Tune
control in v1. The deferred neighbour Tune work must restrict `RTL_SET_FREQ` to a
running single-system P25 trunk session with the same WACN/SYS. CC selection
preserves user lists but clears site metadata; crossing systems requires restart.
### Decryption profiles

Saved systems and scan entries can select shared **Decryption keys** profiles.
Automatic collections select by received key ID where the protocol supports it;
DMR profiles can also map group calls to a stored key ID. Direct channel/stream
keys and vendor modes are explicit alternatives. Formats, storage, migration and
scope are documented in [decryption profiles](../docs/decryption-profiles.md),
including how to [add a P25 AES-256 key](../docs/decryption-profiles.md#add-a-p25-aes-256-key)
and keep a session override after Stop.

Monitor → More → Decryption shows per-slot received identifiers, selected key
source and availability separately from listening policy. Key material availability
is not proof of successful decryption. Live changes remain Pending until the
decoder answers. Applying an unchanged direct draft does nothing. Profile changes
can update session defaults or the active supported scan target; the dialog names
that scope. Saved profile edits take effect on the next start or explicit Apply.

New RadioReference imports keep encrypted and partly encrypted talkgroups enabled.
The review also offers explicit exclusions; those exclude entire talkgroups,
including clear calls. Refresh keeps the import's saved choice (including older
imports' exclusion behavior). Supplying keys never silently unblocks a talkgroup.

### Navigation, accessibility and replay

**Signal search**, first on Listen's **Explore** tab, searches configured frequency ranges
using internal RF power measurements, then identifies and monitors detections.
Ranges have independent detection sensitivity and listening squelch. The default
digital probe is three seconds, followed by explicitly unresolved NFM monitoring;
Hold, Skip, session/permanent avoids, detection history and Save as system are
available. Search owns the radio exclusively and follows the existing background
listening preference. See [Signal search](../docs/signal-search.md) for controls,
limits, persistence and measured performance. **Export detections…** and **Export avoids…** save the detection
history and the avoid lists as CSV files through the save picker (or to Download/DSD-neo when the device has none);
they are not part of a backup.

Android Back dismisses input, then the top dialog, then the pushed screen or
wizard step. Root Back follows the background-listening preference. Monitor's
More menu reaches History, Settings and Diagnostics without stopping the session.
Preferences identify changes that apply at the next start. **Decoding → Voice hang time**
defaults to 2.0 seconds (0.0–30.0); a saved system can override it under Advanced,
or leave its field empty to follow the app default. Extra decoder arguments containing
`-t` take precedence. Channel scanning enabled with `-Y` also uses this value as
its dwell timer; scan lists have separate dwell settings.

**Decoding → Relaxed CRC** (off by default) accepts control and data whose CRC
check failed and marks them; DMR RAS systems need it, except for control and call
headers that verify with the default RAS key. Every session the app starts
(a saved system, Explore, a search hit, a scan list) gets `-F`, unless the system's
or the app's Extra decoder arguments contain `-F` or `--strict-crc`, which win. It
also applies to the running session at once: the switch shows that session's value
until it confirms. While a scan row with its own `-F` or `--strict-crc` is on air,
the row decides for its channel and the switch says so (**This channel: Off (scan
row)**); the switch edits the value beneath it.

The wizard's **Auto** decode chip is the default: it decodes every digital mode
except TETRA (NXDN included).

To check P25 timing, Extra decoder arguments must include a writable filename,
for example `--p25-sm-log /data/user/0/io.github.arancormonk.dsdneo/files/p25-sm.log`.
Effective hang time and carrier-release events are appended to that file, not
the Diagnostics screen. Stop listening before retrieving it. On a rooted test
emulator, use `adb root` followed by `adb pull` with that path; a debuggable build
can use `adb exec-out run-as io.github.arancormonk.dsdneo cat files/p25-sm.log > p25-sm.log`.
Production builds on non-rooted devices do not expose app-private files through
adb. Remove the argument after testing to stop the log growing. Argument
construction is also covered by the host tests.

Controls expose named accessibility actions, keyboard focus and 48 dp targets.
From a keyboard, Return, keypad Enter and Space press the focused control.
TalkBack reads the bottom tabs as radio buttons and says "checked" on the one
shown.
A screen reader reaches them through Qt's accessibility bridge, which the app turns
on only when a screen reader's explore-by-touch (TalkBack's) is on at launch (#782).
Unless the bridge is already on, no other accessibility service gets app content:
Switch Access, Voice Access, Select to Speak, and apps that bind a service for other
reasons, such as remote-control or call-recording apps. Qt 6.11.3 turns the bridge on
for any of them, and each item it shows or hides then costs Android's main thread a
task that makes 8 blocking round trips to Qt's thread. A scan hopping between targets
raised dozens a second, so the main thread fell more than a minute behind: the dim,
Stop and Start waited, and Android reported the app not responding. What that costs
those services' users is under "Known limits".
Text uses Android's per-size SP conversion, including nonlinear large-text scaling.
The app's effective theme controls system-bar icons. Expanded windows use a
navigation rail; short Monitor windows keep frequent controls above Stop.

Source failures identify the attempted input and offer Retry, Edit source and
Details. RTL-TCP connection establishment is bounded to ten seconds after DNS
resolution and checks cancellation during the connection attempt. Notifications
are explained when background listening first becomes useful; denial leaves the
foreground UI usable. Audio output reports the active device route and follows
Android's routing controls.

New replay picks are copied to durable app-private storage. When a copy fails, the wizard says **Could not copy that
file.** under the file, adding **The previous file is still selected.** when one was; when no picker can open, it
gives the reason there instead. Existing saved cache
copies are migrated when available; missing files can be reselected through Edit.
File details show the basename, size and modification time. Replay completion is
retained with a Play again action. Progress is not invented when the input backend
cannot report it. History rows open full details, including timestamps and messages.

The Spectrum view is view-only during an I/Q replay: the replay plays the tuning its
capture recorded, so tapping, stepping, **Go to** and **Explore from here** are not
offered, and the view says **An I/Q replay cannot retune: it plays the tuning it recorded.**

A typed frequency wins over a scan; a tap or a drag does not. While a scan list runs,
its Spectrum view stays **VIEW ONLY** for taps and drags, but **Go to** is offered and
says that tuning pauses the scan; **Tune** pauses it and the receiver stays on the
frequency until you resume. Once paused, the scan list's Spectrum view works as
Explore does (tap, drag, step and **Go to** all tune, and the scan stays paused,
except for **Go to** on a scan entry, below) until
**Resume scan**, and for the rest of the session if the paused scan is stopped. A saved
system that scans its channel list stays view-only until **Explore from here**, whose
confirmation says it pauses the scan rather than ending it; paused, it still takes
**Go to**. While a scan is paused, Spectrum and Monitor offer **Resume scan**: a channel
list carries on from the channel it stopped on, a scan list returns to the target it
left. Monitor's header reads **SCAN PAUSED · 3 targets** (or **channels**) instead of
the scan position, the session is named **Exploring** until the resume, and **Resume
scan** takes the place of **Hold**, **Avoid**, **Prev** and **Next**. A pause made from
the terminal or the API shows the same way.

**Go to** a frequency that is one of the scan's entries (a scan-list entry, or a channel
of a saved system that scans its channel list) does not pause the scan: the scan moves
to that entry and holds there, with the entry's own mode, keys and options (a paused
scan resumes there). For a trunked system the scan goes to its control channel, which
may not be the frequency you typed. **Hold** shows it held once the radio is there; tap
**Hold** to let the scan go on. An entry that is avoided, or that no list switched on
holds, is not taken: **Go to** pauses the scan as usual and the message says why. Only
**Go to** does this: on a paused scan, a tap, a drag or a step to the same frequency
tunes it with your usual settings. The Go to sheet says so while a scan runs.

In Explore, when the frequency you are on is a scan list's entry or a saved system,
Monitor (above Recent calls) and Spectrum (beside **Save**) offer to listen to it with
its own settings. For a scan-list entry the button reads **Listen with its settings**:
it stops Explore and starts that scan list held on the entry, which **Hold** shows once
the radio has landed there; tap **Hold** to let the scan go on. For a saved system it
reads **Start “Name”** and starts that system, as Signal search does. A saved system
added to a scan list is also that list's entry, so its frequency offers both: the list
held on it, and the system on its own. With several on the frequency, the button opens
a list of them. The hold is for that one start: **Retry** and later starts of the list
scan it as usual. A frequency that is only in a channel map, a turned-off entry or a
draft list offers nothing. While a scan list you paused (or left with **Explore from
here**) is on screen, the button offers only the entries that session would take now,
saved systems added to its lists included: as the session started them (an edit you
saved since, or a list you deleted, takes effect at the next start), on a list that is
switched on, and not avoided. It takes you back in place: the scan resumes on the entry and holds it, with
its other lists kept. Other lists and saved systems are not offered there, since
starting one would end that session. It also leaves out an entry whose channel width
your radio can't take at its current rate.

While a scan runs, Monitor's scan row under the call offers **Hold** (stay on this
channel), **Avoid** (skip it for the session), **Prev** and **Next**. **Prev** steps
back one channel (or scan-list target) in the list **Next** walks, and the scan carries
on forward from there. Both need a radio input (or a rigctl peer) to retune. With large
text the four buttons take two rows of two. If trunking or anything else takes the tuner
while **Go to** is open, the sheet closes and says why.

Once something is avoided, the **SCAN AVOIDS** row shows how many channels (or scan-list
targets) are out of the rotation, with **Show** and **Clear**. **Show** lists them, each
with **Put back**, which returns that one to the rotation without retuning; **Put all
back** does the same for every one, as **Clear** does. Both still work while the scan is
paused. Avoids last for the session and are never saved.

The line under the Spectrum view's sync and SNR names the system on the carrier
being decoded, from the same received identity as the Monitor's site row: the
access code first (**CC 1 · Rest LSN 3**, **NAC 293 · SYS 348 · RFSS 3 · SITE 21
· WACN BEE00**, **RAN 5**, **MCC 262 · MNC 1001 · CC 25**). Where it does not
fit, whole parts drop from the end and **…** says so; a part is never cut from
its value. When sync is lost the line keeps what was last heard on this carrier,
dimmed and led by its protocol (**DMR · CC 1**), and any retune clears it. At
large text sizes the strip grows to keep both lines clear of the waterfall, and
the **VIEW ONLY** / **TAP TO TUNE** pill moves under the frequency where the two
no longer fit side by side.

Each call in History and Monitor's Recent calls names the access code of the carrier
it was decoded on right after its talkgroup and source: a DMR or dPMR color code
(**CC 1**), a P25 network access code in hex (**NAC 293**), an NXDN radio access
number (**RAN 5**) or an M17 channel access number (**CAN 0**). The frequency the
call was heard on closes the line, so a narrow phone cuts it off first. The details
sheet spells both out (**Color code 1**, **Frequency 851.0125 MHz**). A call whose
code or frequency is not known leaves it out. An analog call shows its tone where a
digital call shows its access code (**CTCSS 100.0 Hz**, **DCS D023N / D047I**), and its
details say what it was heard in (**Analog NFM**, **Analog AM**, or **Analog** when
that is not known) where a digital call says Encrypted or Unencrypted.

History's search finds a call by its talkgroup, unit, name, message text, channel or
the frequency it was heard on. A frequency needs its decimal point (**851.0125**,
**851.**) or the unit (**851 MHz**): a bare **851** searches talkgroups and units
only, so a talkgroup search on an 800 MHz system does not return every call. Type
as many digits as the row shows, or the six the Site sheet prints. A row the search
found by its frequency leads its line with that frequency.

Tap a row in History or Monitor's Recent calls to **Hold TG** while listening to
the same saved system. The held talkgroup follows the decoder's state; release it
from the details or Monitor. Explore sessions and scans (including scans enabled
through Extra decoder arguments) cannot start a history hold. Hold waits for
the effective session settings to arrive after startup. Rows heard during
those sessions or saved before system identities were recorded remain ineligible,
even after starting a single saved system. A running session can still release an
existing hold, including from a different system's row with the same talkgroup ID.
Calls heard after you tune by hand (**Go to**, a tap or drag, or a frequency entered at
the terminal or the API) or after **Explore from here** takes the tuner from a scan or
trunking are filed under **Exploring**, however late History reads them; the call the
tune or release cut off keeps the system it began on, and so do calls heard after an
**Explore from here** that has not tuned anywhere yet. While you hold the tuner,
History offers no **Hold TG**, even for calls heard before.

The other active slot's **SLOT n** strip has its own **Skip** (off, as the hero's, for a
call with no number to act on or addressed by callsign; on for a private call whose
destination is known) and a **More actions** menu with **Hold TG** (**Hold radio** on a
private call) and **Avoid TG**/**Lock out** (off wherever **Skip** is, and for every
private call). Holding that ID replaces any existing hold; only group calls to it and
private calls with that radio are heard then, on either slot; **Release hold** clears it. The menu closes
if its slot or talkgroup changes or the call ends.

The hero stays on the earliest-started identified active call when the other slot
starts; the notification uses the same rule. A named call always takes the hero from
a call no radio was named on, whichever started first.

A private (radio-to-radio) call carries a **PRIVATE** tag and headlines the other
radio: its name from the radio list, else its callsign, else **ID** and its number,
else **Private call** while the destination is unknown. The talker stays on the line
below. A call no radio was named on headlines its protocol: **TETRA call** or **DMR
call** (with "identity not decoded", since TETRA and DMR normally name both parties),
**ProVoice call** or **X2-TDMA call**. A DMR call shows this way while its voice is
heard and its IDs cannot be read: an over-the-air encrypted call, a call whose header
was missed, or the first moments of a call joined mid-transmission, until its talkgroup
arrives. It is shown while its last voice frame is at most half a second old, read
each time the screen or the notification refreshes, with no ended hold. The SLOT n
strip headlines such a call the same way and tags a private call **PRIVATE**, with no
note; the hero and the notification add **PRIVATE** / **Private** for a private call
and "identity not decoded" / **Identity not decoded** for a TETRA or DMR call no party
was named on, both for a private call that named neither. The notification shows the
algorithm an encrypted call uses, and its key ID only where the call's own messages named
one, beside the algorithm that message named. If the input stalls while the receiver follows a call to a voice channel, the
notification still drops the call when its time is up, and its frequency line then reads
the control channel though the receiver is still on the voice channel. The other way round,
while the receiver follows one call shortly after a grant it did not follow (a call still
in recent activity), the frequency line beside a call can name that voice channel though
the receiver never went there.

### Scan lists

**Import target CSV** opens the file picker. Select the target CSV and
the companion files requested by the import flow, review the read-only target
preview, choose the receiver settings, name the list and Save. Play uses the stored
CSV directly, preserving its supported options and their precedence over session
defaults. Blank target settings inherit. The original documents can be removed
after import; private copies survive process restarts.

The CSV remains authoritative; its rows are not converted into manual entries.
Select another imported target CSV in the list editor or use **Update from file**
in the imports library to change target contents. Replacement and removal require
an idle decoder. Failed replacement keeps the previous file usable. Removing a
referenced target asset marks its lists as drafts; removing a list's fallback
talkgroups or radio IDs file clears it from the list, which keeps running without
it. Deleting a list keeps shared assets. A removal that cannot save those changes
or finish removing the file says so and keeps the file's row in the library;
remove it again to finish. Validation reports the failing row/field without
displaying key values. When the import refuses a target CSV, the reason stays
under the Entries choice until another target CSV is chosen, the list switches
to saved systems & frequencies, or the editor closes; Validate and Save then say
the list has no target CSV yet.

Listen's **Scan lists** tab combines saved systems and bare frequencies (P25, DMR, NXDN96,
NXDN48, dPMR, D-STAR, YSF, M17, TETRA DMO, NFM and AM) into a single trunk-scan session. The
simplex digital entries (dPMR, D-STAR, YSF, M17 and TETRA DMO) are conventional only; a list with
a TETRA DMO entry runs the whole session at 72 kHz under **App default**, and a list set to another
bandwidth is refused at start (see
[Simplex digital targets](../docs/trunk-scan.md#simplex-digital-targets)).
Use the visible Edit action (or long-press) to edit entries, order, timing,
modulation and gain. Choose one USB or RTL-TCP tuner for the list; it replaces
individual systems' source, endpoint, PPM, bandwidth and bias-tee settings.
While Settings → **Receiver** names a receiver, it replaces the list's tuner in
turn (source, serial, endpoint, PPM, bias tee and Airspy settings; the list's
gain and bandwidth stay), so lists saved on different tuners can scan together
(see [App receiver](#app-receiver)).
Scan lists use the app's voice hang time; per-system hang-time overrides do not apply.
`-t` is separate from idle dwell on every target and the activity hold on conventional
targets. The list editor can select imported group/source CSVs from the existing library.
It has no field for the per-visit cap; add `--scan-max-visit-ms <ms>` to Extra decoder
arguments to cap every target in the session.
The editor's Advanced section has **Voice only** and **Skip silent channels**. Skip silent
channels moves on from a conventional target as soon as a quick signal check finds it silent,
instead of after its idle dwell; weak or very short transmissions can be missed, and trunked
systems, an open squelch, holds and receivers that cannot measure the channel (a native Airspy
among them) keep normal timing. While it runs, the Monitor screen's scan timing line reads
**Quiet check** while a target is being checked, and **No check:** with the reason (input,
tuner, rate, width or modes) where it cannot be; the log says how to fix it, and a screen
reader hears what the line means once each time it changes. Both checkboxes are saved with
the list but apply to the whole session at its next start: lists that differ cannot scan
together ("Different skip-silent setting"). An unchecked box stays off even when Extra
decoder arguments load a config file
(`--config`) that turns its setting on. See [Skipping silent channels](../docs/trunk-scan.md#skipping-silent-channels).
The list gives each entry the squelch of its saved system; an entry with none runs the
session's, which on NFM and AM entries is the app's default ([Squelch](#squelch)). Any other per-target squelch is CSV-only: import a target CSV whose `options` carry
`--squelch-db <dB>` (whole dB from -120 to 0, 0 = off, omitted = inherit). It is not a
decoder argument, so Extra decoder arguments cannot set it. The target preview lists each
target's squelch, or inherit. While such a target is on air, the Radio panel shows its
threshold with a **row** badge and the default beside it; the squelch buttons change that
default, not the target's value.
Per-system groups and keys remain isolated on rotation; source aliases are global
and differing system alias files produce a warning. Unsupported settings are
refused rather than dropped. See [scan-list rules](../docs/trunk-scan.md#qt-and-android-scan-lists).

Validate checks a draft without saving. Save validates first; Save draft retains incomplete lists as **Not ready**, which cannot start. Cancel discards only unapplied edits, and removal asks for confirmation.

Several lists can scan in one session: a ready list's More menu offers **Scan with other lists…**, where you switch on
the other lists to scan with it and tap **Start N lists** (up to 8 lists, all on the first list's receiver and
settings; a list whose receiver or scan settings differ is greyed out with the first difference). While that session
runs, Session options → **Scan lists** switches each list on or off for the session only. Every list starts switched
on. Its call recordings, whichever list they were heard on, are filed under the list you started from. See
[Several lists](../docs/trunk-scan.md#qt-and-android-several-lists).

USB lists use the same permission gate as saved systems. A failed or cancelled
start does not change last-started preferences or list recency; those update only
after engine initialization; an **Explore from here** taken while the list is
still starting does not change what is recorded. Monitor shows the active target ID,
ordinal/count and hold state, or **SCAN PAUSED** with **Resume scan** while paused.
System source-alias paths that the list replaces are not validated or opened; the
list's effective alias file must be readable.
Generated CSVs may contain keys, are private app inputs, and must
not be exported or logged. QString/QML key copies cannot guarantee memory erasure.

### Listen tabs

Listen shows one group at a time under three tabs, **Systems**, **Scan lists** and **Explore**, which stay in place
under the title (and the Pinned row) while the list scrolls. On a short screen, where tabs that stay in place would
leave the list less than half of Listen (a phone held sideways at a large text size, say), the tabs are the first
thing in the list instead and scroll away with it; this follows rotation and text size as they change:

- **Systems**: **+ Add a system**, then the saved systems, with search and sort (see below).
- **Scan lists**: **+ Add a scan list**, a line saying what a scan list is for while there is none, then the lists.
- **Explore**: **Signal search**, then **Explore the band**.

A failure, a finished replay, a backup's result and the receiver's details show at the top on every tab. The tab's
name is the group's heading. Listen opens on the tab last chosen on this phone; that choice is not in backups, and a
restore keeps it. While a Listen menu or sheet is open the tabs are greyed out and do nothing.

Saving a system (adding one, editing one, or saving a Signal search detection or a RadioReference import as one)
switches Listen to **Systems**; saving a scan list, or saving it as a draft, switches it to **Scan lists**. A screen
still open on top stays open (Signal search after **Save as system**, or a session's monitor), and Listen shows that
tab when you get back to it. Nothing else switches the tab: a save that fails, leaving an editor without saving,
removing something, pinning or unpinning, and a start that is refused or fails all leave Listen on the tab it was on.

Each tab keeps its own place in the list while the app runs: going back to a tab shows it where it was left, and a tab
not shown yet starts at its top. When Listen scrolls to its top to show a failure (or, with a USB receiver, a session
that ended), that is the tab's place, and nothing scrolls the message away until you scroll or move on with the
keyboard.

From a keyboard the tabs are one Tab stop, the current tab: Left and Right move to the next tab and show it, Home and
End go to the first and last, and Enter or Space shows the focused one. When the tabs are in the list, a tab chosen from
the keyboard stays in view, so the list stops short of the tab's place if it has to. TalkBack reads each tab as a radio
button, "checked" on the current one, because Qt's Android bridge has no tab role.

### Searching and sorting saved systems

Once you have a saved system, **Systems** shows a **Search saved systems** box and a **Sort** button above the
cards. Search matches a system's name, its site names, its state and county, its protocol (P25, DMR and so on) and
its frequencies. Type several words and a system must match all of them; type a frequency such as `851.0125`,
`851` or `460000 kHz` to find the system that uses it. A line under the box says how many it shows, such as
"3 of 40 systems", while a search is on, and **Clear search** empties it. When nothing matches, Listen says so and offers **Clear search**.
TalkBack reads the result count once after you stop typing.

**Sort** offers:

- **Order added** (the default): the order you saved them in, so nothing moves when you update a system.
- **Name**: alphabetical, with numbers in numeric order ("System 2" before "System 10").
- **Place**: grouped under the state's name, then by county. Systems with several states come next, then
  systems with no place.
- **Nearest** (phones with location only): closest first, by the nearest of a system's sites that you have not
  avoided and that has coordinates; those with every site avoided or no coordinates follow. Nearest asks for your
  location with **Use my location**, and reads "Showing names until a location arrives" until it has one. Once
  it has a location, a line says where it came from and offers **Update location**. A location older than 24
  hours is not used, and the list falls back to name order until you update it.
- **Last listened**: the most recently heard first; a system you have not listened to follows, by name.

Each phone remembers its sort; it is not in backups, and a restore keeps it. Sorting never changes your saved list,
only how it is shown. A system with several sites is one card with a site button, also when its sites are saved on
different receivers (see [App receiver](#app-receiver)). With TalkBack, a sort or search reorders the list in one
step, so swiping follows what is on the screen.

Place and Nearest need to know where each system is. A system you imported from RadioReference carries its places;
for the rest, **Update from RadioReference** (offered under the sort button in Place or Nearest order when systems
have no place yet, as "12 saved systems have no place yet", and in a card's **More** menu) fetches them for your
RadioReference-linked systems. The line's update covers only the systems it counts. It needs your RadioReference
sign-in and only changes names, positions and places. See [RadioReference
import](../docs/radioreference-import.md#places-and-update-from-radioreference).

### Pinned shortcuts

Listen keeps up to 6 shortcuts in a **Pinned** row above its tabs: a saved system (the whole card), one site of a
grouped system, a scan list, Signal search or Explore. A tap does what the shortcut's own control does: a system or
site starts (a grouped system opens its site list when it has no playable site or more than one), a scan list starts
on its own, Signal search opens, and Explore starts on its radio or asks for one. The row is one line at every text
size and stays in place while the list scrolls. It shows the pins that fit whole, in the order they were pinned, then
the next one cut short with "…" when there is room for a few letters of it (TalkBack still reads its whole name), then
**More** (read as "All pinned shortcuts"), which opens the **Pinned** sheet: every pin, each with **Unpin**. A pin
whose system, site or scan list is not found right now (its saved file could not be read, say) stays pinned and still
counts toward the 6: the row leaves it out, and the sheet shows it greyed out, to unpin, until it is found again.
Removing a saved system, site or scan list unpins it; a pinned system moves to another of its sites when one site is
removed or edited out of the group. A card has one system pin: when two pinned cards become one (an update that groups
a system's sites on several receivers into one card), the first pin is kept. A site pin names the site's receiver
too ("<System> · North · USB") when its card holds that site more than once. A pin never changes what auto-start
resumes. The row is shown only while something is pinned, and pins are kept in backups.

To pin something, choose **Pin to Listen**; once pinned, the same place offers **Unpin from Listen**:

- a saved system or a scan list: its card's More menu (or a long press on the card);
- one site of a grouped system: its row in the site list (**N sites** on the card), which stays open;
- Signal search: the More button beside it;
- Explore: the card's More menu (or a long press on the card), which also holds **Edit connection**. A tap on the
  card, or Enter or Space on it from a keyboard, starts Explore; More never does.

With 6 pinned, every **Pin to Listen** is greyed out and says why ("Pinned is full (6). Unpin one first."); unpin one
here or in the Pinned sheet first. A site that leaves its group (its frequency edited, say) keeps its pin, and its
own card's More menu unpins it.

### Saved RadioReference sites

The Qt import screen ticks one or several trunked sites (**Select all** ticks every one), and two or more are saved as
one system per site, sharing one talkgroup list. Each site uses its own recorded simulcast setting unless one answer
is chosen for every site. **Add sites…** in a card's More menu, or **+ Add sites from RadioReference** in its site
chooser, adds more sites of that system to the card with its first site's receiver and settings ([Adding sites to a
saved system](../docs/radioreference-import.md#adding-sites-to-a-saved-system)). Home groups these rows behind one
button on the card, **1 site** or **N sites**, whatever receiver each site is saved on; each site's row there has
**Receiver**, to move that site to another receiver, and **Remove site…** while nothing is listening ([Changing a
site's receiver](../docs/radioreference-import.md#changing-a-sites-receiver)). **Use my location** orders sites by
distance and names the nearest eligible saved site. Distances use miles or the metric preference; location accuracy
and missing site coordinates are explained. Avoided sites and sites without coordinates are excluded from nearest
selection. **Listen to nearest site** starts while Idle; while listening, **Stop and switch to nearest** and each
site's **Stop and switch** wait for the service's Idle acknowledgement before starting the selected site's saved
configuration. Any intervening user input cancels that pending restart. This is a full session restart, with no live
automatic hop. **GPS roaming** switches between these sites by the same full restart as you move (see [GPS
roaming](../docs/radioreference-import.md#gps-roaming-android)); taps and Back never cancel one of its switches. See
[RadioReference import](../docs/radioreference-import.md#saved-sites-in-qt-and-android) for migration and editing
behavior.

After a failed run, Retry acknowledges the USB diagnostic and Play can start the
saved system again once the service is inactive. The site chooser also offers
“Dismiss failure and choose a site”; it returns to Idle only after the host confirms
that the service has finished stopping.

### Receive filters and service names

While listening, open **Signal & site → Receive filters** or **Service names**. Filters have an On/Off setting and
separate allow/block lists. Naming rows choose an identifier, its value and a service name. **All channels** edits
the configured default; **This channel**, **Use default** and **List value** edit the captured scan row for this
session. A stale row/session command is refused. Back and Escape protect unsaved changes; validation errors keep
the editor open. History and notifications use received service names while preserving the channel label.
Conventional NFM history records the tone identity and `-P` records each accepted transmission independently of
speaker output. See [receive behavior and limits](../docs/cli.md#receive-filters-and-service-names).
