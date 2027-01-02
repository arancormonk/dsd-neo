# Single-Tuner Trunk Scan

Single-tuner trunk scan lets one retunable receiver rotate across several explicit targets instead of staying on one
system. Use it when you want one DSD-neo instance to check a small set of P25 trunk, P25 conventional, DMR trunk,
DMR conventional, NXDN (trunk, NXDN96 conventional, and NXDN48 conventional), simplex digital (YSF, D-STAR, dPMR, M17
and TETRA DMO) and analog NFM and AM conventional targets, but you do not have a separate receiver for each system.

The scan coordinator parks on one target, watches for activity, and moves to the next idle target after the configured
dwell time. Trunking state and per-target channel maps are kept separate, so a channel number or learned control-channel
state from one system is not reused on another. So are P25 patches (supergroups): each target's patch list is saved
when the scan leaves it and restored when it comes back, and another target never changes it.

## Requirements

- A retuning path is required:
  - Direct RTL-family input opened by DSD-neo, such as `-i rtl:...`, `-i rtltcp:...`, or SoapySDR through the radio
    input path.
  - Or an external tuner controlled by rigctl, usually with TCP PCM input: `-i tcp -U 4532`.
- IQ replay cannot be used with trunk scan because replay timelines cannot retune to unrelated live frequencies.
- Conventional scanner mode (`-Y`) cannot be combined with trunk scan.
- Global channel maps (`-C` or `[trunking] chan_csv`) cannot be used while trunk scan is active. Put each trunk target's
  optional channel map in the target CSV `chan_csv` column instead.
- A group list (`-G` or `[trunking] group_csv`) is still global and applies to every target.
- A source ID list (`--src-csv` or `[trunking] src_csv`) is also global and allowed while scanning. It supplies
  source radio names, and any radio policy rows it holds, to every target and survives target changes; its name
  fallback uses the active group list's exact row.
  See [Source ID List CSV](csv-formats.md#source-id-list-csv---src-csv-file--trunking-src_csv).

## Target CSV

Start with a target list CSV. The header must begin with this exact prefix:

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes
```

Example:

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation,rtl_gain,options,p25_bandplan_csv
county-p25,p25-trunk,851012500,,3000,,P25 control channel,cqpsk,18,,p25_bandplan.csv
field-p25,p25-conventional,851500000,,1500,1200,one-frequency P25,c4fm,,--squelch-db -55,
city-dmr,dmr-trunk,456318750,dmr_t3_chan.csv,3000,,DMR Tier III control channel,auto,,,
plant-dmr,dmr-conventional,461112500,,1500,1200,one-frequency DMR,gfsk,auto,--no-force-key,
site-nxdn,nxdn-trunk,461037500,,3000,,NXDN Type-C control channel,auto,,,
site-nxdn48,nxdn48-trunk,461556250,nxdn_chan_map.csv,3000,,NXDN48 Type-C control channel (6.25 kHz),gfsk,,,
field-nxdn,nxdn-conventional,461550000,,1500,1200,one-frequency NXDN96,gfsk,,,
field-nxdn48,nxdn48-conventional,461556250,,1500,1200,one-frequency NXDN48 (6.25 kHz),gfsk,,,
fire-nfm,nfm-conventional,154430000,,2000,3000,analog NFM channel,,,--nfm-bandwidth-hz 12500 --squelch-db -60,
tower-am,am-conventional,118300000,,2000,3000,analog AM airband channel,,,--am-bandwidth-hz 8333 --squelch auto+6,
simplex-ysf,ysf-conventional,433100000,,1500,1200,YSF (C4FM) simplex channel,auto,,,
simplex-dstar,dstar-conventional,433200000,,1500,3000,D-STAR simplex channel,,,,
simplex-dpmr,dpmr-conventional,446106250,,1500,1200,dPMR channel with its scrambler key,,,-R 1234,
simplex-m17,m17-conventional,433300000,,1500,1200,M17 channel (session keys),,,,
simplex-dmo,tetra-dmo-conventional,433400000,,600,1200,TETRA direct mode channel (72 kHz DSP bandwidth),,,,
```

The repository includes a starter file at `examples/trunk_scan_targets.csv`. Companion paths in these examples
refer to files in `examples/`; replace the illustrative frequencies, keys and band plan with your system's values.
Omitted scoped settings inherit the outer CLI/configuration; the DMR conventional example uses
`--no-force-key` to disable inherited privacy forcing without changing other settings, and the P25 conventional
example sets its own squelch with `--squelch-db -55` while every other target keeps the configured one; the AM
target runs the [auto squelch](cli.md#auto-squelch---squelch-auto), 6 dB over the noise floor it learns there. The
simplex rows show what their types take: `auto` or no modulation, a scoped `-R` scrambler key as the only key (dPMR;
M17 uses the session's keys, YSF, D-STAR and TETRA DMO none), a D-STAR hold long enough for slow-data text, and a TETRA
DMO target that is visited only at a TETRA DSP rate, normally the 72 kHz DSP bandwidth (`-i rtl:...:72`), with a
dwell of at least 500 ms
([Simplex digital targets](#simplex-digital-targets)).

Column behavior:

| Column | Required | Meaning |
|--------|----------|---------|
| `id` | Yes | Short name, unique within the file (the same id in another list names the same target; see [Several lists](#several-lists)), shown in the terminal status row and Call Info, as the `[id]` prefix on event-history rows and `-J` log lines (a [service name](#receive-admission-and-names) takes its place on the traffic it names), as the rdio `talkgroup_tag` fallback when no service or talkgroup name exists, and in log messages. Keep it under 64 bytes, in UTF-8. |
| `type` | Yes | `p25-trunk`, `p25-conventional`, `dmr-trunk`, `dmr-conventional`, `nxdn-trunk` (NXDN96, 12.5 kHz), `nxdn48-trunk` (NXDN48, 6.25 kHz), `nxdn-conventional` (NXDN96, 12.5 kHz), `nxdn48-conventional` (NXDN48, 6.25 kHz), `nfm-conventional` (one analog NFM channel, held on carrier), `am-conventional` (one analog AM channel, held on carrier), or one of the simplex digital types `ysf-conventional`, `dstar-conventional`, `dpmr-conventional`, `m17-conventional` and `tetra-dmo-conventional`; see [Analog NFM and AM targets](#analog-nfm-and-am-targets) and [Simplex digital targets](#simplex-digital-targets). |
| `frequency_hz` | Yes | Initial park/control frequency in decimal Hz. Suffixes such as `M` are not accepted in CSV. |
| `chan_csv` | No | Channel map for a trunk target. Paths are resolved relative to the target CSV file. Leave empty for conventional DMR, P25, both conventional NXDN types, the analog types and the simplex digital types. |
| `dwell_ms` | No | Idle dwell for this target. Empty uses the CLI/config default. Valid range: `250..600000`. |
| `activity_hold_ms` | No | A conventional digital target's activity hold (DMR, P25, NXDN96 and NXDN48, and the simplex digital types), and an analog target's hold after its carrier drops. Empty uses the CLI/config default. Valid range: `250..600000`. |
| `notes` | No | Ignored by DSD-neo. Use it for local notes. |
| `modulation` | No | Demod hint for this target. Empty preserves global/default handling. `auto` uses target defaults even when a global `-m` lock is set. Both P25 types accept `auto`, `c4fm`, `cqpsk`; DMR and both NXDN rates accept `auto`, `gfsk`. A simplex digital target takes only `auto`, its class's own modulation (C4FM for YSF, M17 and dPMR, GMSK for D-STAR, pi/4-DQPSK for TETRA DMO). An analog (`nfm-conventional`, `am-conventional`) target takes none. |
| `rtl_gain` | No | RTL-family tuner gain for this target. Empty uses the configured gain, including one set live during the scan. `0` or `auto` requests device automatic gain. `1..49` requests manual dB gain. |
| `keys_hex_csv` | No | Per-target hex key file (`-K` format), resolved relative to the target CSV. Parking the target installs its set; leaving it restores the global keys. A row may fill both key columns; they load into one set. Empty uses the global keys. An analog target decrypts nothing and rejects this and the other key columns, and so does every simplex digital target ([Keys](#keys)). |
| `keys_dec_csv` | No | Per-target decimal key file (`-k` format), resolved relative to the target CSV. Empty uses the global keys. |
| `single_key_dec` | No | Embedded `-b` Motorola Basic Privacy key number (`0..255`). Explicit `0` is an active override. It may be combined with `single_key_hex`, but not either key-file column. |
| `single_key_hex` | No | Embedded `-H` key. It accepts an optional `0x`, ignores ASCII whitespace, and requires exactly 10, 32, or 64 hex digits. It may be combined with `single_key_dec`, but not either key-file column. |
| `label` | No | The name the Qt and Android app show for this target while it is parked, in the monitor's scan header and the key sheet's target line. Empty shows the `id`. Everywhere else the target keeps its `id`, so two targets that share a label stay apart in history. A cell wrapped in double quotes with every quote inside doubled (a spreadsheet's `"Tower ""A"""`) reads each doubled quote as one, control characters become spaces, the ends are trimmed, and it is cut to 63 bytes on a character boundary. The Qt/Android scan lists write the entry's name here (an unnamed one's protocol and frequency). |
| `options` | No | Per-target [scoped switches](#per-target-options); `relevant_CLI_switches` is an alias. This header and its alias match ASCII case-insensitively, and naming both rejects the file. The target `type` determines which protocol-specific switches are accepted. Omitted settings inherit the outer CLI/configuration. |
| `p25_bandplan_csv` | No | P25 band plan CSV for a `p25-trunk` target (format in [csv-formats.md](csv-formats.md)), resolved relative to the target CSV. Leave empty for conventional targets, including `p25-conventional`. Its rows are parked in the trunk target's snapshot, so an exported multi-system plan can be named on every `p25-trunk` row and each target keeps only the rows that carry its WACN/SYS (plus rows that carry none). |

P25 trunk targets that turn out to be sites of the same system (same WACN/SYS) share what one of them learned over the
air: when a parked target is missing a band-plan identifier that another target's table holds for the same
WACN/SYS, the entry is copied in at trust `prov` (unconfirmed) and yields to the site's own `IDEN_UP`. Entries whose
system is unknown or different are never copied, so the per-target isolation below still holds for everything else.
**Export learned P25 band plan...** (and `--p25-bandplan-export`) writes every target's identifiers with their
WACN/SYS into one file.

A target's `chan_csv` may carry the optional `name` column described in [csv-formats.md](csv-formats.md), and it
parses, but trunk scan discards the names. Each target's channel map is parked in a per-target snapshot that carries
the frequencies positionally and no names, so a name kept from one target would sit beside the next target's list.
Per-row key-file and direct-key columns in a `chan_csv` are discarded the same way: keys arrive per trunk-scan
target, not per channel-map row, and a kept set would install on the wrong target's hop.
Under `--trunk-scan` the channel being heard is labelled by the target `id` instead.

Target list limits and validation:

- No fixed target-count limit. Each parked target reserves a snapshot of decoder state (about 122 KB; the exact size
  depends on the build), and the list is capped by a 256 MB budget for those snapshots - about 2,100 targets. A CSV
  past the cap is rejected while parsing, with an error naming this build's per-target size and target cap.
- Blank rows are skipped.
- Every data row must contain the seven fields above.
- The header may have optional columns after `notes`, but the first seven header names must match the required prefix.
  Recognized optional columns are matched by header name; missing trailing optional data fields are treated as empty.
- Frequency values must be at least `1`. Builds with a 64-bit `long` (Linux, macOS, Android) accept values up to
  `4294967295`; Windows builds, whose `long` is 32-bit, and other 32-bit targets reject values above `LONG_MAX`
  (2147483647).
- Duplicate `id` values in one file are rejected (the same `id` in another list is the same target; see
  [Several lists](#several-lists)), and so is an `id` that is not valid UTF-8 (a Latin-1 `café`, for one): the avoid
  list's put back, in every frontend and the API, finds a target by its exact `id` bytes, which only UTF-8 text keeps.
  Save the file as UTF-8.
- Duplicate `(type, frequency_hz)` pairs in one file are rejected.
- A duplicated key header is rejected. An unloadable key path fails the whole import like a bad `-K`/`-k`; a malformed
  direct key or a row mixing direct and file sources also fails, without repeating direct key material in the error.
- `chan_csv` is only valid for `p25-trunk`, `dmr-trunk`, `nxdn-trunk` and `nxdn48-trunk` targets; `p25_bandplan_csv` is
  refused on conventional targets, including `p25-conventional` and the analog types, a duplicated `p25_bandplan_csv`
  header is rejected, and a band plan that fails to load fails the whole import. A global `--p25-bandplan`/`[trunking]
  p25_bandplan_csv` is rejected in this mode like `-C`.
- `modulation` values are target-type specific: `cqpsk`/`c4fm` are valid for both P25 types, and `gfsk` is valid for
  DMR and both NXDN target rates, not P25. A simplex digital target (`ysf-conventional`, `dstar-conventional`,
  `dpmr-conventional`, `m17-conventional`, `tetra-dmo-conventional`) rejects anything but `auto` or an empty cell. An
  analog target rejects any `modulation` value, and every key column, without echoing a key.
- The simplex digital types are conventional only: `ysf-trunk`, `dstar-trunk`, `dpmr-trunk`, `m17-trunk` and
  `tetra-dmo-trunk` are refused with `conventional only (use <family>-conventional)`. An unknown type is refused with
  the list of every accepted spelling.
- `nxdn-trunk`/`nxdn48-trunk` and `nxdn-conventional`/`nxdn48-conventional` are distinct types, so the same frequency
  may appear once as each.
- `rtl_gain` only affects RTL-family inputs opened by DSD-neo. It is ignored when scan retuning is done through rigctl
  against a non-RTL audio input.
- The parser is intentionally small. It can handle a quoted `chan_csv` that contains a comma, but it is not a full CSV
  parser and does not support escaped quotes.

## CLI Usage

For a mixed scan with an RTL-SDR (each target selects its decoder class):

```sh
dsd-neo -i rtl:0:851.0125M:22:0:48:0:2 --trunk-scan examples/trunk_scan_targets.csv -G examples/group.csv --frontend terminal
```

For an external receiver that sends PCM audio over TCP and is tuned through rigctl:

```sh
dsd-neo -ft -i tcp -U 4532 --trunk-scan ~/radio/trunk_scan_targets.csv -G ~/radio/group.csv --frontend terminal
```

Several target lists in one session: give each file its own `--trunk-scan`, and use `--trunk-scan-off` for a list
that starts switched off; the scan rotates over the targets of every list that is on (see
[Several lists](#several-lists)):

```sh
dsd-neo -i rtl:0:851.0125M:22:0:48:0:2 --trunk-scan ~/radio/security.csv --trunk-scan ~/radio/hospital.csv \
  --trunk-scan-off ~/radio/municipality.csv -G ~/radio/group.csv --frontend terminal
```

To start on one target and stay there, give its `id` with `--trunk-scan-hold`. The scan parks that target first and
holds it, as typing its frequency does, once the park lands; `y` continues the scan from it. An id no target has, a
target whose lists all start off and one whose width does not fit the input refuse the start; a park that fails leaves
the scan running unheld, named once on the status line. The option is never saved. Details:
[cli.md](cli.md#trunking--scanning).

```sh
dsd-neo -i rtl:0:851.0125M:22:0:48:0:2 --trunk-scan ~/radio/trunk_scan_targets.csv --trunk-scan-hold county-p25 \
  --frontend terminal
```

Optional timing controls:

```sh
dsd-neo -ft -i rtl:0:851.0125M:22:0:48:0:2 \
  --trunk-scan ~/radio/trunk_scan_targets.csv \
  --trunk-scan-dwell-ms 5000 \
  --trunk-scan-activity-hold-ms 2000 \
  --scan-max-visit-ms 20000 \
  --frontend terminal
```

- `--trunk-scan-dwell-ms <ms>` sets the default idle dwell for targets whose `dwell_ms` column is empty. Default:
  `3000`.
- `--trunk-scan-activity-hold-ms <ms>` sets the default hold time after allowed conventional digital activity (DMR,
  P25, NXDN96 and NXDN48 alike, and the simplex digital types). Default: `1200`.
- `--scan-max-visit-ms <ms>` caps how long one visit to a target may last: `0` disables it, any other value is
  `1000..3600000` milliseconds. Default: `0`, so nothing changes unless you ask for it. Config: `[trunking]
  scan_max_visit_ms`. There is no dedicated CSV column; a target overrides the cap from its `options` column. In a
  list of two busy systems the rotation alternates between them, spending the full limit on each.
- Per-target CSV values override these defaults.
- The terminal's `Scan Timing` row reports the *effective* dwell and hold for the target on air — the values left
  after the CSV column and the CLI/config default have been resolved — and labels the active protocol's effective
  hangtime as `hang`, including protocol overrides, never as a dwell.
  `(suspended)` beside the dwell means it is disarmed while something holds the target, not that it expired. See
  [the terminal UI guide](ui-terminal.md).
- `-t <seconds>` is voice/sync-loss hangtime, not the interval between trunk-scan targets. Zero does not
  bypass target dwell or control-channel acquisition, and `-t` never shortens a conventional target's idle dwell; to
  leave a silent conventional target sooner, see [Skipping silent channels](#skipping-silent-channels). After a
  followed trunked call releases, a fresh idle dwell starts; repeated calls can keep a busy system parked.
- DMR allows six seconds without decoded control on a confirmed channel before hunting. Each probe gets
  two seconds to acquire control after the backend completes its tune. Either window runs from the last DMR content
  that passed the colour-code check when that is later, so a target's channel carrying a call is not left
  mid-transmission; raw sync never holds it. An explicit channel map is tried in
  file order, skipping zero frequencies, avoided rows, the current probe and adjacent duplicate frequencies.
  The known control channel is revisited between alternate probes, limiting time away during a CRC fade.
  Without a map, the known control channel and learned current-site candidates are retried. With no eligible
  alternative, the receiver keeps listening without resetting demodulation. A pending backend probe holds
  the target past dwell for at most five seconds; completion or timeout starts a fresh idle dwell. Timed-out
  requests cannot accept late completion, and frames remain gated until a replacement tune succeeds.
  The decoded-acquisition wait counts toward dwell, so a short dwell may rotate away before every candidate
  can be tried. Target hold allows recovery to continue on that system.
- A DMR probe does not replace the saved control frequency until accepted control signalling confirms it.
  A validated grant received on a completed probe also establishes the return channel before following it.
  Valid TIII ALOHA/control-system short LC, Connect Plus control short LC, and mapped Capacity Plus rest status
  maintain their respective control/rest channels. Relaxed CRC heartbeats can retain an established channel,
  but cannot confirm a new probe. Heartbeats use completed tuner attribution without querying rigctl for each
  CSBK. An unresolved CC tune blocks grants and heartbeats until its matching request completes. A decoded
  move announcement can select the next control/rest channel.
  A busy Capacity Plus rest announcement is followed when no call owns the tuner, including when advertised
  calls are blocked by policy. A followed call retains the tuner through its hangtime even when a status
  announces no busy channels; its eventual return uses the announced rest channel. A followed Capacity Plus call
  shows the talkgroup the status named for its slot until a voice LC names it, so a call whose LCs never decode
  still shows its talkgroup; an LC that names another talkgroup replaces it.
  XPT free-channel hops do not start dedicated control-channel acquisition: the free channel becomes where the
  target parks, and a failed or unanswered hop is retried there, never by walking the target's map.
  DMR state-machine logs at verbosity 1 or higher identify `cc-lost`, `cc-probe`, `cc-listen`, `decoded-cc`,
  and failed tunes. `decoded-cc` is logged on acquisition even when the SM was already in its CC state.
- Standalone `-T` auto decoding (`-fa`, or no `-f`) also retains the validated P25, DMR or NXDN recovery owner through
  loss of sync. Unrelated decodes and stray syncs cannot take ownership; validated P25/DMR control or grants can, and
  so can NXDN control (a CAC that passed its CRC, or a confirmed IDAS Type-D SCCH, after which no NXDN hunt runs).
  Before any owner is named, P25 runs the startup control-channel hunt (see
  [Startup control-channel hunt](cli.md#startup-control-channel-hunt)), except in an EDACS session. Explicit decoder
  modes and trunk-scan target selection still constrain which protocol may recover.
- `--scan-voice-only`: digital conventional targets hold only from decoded voice media (headers and data no longer
  hold; an analog target keeps holding on its carrier, see [Analog NFM and AM targets](#analog-nfm-and-am-targets)).
  Decoded voice is a frame the vocoder decoded with nothing concealed: a frame that failed, or that the vocoder
  repeated, muted or replaced, plays as before but never holds, and M17 voice holds only in a build with Codec2.
  Only speech the decoder could play counts, clear or decrypted: encrypted voice without a key never holds, in any
  protocol, whatever its frames decode as; without `--scan-voice-only` such a call holds the target on its checked call
  signalling, as any call does. It
  must be heard on the target's own visit: a call from the target before, or voice decoded while the scan is still
  tuning to the target, holds nothing. The per-target `dwell_ms` is the qualify window in which voice must appear and
  `activity_hold_ms` the hold after the last voice frame, including when a terminator closes the call before the next
  scan tick; trunked targets are unchanged (control-only rotates after dwell). The scanner-wide
  `--scan-voice-qualify-ms` and `--scan-voice-hold-ms` timings apply to the `-Y` conventional scan only, not to
  trunk-scan targets; a conventional target can carry its own intervals in its `options` column (see
  [Per-target options](#per-target-options)).
- `--scan-max-visit-ms` is not conventional-only: it is the one scan-timing switch a trunked target can also carry
  in its `options` column, because a trunked system following call after call is exactly what it exists to interrupt.
  It is a ceiling on the visit, not another reason to stay, so it can end an ongoing call; that is why it is off by
  default.
- `--scan-skip-silent` (`--no-scan-skip-silent` turns it off, also over a config file value): leave a conventional
  target early when a quick signal check finds it silent, instead of waiting out its idle dwell. Trunked targets are
  never checked. It is session-wide, never a target option. See [Skipping silent channels](#skipping-silent-channels).

Each target's `type` selects its decoder class regardless of the configured global preset. Both `p25-trunk` and
`p25-conventional` enable both phases and exclude DMR and X2-TDMA; DMR and NXDN targets enable only their declared class
and rate; a simplex digital target runs its own decoder ([Simplex digital targets](#simplex-digital-targets)); an
`nfm-conventional` or `am-conventional` target runs the analog FM or AM monitor instead of a digital decoder
([Analog NFM and AM targets](#analog-nfm-and-am-targets)). Mixed lists, including both NXDN rates and analog
targets, work without `-fa`. The target's `modulation` column keeps its existing precedence: an explicit value,
including `auto`, overrides global modulation handling, `DSD_NEO_CQPSK` included, and it does so on every visit, the
first one after an `nfm-conventional` or `am-conventional` target too. An empty value preserves an explicit global
modulation lock; a P25 target without one lands on the CQPSK state `DSD_NEO_CQPSK` names when it is set, over that lock
too, whatever target came before it, as a stream opened for it would. DMR and NXDN targets, and the YSF, D-STAR, dPMR
and M17 ones, run the FSK discriminator whatever `DSD_NEO_CQPSK` or a global `-mq` lock says, and a TETRA DMO target the
CQPSK chain, also when a command made while the target is on air publishes its profile again.
Modes declared in a target's `chan_csv` do not override its type. NXDN48 targets do not require an outer `-fi`. Audio
retains the startup output layout, with mono NXDN voice duplicated into both channels when the output is stereo.
A `p25-conventional` target disables trunking and parks on its fixed frequency without a P25 trunking state-machine
context or band-plan seeding. Its hold follows conventional voice activity, not control-channel grants.

Global mode/modulation commands update the configured settings while the parked target remains constrained.
Stopping trunk scan restores those configured settings, and configuration saves record them rather than the parked
target's decoder. Target gain, trunking state, and learned P25 modulation retain their existing coordinator ownership.
The restored frontend rate and slicer levels follow the saved hunt profile, including a global AUTO preset captured
on a rate other than 4800 symbols/s. Modulation controls display the saved configuration while a target is active.

A save records the configured trunking setting (`[trunking] enabled`), not the one the parked target's type runs. A
config loaded while the scan runs cannot change its `[trunk_scan]` target lists or dwell and hold defaults, nor add a
global `[trunking] chan_csv` or `p25_bandplan_csv`: those keep the values the scan started with and take effect at the
next start. Its `[input] rtl_freq` does not move the receiver either, on any radio. A config whose `[input]` is another
than the receiver was opened with (another device, bandwidth or gain, or for an RTL-SDR or rtl_tcp another frequency
alone) opens it on the frequency the scan has it on, with a short gap; an Airspy, or a SoapySDR device with the running
`soapy_args`, takes no notice of a frequency alone. While the scan is paused the config's frequency applies, except from
a config that repeats the `[input]` an RTL-SDR or rtl_tcp was opened with, or names the SoapySDR device that runs: the
receiver stays on the channel it is on.

For unlocked RTL P25 targets, the first unproductive 4800-symbol/s dwell tries CQPSK before the hunt moves to Phase 2.
Each Phase 1 demodulator gets 1125 ms of unproductive symbol input; CQPSK starts at 1125 ms and Phase 2 at 2250 ms,
both within the default 3000 ms target dwell. Shorter custom dwells can still end before a trial; use an explicit
target modulation or allow more acquisition time in that case. With `DSD_NEO_CQPSK=0` a target with an empty
`modulation` has no CQPSK chain to try, and Phase 2 starts after 1875 ms on a `p25-trunk` target and 1125 ms on a
`p25-conventional` one. With `=1` such a target lands on CQPSK, and Phase 2 follows its first unproductive dwell if the
decoder is still on CQPSK then.
`auto` keeps the trial either way.

## Config Usage

`[trunk_scan]` can enable the same feature from a config file:

```ini
[input]
source = "rtl"
rtl_device = 0
rtl_freq = "851.0125M"
rtl_gain = 22
rtl_ppm = 0
rtl_bw_khz = 48

[mode]
decode = "tdma"

[output]
frontend = "terminal"

[trunking]
group_csv = "~/radio/group.csv"
allow_list = false
tune_enc_calls = true

[trunk_scan]
enabled = true
targets_csv = "~/radio/trunk_scan_targets.csv"
idle_dwell_ms = 3000
activity_hold_ms = 1200
```

Several lists from a config file take numbered keys, list 1 staying `targets_csv`; `lists_off` names the lists that
start switched off:

```ini
[trunk_scan]
enabled = true
targets_csv = "~/radio/security.csv"
targets_csv_2 = "~/radio/hospital.csv"
targets_csv_3 = "~/radio/municipality.csv"
lists_off = 3
```

The rules (no gaps in the numbers, every `lists_off` number a list, one list on) and how includes, profiles and empty
keys combine are in [the config guide](config-system.md); how the lists behave is under [Several lists](#several-lists).

Voice-only scan from a config file lives in `[trunking]` (`scan_voice_only`, `scan_voice_qualify_ms`,
`scan_voice_hold_ms`): conventional targets reuse `dwell_ms` as the qualify window and `activity_hold_ms` as the
hold, refreshed only from decoded voice; trunked targets are unchanged.

Silent-channel skipping lives there too, as `[trunking] scan_skip_silent = true` (see
[Skipping silent channels](#skipping-silent-channels)). A config loaded during a session without the key turns it
off, as it does voice-only scan.

The per-visit cap lives in the same section, as `[trunking] scan_max_visit_ms`, and applies to every target type:
`0` (the default) disables it, otherwise use `1000..3600000`. Config loading does not clamp the value, so a
hand-written `1..999` reaches the decoder, which treats it as disabled.

For temporary user talkgroup avoids, set `[trunking] persist_tg_lockouts = false` or use
`--tg-lockout-session`. Terminal `!`/`@` and Qt/Android **Avoid TG** then avoid targets without changing the groups
file. This global preference also applies when scan rows inherit the global groups list. Rows with their own
lists retain independent avoids across visits, even when they load the same file; rows inheriting the global
list share its avoids. Qt/Android **Skip** leaves the call without editing the list and keeps its expiring block
in the same scope across scan-target revisits; see [Skip lifetimes](cli.md#trunking--scanning). **Clear temporary
avoids and call skips — current list** in Qt/Android (terminal **Clear temporary TG avoids - current list**) clears
both in the active scope only. List reload or replacement resets that scope; decoder stop ends the session.
`--tg-lockout-persist` restores the default quick-lockout behavior and the Qt/Android **Lock out** label; it does
not affect **Skip**, and still never writes a scan row's list to the global groups file. These flags are global
CLI options, not per-row `options` tokens.

Set `tune_enc_calls = false` to enable key-aware encryption lockout. Otherwise eligible encrypted or
encryption-unknown P25 trunk voice grants are visited briefly and classified silently; only clear calls or calls with a
complete matching key for a supported algorithm continue. Missing-key calls remain silent and are released at
classification or grant timeout, while a clear companion Phase 2 slot is preserved. A target confirmed encrypted
without a usable key stays locked out for the rest of the session (no retry backoff); it re-verifies once after key
material changes, releases on clear evidence, and each scan target keeps its own lockout ledger. The menu's "Clear
Encryption Lockouts" action purges every target's ledger, not just the one currently on air.

Validate the config before using it:

```sh
dsd-neo --validate-config ~/radio/config.ini
```

Config notes:

- `targets_csv` and `targets_csv_2` … `targets_csv_8` support the same path expansion as other config paths (`~`,
  `$VAR`, and `${VAR}`); a path that does not fit once expanded is refused, never cut short.
- `targets_csv` is required when `enabled = true`.
- `[trunking] chan_csv` is rejected when trunk scan is enabled.
- `--validate-config` reports a warning when `[trunking] scan_max_visit_ms` is `1..999`: the decoder ignores such a
  value, so use `0` to disable the cap or `1000..3600000` to set one.
- Profiles can enable trunk scan. A profile may inherit `trunk_scan.targets_csv` from the base config.
- If trunk scan is inherited from a config file, one-off CLI arguments that select another input, mode, channel map,
  file/replay input, trunking mode, or conventional `-Y` scan mode disable the inherited scan for that run, and the
  exit autosave then records the scan as off, as it records the input that run used. UI-only flags and trunk-scan
  timing overrides keep it enabled.

## Runtime Behavior

At startup DSD-neo:

1. Loads the global group list, if one is configured.
2. Loads the target CSV, or every target list in order (`--trunk-scan`/`--trunk-scan-off` order, or `targets_csv`,
   `targets_csv_2` ...).
3. Imports each target's `chan_csv` into that target's isolated state.
4. Tunes the first target of a list that starts on and that the DSP rate can filter (an analog target whose width it
   cannot is passed over; see Width below).

During scanning:

- The terminal names the target on air: a `| Trunk Scan:  Target: county-p25 (3/6)` row in the Input Output section,
  and a `| Target: county-p25` line at the top of Call Info, which is the one that survives compact view.
  While idle, Call Info follows the parked target's protocol panel; an unknown NXDN RAN or IDAS area
  is shown as `--`.
- A `| Scan Timing:` row directly under the Trunk Scan row says why the receiver is staying on that target — `Acquiring
  control`, `Following call`, `Retune pending`, `Retune retry`, `Manual hold`, `Idle dwell`, and the conventional
  `Voice` / `Voice tail` / `Activity hold` / `Qualify` — with a countdown on whichever window is running and the
  target's effective dwell and hold beside it, `Carrier` while an analog target's carrier holds it, and `Tone check`,
  with no countdown, while an `nfm-conventional` target's carrier is held muted for the tone filter's check. With
  skip-silent on, `Quiet check` or `No check: <reason>` takes the place of `Idle dwell` on a conventional target
  ([What the screens and the log show](#what-the-screens-and-the-log-show)). The phrase table is in
  [the terminal UI guide](ui-terminal.md); the Qt and Android panels show the same thing.
- Idle targets rotate after their dwell time. Call following or a conventional activity hold suspends that dwell;
  once the target becomes idle again, a fresh full dwell starts. Time spent following the call or holding activity
  does not use up the next idle dwell. After a conventional activity hold the fresh dwell counts from the hold's end,
  even when the hold runs out between the scan's checks; after a `Y` hold or another stay it starts at the scan's
  next check. The tone filter's check is the exception: it holds the target while its carrier
  lasts but is not activity, so the dwell keeps running through it.
  The dwell runs from the instant the target's retune lands, or, on an RTL-SDR, SoapySDR or Airspy input, from when
  the first samples on the new frequency arrive if that is later: after a retune dsd-neo throws away what the radio
  still delivers from the old frequency, which takes over half a second on a HackRF at its lowest rates. A `-Y` row's
  `-t` hangtime counts the same way: it does not run out before those first samples, and then runs from them. A radio
  that delivers nothing counts as listening from a second after that discard should have ended, whenever its first
  samples then arrive. On a silent frequency the decoder checks it every 300
  symbols of its sync search (62.5 ms at 4800 symbols/s, 125 ms at the 2400 symbols/s of NXDN48 and dPMR), so a
  target rotates up to that much after its dwell ends, not at the end of the search's 1800-symbol pass (375 ms or
  750 ms) as before. While frames keep arriving, the dwell is checked after every frame.
- A wanted DMR call on the channel a DMR target is parked on (a Capacity Plus rest channel, a Tier III control channel
  that carries calls too, a Hytera XPT repeater) holds the target as a followed call does, from the call's first checked
  voice header to the end of its hangtime. A call the talkgroup policy or a receive filter turns down does not. An idle
  XPT site does not hold the target.
- A DMR call that is already under way when the receiver arrives on a target or a `-Y` row, or when a trunked call is
  followed, is muted and left out of call recordings until the call says whether it is encrypted. That is usually
  under a quarter of a second; it takes longer when reception is poor or the call sends a talker alias or GPS position
  in that place, and a call whose encryption details never decode stays muted. A call heard from its start loses
  nothing. Every channel change does this except the run's first landing (the first park of a trunk scan the run
  starts with), and so does the release of a call on the same channel, including a return to the control channel when
  none is known. With encrypted audio unmuted the held frames play as before. On a rigctl peer, audio still inside the
  radio software right after a retune can end that wait early. The details are under `-d` in
  [the CLI guide](cli.md).
- With `--scan-max-visit-ms` (or `[trunking] scan_max_visit_ms`) set, a visit also ends when it reaches the cap,
  whatever the target is doing: a trunked call being followed, a conventional hold, a control-channel hunt. The clock
  starts at the instant the target parks and starts again from zero on every re-park, so activity, grants and the
  state machine's own control/voice-channel retunes never extend it; a retune the coordinator is still waiting on
  never expires, and a completed one anchors at its own completion. Expiry advances only when another eligible target
  exists — one in a list that is on and not avoided for the session, not still cooling down from a failed retune, and
  not skipped at every visit for a width the DSP rate cannot filter — and otherwise re-arms, so a one-target list and an
  all-avoided list are unaffected and a target that becomes eligible later gets a full limit rather than an immediate
  hop. A `Y` hold suspends the cap, and releasing it starts a fresh full limit rather than the remainder; an `-I`
  talkgroup hold suspends it only while the followed (or parked) call matches the held talkgroup, and the limit runs from zero again
  once that call ends, so other calls on the target are still capped. Operator hold release, clearing the last
  alternate's avoid and switching on a list that holds the first alternate restart the cap at the command; other
  suspension changes restart it at the first eligible decoder tick. Time spent waiting for input between those ticks
  cannot consume the fresh interval.
  When the cap evicts a target mid-call, the carrier is released first, so revisiting it later restores an idle target
  rather than a stale call or activity hold. Buffered partial P25 Phase 2 audio is flushed before the release.
  If every alternate then fails to retune and the receiver falls back onto the same target, the call stays released
  and its end is recorded only once. If the fallback park also fails, the coordinator retries
  that target's control channel after the retune cooldown instead of waiting through its idle dwell. A pending fallback
  does not start the visit clock until parking completes. A target's `options` column can carry its
  own `--scan-max-visit-ms <ms>`, and `0` there exempts that target while the global cap is set.
- Leaving a target ends its calls, so each call's history row and per-call recording close under that target's own label
  and service names before the next target's take over. A manual step or avoid (`L`, `J`, `b`, Qt/Android
  Next/Prev/Avoid) hands the carrier back as the visit cap does, interrupting a call in progress; an idle-dwell or
  rejection rotation ends whatever call the target still held. A revisit therefore never resumes a call that was on air
  when the scanner left. While a DMR repeater carrier is on air, a command is applied at the next burst boundary rather
  than after the transmission, except display, audio, key, decryption and recording edits and front-end tweaks (RF gain,
  PPM, squelch level, volume), which wait for it to end. During an EDACS analog call every command waits for the call to
  end (usually seconds), since leaving it early would lose the call.
- The rotation can be driven from the terminal (Trunking menu, or the hotkeys): `Y` holds the scan on the parked target,
  `b` avoids the parked target for the rest of the session and moves on, `L` moves to the next eligible target now, `J`
  moves one eligible target back (the rotation then carries on forward from there), Trunking > Avoids > "Avoided
  channels..." lists the avoided targets (`#2  county-p25  851.012500 MHz  County Fire`) and Enter puts one back, and
  "Clear avoids" puts every avoided target back. The avoid and put-back messages name a target as the list does, by its
  place and its label, or its id when it has no label (`Avoiding target #2 County Fire (1 avoided)`, `Put back target
  #2 County Fire (0 avoided)`). Putting a target back does not retune, and leaves a hold, a cooldown and the dwell as
  they were (it can let the receiver leave an avoided fallback at once, see below); if it was the last alternate
  avoided, the visit cap restarts as it does for Clear. `L` and `J` skip avoided targets, targets still cooling down
  after a failed retune, and analog targets skipped at every visit for a width the DSP rate cannot filter. A hold only
  pauses the idle dwell: the parked target's trunking state machine keeps following calls, and `J` and `L` still move
  while held (the hold then applies to the new target). Avoiding the last usable target is refused — the last target in
  a list that is on, not avoided, and not skipped at every visit for its width — as are `L` and `J` on a single-target
  list (`Trunk scan has only one target`). When `L` or `J` cannot move (no other target is eligible, the switch cannot
  be set up, or every other target fails to retune and the receiver falls back), it says `Staying on target #<place>
  <label>` (the id when the target has no label). Avoids are not written back to the CSV. The Trunk Scan row shows
  `HOLD`, then `[avoided]` when every alternate failed to retune and the receiver fell back onto a target that was
  avoided, and last `Avoids: N`, the number of targets currently out of the rotation. The receiver leaves that avoided
  target as soon as another can take it, ahead of its hold, dwell and any call on it, unless it is put back first;
  putting another target back can let it leave at once. `b` on it changes nothing (`Already avoided: target #<place>
  <label>`).
- **Several lists.** With more than one target list loaded, the rotation, `L`, `J`, the visit cap and the rejection
  rules take only the targets of the lists that are on (a target several lists hold while any of them is on), and a
  list can be switched on or off while the scan runs; see [Several lists](#several-lists).
- **Pausing for a frequency you choose.** A frequency you tune by hand wins over the scan and pauses it: the terminal's
  frequency entry (`=`, or Input > `Frequency...`), Qt/Android **Go to**, or the API's `rtl_set_freq`, unless it is a
  target's frequency (next item). `y` (and the API's `scanner_toggle`) pauses it where it is without tuning, and so do
  Qt/Android **Explore from here** and the API's `tuner_release`. A pause ends the parked target's calls under its name,
  saves the target as a hop away would, and puts back the configured decoder, modulation and gain with trunking off; the
  receiver stays on your frequency (`Applied: frequency -> 154.000000 MHz; scan paused`). A tune that is refused or
  deferred changes nothing, and the scan keeps running. While paused the Trunk Scan row reads
  `| Trunk Scan: PAUSED (y resumes)` with no target or Scan Timing row, nothing rotates, and calls heard are the
  operator's (Qt/Android history files them under **Exploring**). Another frequency entry (not a target's), a spectrum
  tap or a drag only tunes; `Y`, `b`, `J` and `L` answer `Scan paused: resume it first` (putting avoided targets back,
  one from the list or all with "Clear avoids", still works: it never tunes), and `t` stays refused as during the scan
  (`Trunk scan: each target sets its own trunking`). A per-target edit made while paused waits for that target's next
  visit.
- **Typing a target's frequency** (issue #644). A frequency entry (`=`, Qt/Android **Go to**, the API's `rtl_set_freq`)
  that is exactly a target's `frequency_hz` does not pause the scan: the scan goes to that target and holds it there,
  with everything the target sets (type, options, keys, modulation, gain), as on any visit. A running scan moves to it;
  a paused one resumes at it. If the scan is already on that target it only holds it. A trunked target parks as at any
  visit, on its learned control channel first, so the receiver may end up on another frequency than the one typed. The
  status line says `Holding: #3 County Fire` (`, trunked: following its control channel 851.012500 MHz` for a trunked
  target), or `Going to #3 County Fire: waiting for the tune` until the park lands, and names the target if the park
  fails. With several targets on the frequency (one per type, or a copy under another id in another list), the one on
  air wins, else the first by list number, then file order; the message adds `(1 of 2)`, and `L` and `J` reach the
  others. The Trunk Scan row reads `HOLD (y continues)`: `y` (the API's `scanner_toggle` or `scan_resume`) lets the hold
  go and the scan carries on from that target; `Y` and Qt/Android **Hold** let it go too. `L`, `J` and `b` keep the hold
  on the target they move to, and any pause ends it. A target that is avoided, in no list that is on, or whose width the
  input cannot take is not gone to: the entry pauses the scan as above, and its message ends with the reason
  (`; #3 County Fire is avoided`). Only a typed frequency does this: a spectrum tap, a drag and **Explore from here**
  keep the configured settings. To hear a target's frequency with the configured settings, pause the scan in place while
  it is on that target with `y` (a first `y` lets a typed frequency's hold go, a second pauses). After the radio stream
  restarts (a reconnect, a config that reopens the input), the scan is not sure of the target on air until its next
  park, so typing that target's frequency parks it again, which ends a call in progress.
- **Resuming.** `y`, Qt/Android **Resume scan** or the API's `scan_resume` resumes on the target the scan left, with a
  fresh dwell and visit cap; the hold, avoids, learned state and live per-target edits are as they were, except a hold
  that typing a target's frequency set, which the pause ended. A resume whose retune is refused, or whose target cannot
  be set up again, leaves the scan paused and says why, naming the frequency it tried (a trunked target's learned
  control channel); one the radio could not take yet says `Scan stays paused: tune to ... MHz deferred; retry`. A trunk
  scan cannot be stopped while the decoder runs, so a paused one, with everything it learned and every session edit,
  lasts until the decoder stops. A save made while it is paused still writes `[trunk_scan] enabled = true` and the
  configured `[trunking] enabled`, so the next start runs the scan from its first target.
- A non-empty target `modulation` value overrides global CLI/config modulation locks and `DSD_NEO_CQPSK` for that
  target only, including when the front end comes back from an analog target to it. DMR and NXDN targets always run the
  FSK discriminator, `DSD_NEO_CQPSK=1` or not.
- A keyed target installs its key set on park and restores the global keys when the scan leaves it. Runtime
  key imports and clears edit the globals underneath the parked target, so they survive the next hop; the
  encrypted-lockout ledger is per target, so switches never invalidate it.
- A target `rtl_gain` value is applied at the retune boundary. Manual per-target gain temporarily suspends supervisory
  tuner autogain; `auto` and global-auto targets restore the configured autogain setting.
- The configured gain is the one targets with an empty `rtl_gain` run. A gain set live (the Gain... menu row, the Qt
  radio panel, or a loaded config whose `[input]` reopens the radio) changes it: every later switch and stream restart
  run it, the end of the scan keeps it, and a save writes it. The Tuner autogain toggle likewise sets the autogain
  every later retune and stream restart of the scan applies under AGC; it is not saved, and it lasts only while the
  scan runs. While the parked target has its own `rtl_gain`, that gain stays in
  force: the edit takes effect when an inheriting target is on air, the toast says `Default RTL gain -> 20; this channel
  overrides it (10)`, and the menu row reads `Gain... [20] (target: 10)`.
- **Live per-channel edits.** The parked target's own squelch, channel width (`nfm-conventional` and `am-conventional`
  targets), tone policy (`nfm-conventional`) and tuner gain (on an RTL-SDR, rtl_tcp or SoapySDR input; not an Airspy,
  whose gain the scan does not set per target) can be changed for the rest of the session, over what its `options`
  column and `rtl_gain` set. In the terminal the Squelch, NFM/AM bandwidth (NFM/AM passband on audio input with a rigctl
  peer), Gain and Tone filter rows then open a chooser first: `All channels (default)...` edits the configured default
  as above; `This channel (county-p25)...` prompts on what the target runs now; `This channel: use the default` (offered
  when the target's list sets the field) makes it follow the configured default; `This channel: back to the list value`
  (offered when it runs an edit) drops the edit. The Qt and Android Radio and Tone filter sheets offer the same as `All
  channels | This channel`, and so do, on audio input, the monitor's Squelch sheet and, with a rigctl peer, its Passband
  sheet; in `This channel` a control the target takes no edit of (and an Airspy's device panel) is held rather than left
  to change the default. The edit goes to the target named when the editor opened: on air it applies at once (a squelch
  reaches the demodulator; a width reaches the front end or, on audio input, the rigctl peer that demodulates it, which
  is asked for the target's own passband, or once it follows the default for the configured width of its kind (an unset
  NFM width: `-B`, or the peer's own passband without it); a gain applies through a stream restart), and the toast says
  `This channel (county-p25): squelch -55 dB for this session`; an analog target's squelch edit can also be the auto
  squelch (`auto+N` at the terminal prompt, `Auto` on the Radio sheet). If the scan has moved on meanwhile, the edit
  waits for that target's next visit (`... from its next visit`), and one from a scan that has since ended is refused
  (`Refused: the scan changed; nothing applied`). A width or gain edit made while the target's retune is still landing
  answers `Busy: the scan is retuning; try again`. A width the running DSP rate cannot filter is refused, as is a field
  the target's type does not take. A width the front end or the peer then refuses, and a gain whose restart fails, put
  that setting back alone (an edit of another setting made since stays), the configured defaults untouched; a failed
  restart starts the input again without an I/Q capture, which would write over its recording. Every later visit keeps
  the edit, a pause keeps it too, it ends with the scan, and nothing is written to the target file or saved by
  Config->Save.
- P25, DMR, and NXDN trunk targets stay parked while their trunking state machine is following an active call
  (NXDN stays parked while following an active grant and returns to its control channel at hangtime/release).
  The protocol's hangtime and release rules decide when call following ends; audio silence alone does not start
  the idle dwell. Once call following ends and no control-channel retune is pending, a fresh `dwell_ms` interval
  starts. The Scan Timing row can show a nonzero `hang` budget during `Following call`; idle targets show dwell.
- `nxdn-trunk` and `nxdn48-trunk` targets follow the site-broadcast outbound control channel: when a DFA site's own
  CCH_INFO names its control channel current or new on a frequency that differs from the target's `frequency_hz`,
  DSD-neo adopts it (logging `NOTICE: NXDN trunking: site control channel is X MHz; following it`) and re-parks that
  target there from then on. The site is the one whose site information the target heard on its control channel, and
  its SITE_INFO must have been heard first, since it carries the base and step the channel is counted from. A CCH_INFO
  naming another site, or a candidate channel added or removed, never moves it. A per-target `chan_csv` containing LCN
  rows pins the control channel instead, so an operator list always wins.
- Conventional DMR and conventional NXDN targets (both `nxdn-conventional` and `nxdn48-conventional`) stay parked
  only after allowed activity is decoded: a DMR voice header or data header, or an NXDN VCALL, DCALL or SDCALL header.
  NXDN48 and NXDN96 share a sync word and every decoded element, so one NXDN reporting path serves both. The allow/block list, private-call tuning,
  data-call tuning, and encrypted-call tuning controls all apply to that decision, so data headers refresh the hold
  only when data-call tuning is enabled (the parked row's `-e` overrides the CLI/config value); it is off by default.
- A `p25-conventional` target stays parked after a decoded P25 voice call start (Phase 1 HDU/LDU or Phase 2 PTT)
  passes the allow/block list, group/private-call tuning and encrypted-call policy. Clear calls and calls decryptable
  with a complete matching key can refresh `activity_hold_ms` even with `--enc-lockout`. P25 data (PDU) traffic
  does not refresh the hold, so `-e` has no effect on this row.
  Phase 2 PTT holds are evaluated after crypto classification; Phase 1 late joins honor the LCW encryption bit
  before HDU/LDU2 metadata arrives.
- A conventional target holds only on what was received on its own visit: a call report decoded while the scan was
  still tuning to the target, or from a frame that began on the target before it (two targets can share a
  frequency), holds nothing. A sync loss keeps the hold a visit already earned.
- With `--scan-voice-only`, all digital conventional types, including P25, hold only from decoded voice media, not
  headers or voice-start reports alone (an analog target holds on carrier; see
  [Analog NFM and AM targets](#analog-nfm-and-am-targets)). The hold refreshes from decoded voice media (stamped
  with a retained media time, so LC-less and just-ended voice hold; only frames the vocoder decoded with nothing
  concealed, heard on the target's own visit), `dwell_ms` is the qualify window and
  `activity_hold_ms` the hold. The terminal status line marks the parked conventional target `Voice: QUALIFY`,
  `VOICE` while a media-bearing call is active, or `TAIL` after it ends while the hold runs. Trunked
  targets are unchanged: control-only traffic rotates after dwell, and they carry no `Voice:` marker.
  After the conventional hold expires, a fresh dwell/qualification window starts, so the two waits add together.
  For example, with an effective `activity_hold_ms=1000` and `dwell_ms=500`, rotation occurs roughly 1.5 seconds
  after the last decoded voice frame if no new voice arrives, no manual hold applies, and the visit cap does not
  end the visit first. Without voice-only mode, the same hold-then-dwell sequence follows the last allowed
  decoded activity, which can include the headers described above.
- An `nxdn-trunk` or `nxdn48-trunk` target with a `chan_csv` reports channels it was granted but could not map, once per channel while
  it is parked (`NOTICE: NXDN trunking: grant: CH 12 has no frequency mapping in chan_csv (site.csv)`), and a summary
  for each such target at exit. Every target keeps its own list, so one target's gaps are never attributed to another.
- `nxdn48-conventional` and `nxdn48-trunk` targets park at 2400 sym/s with the 6.25 kHz channel filter; every other
  GFSK-family target parks at 4800 sym/s with the 12.5 kHz filter. Each target's decoder class keeps the hunt on its allowed
  symbol profile throughout dead air, including with empty or `auto` modulation. The parked target's type selects the
  symbol rate and channel filter even under a global `-m` modulation lock; the lock still governs symbol slicing, so
  DMR and NXDN rows under `-mc` or `-mq` need `modulation = gfsk` (or `auto`) to decode.
- An `nfm-conventional` or `am-conventional` target holds on its carrier; see
  [Analog NFM and AM targets](#analog-nfm-and-am-targets).
- NXDN Type-D (distributed trunking, Icom IDAS Type-D; 6.25 kHz only) has no dedicated control channel: an idle
  home repeater sends an Idle Repeater Message on its SCCH and a busy one carries `Go to Repeater` messages.
  To follow one, park an `nxdn48-trunk` target on the home repeater's outbound frequency with a `chan_csv` that
  maps repeater numbers 1-30 to outbound frequencies, plus a row `31` carrying the home repeater's frequency:
  the home repeater's own row must equal the target's `frequency_hz`, and row `31` is what DSD-neo tunes on a
  call's termination message and then treats as the control channel (without it the return waits for the DISC
  message or hangtime, and a `CH 31 has no frequency mapping` notice is logged once). Calls are followed from
  the SCCH Busy Repeater message; while the site is idle nothing but `dwell_ms` keeps the target parked, so
  give it a dwell of several seconds. While a call is heard, a busy or target message relabels it only when its
  `Go to Repeater` maps to the frequency the receiver is on (the followed repeater, the tuner, or a rigctl peer's
  reported frequency); one for another repeater is another call, which takes the receiver only for the held
  talkgroup or a preempting talkgroup of higher priority, so the `chan_csv` rows are what tell the two apart.
  This path is inherited from DSD-FME, which tested it on a two-channel Type-D system; DSD-neo has not
  verified it against a live Type-D site. An `--iq-capture` of a home repeater spanning an idle period and one
  call (see `docs/testing.md`) is what would confirm it.
- When a retune fails, DSD-neo logs a warning, briefly cools that target down, and tries another eligible target.
  A switch to a target whose keys, group list or decoder mode cannot be set up cools that target down the same way,
  whichever path asked for it (a rotation, `L`, `J`, a departure or a resume), so the next attempt passes it over for a
  while instead of trying it again at once. While held, or when no other target is eligible (every other one avoided,
  cooling down, or skipped for its width), a failed retune stays and retries the same target after the cooldown.
  A still-pending accepted tune can temporarily show its requested frequency, including during recovery from a
  later backend failure. Frame dispatch remains gated until recovery completes.

Expected log messages include:

```text
Trunk scan target 'county-p25' at 851012500 Hz
Trunk scan enabled with 6 targets
Trunk scan target 'city-dmr' retune failed; cooling down briefly
NOTICE: Trunk scan paused at target 'county-p25'
NOTICE: Trunk scan resumed at target 'county-p25'
```

## Several lists

One session can scan the targets of up to 8 target lists, each its own CSV file, and switch each list on or off while
the scan runs, as a scanner's favorites lists are switched (issue #697). A list that is off is passed over; nothing is
written to its file.

### Loading the lists

- On the command line, give each file its own `--trunk-scan`, and `--trunk-scan-off` for a list that starts switched
  off; both also take the `--trunk-scan=FILE` form ([CLI Usage](#cli-usage)). In a config file, list 1 is
  `targets_csv`, lists 2 to 8 are `targets_csv_2` … `targets_csv_8`, and `lists_off` names the lists that start off
  ([Config Usage](#config-usage)).
- Lists are numbered in that order, across both options on the command line (in the CLI example `municipality` is list
  3). A list's name is its file name without folder and extension (`hospital` for `~/radio/hospital.csv`), cut to 31
  bytes. The number is what `lists_off` and the API take; the name is what the screens, the messages and the log show.
- At most 8 lists. A ninth, the same path given twice on the command line, a path of 1024 bytes or more and a start
  with every list off are refused. Lists given on the command line replace a config file's lists as a whole.
- A target id names one target, however many lists hold it. A row whose id an earlier list already loaded is that same
  target, now in both lists, as long as every setting of the two rows is the same: type, frequency, label, modulation,
  dwell, hold, gain, the channel map, band plan and key files, the direct keys and every switch in `options`. A file is
  compared as the file it opens, so `keys.csv` and `./keys.csv` next to one list are one file, and so are a link to it
  and, on Windows, `KEYS.csv` or its short name; `keys.csv` next to two lists in different folders are two. Column
  order, `notes`, the order of the switches in `options` and the order of the entries in a list such as `--dcc-allow` or
  `--tone-allow`, or of the service names, do not matter, nor does a DCS code written as the other spelling of its
  signal (`D023I` for `D047N`). Any difference refuses the start, naming both files and rows and the first setting that
  differs, as its column name or its switches (`-G`, `--squelch/--squelch-db`):

  ```text
  Trunk scan: hospital.csv row 4: target id 'gate-b' is also security.csv row 2, with another frequency_hz; a target in two lists must have the same settings in both
  ```

  Direct keys that differ read `but the key columns differ` instead, without the keys. Within one file the rules stay:
  no id and no channel (type and frequency) twice. The same channel in two lists under different ids is two targets
  (see [Same channel in two lists](#same-channel-in-two-lists)). Every load error starts with the file it is about.
- One file loaded as two lists another way than the same path twice on the command line (a config's `targets_csv` and
  `targets_csv_2` naming it, or `hospital.csv` and `./hospital.csv`) is not refused: the two lists share every target,
  so nothing is scanned twice, and switching either one off leaves the rotation as it was while the other is on.
- Each list counts the targets its file holds, shared ones included, since that is what you see in the file. Every
  total counts a target once, however many lists hold it, so the lists' counts can add up to more than the total. The
  start log names what each list shares with the lists before it:

  ```text
  NOTICE: Trunk scan enabled with 18 targets in 2 lists
  NOTICE: Trunk scan list 1 (conv): 12 targets, on
  NOTICE: Trunk scan list 2 (low): 9 targets (3 also in list 1), on
  ```
- The lists are the files loaded at start: none can be added or removed while the scan runs, and a config loaded
  meanwhile changes them only at the next start. To keep a list ready, load it switched off and switch it on when you
  need it.
- Memory: every target of every list, on or off, keeps its own snapshot of decoder state (about 122 KB), and the lists
  together share the one budget under [Target CSV](#target-csv) (about 2,100 targets), where a target several lists
  hold counts once.
- Lists are a trunk-scan feature. A `-Y` conventional scan has none: it takes one channel map, and a second `-C` is
  refused.

### Switching lists

- Terminal: `#`, or Trunking > **Scan lists... [2 of 3 on]**, opens the lists; Enter switches the highlighted list the
  other way, and **All lists on** switches every list on (see [the terminal UI guide](ui-terminal.md#scan-lists)).
- Qt and Android: Session options > **Scan lists**, offered while the session scans two or more lists, has a switch per
  list (see [Qt and Android](#qt-and-android-several-lists) below).
- The control API: `scan_list_set`, with the lists in `status.scan` (see [the API guide](api.md#scan-lists)).

A switch lasts for the session only: nothing is written to a list file, Config->Save or the exit autosave, and a
restart starts each list in its configured state. The rotation runs over the targets of the lists that are on, in list
order and then row order; a target several lists hold is visited once a rotation, at its place in the first list that
holds it, even while that list is off and another list holding it is on. A list that is off is passed over by the
rotation, `L`, `J`, the visit cap and the rejection rules alike, but for the targets it shares with a list that is on,
and keeps everything its targets learned, their avoids and session edits, for when it is on again. A target several
lists hold has one avoid, one set of session edits and keys and one learned state: avoiding it avoids it in every list
that holds it.

Switching off the last list that is on and holds the target on air leaves that target at once, as `L` does: the call in
progress ends under that target's name, its carrier is handed back, and a `Y` hold carries over to the target the scan
lands on. When no other target can take the receiver yet (they are cooling down from a failed retune, or from a switch
that could not be set up), the scan stays, marked as outside the lists that are on, and leaves as soon as one can, ahead
of its hold, dwell and activity, even while a DMR carrier stays keyed. Switching one of its lists back on, or every list
on, before then keeps it. Switching off a list that holds the target on air while another list holding it stays on
does not leave it: the call goes on, and the screens name that other list. Putting a target back never switches any of
its lists on.

A DMR repeater carrier is held by the decoder for the whole call. Switching off the target's last list that is on ends
the call at the next burst boundary (also when it comes last of several switches made under one carrier, such as
switching off both of the target's lists one after the other), and so does any switch, put back or Clear avoids while
the target on air is waiting to leave (every list holding it is off, or it is the avoided fallback described under
[Runtime Behavior](#runtime-behavior)), since it lets that target go or keeps it. Any other switch (another list, one of
the target's lists while another of them stays on, or every list on) only changes which targets the rotation takes, so
it waits for the carrier to end and the call goes on undisturbed; its answer comes then. One case is a decided limit:
switching off the target's last list that is on when no other list has a target left to scan is refused, yet it still
interrupts the carrier for a moment, since telling it apart in advance would mean walking the targets on every frame.

Refused switches:

- A switch that would leave nothing to scan: every other list off, or holding only avoided targets or targets skipped at
  every visit for their width (`Nothing else to scan: switch on another list first`). Every list can be switched on at
  once, never off.
- Any switch while the scan is paused (`Scan paused: resume it first`). A `Y` hold refuses nothing: the hold carries
  over as above.
- A switch for an earlier scan session, or for a list the session does not have, changes nothing
  (`Refused: the scan changed; nothing applied`).

A pause keeps a departure the target on air owes. A resume from a target whose lists were all switched off resumes on
the next target the rotation would take; if none can take the receiver yet, it resumes where it paused and leaves as
soon as one can, and if every one it tries fails the scan stays paused and the status line names the frequency it tried
last.

### What the screens show

- The "n of m" position counts the targets of the lists that are on, avoided ones included, and a target several of
  them hold once; a target outside them (every list holding it is off) reads `-` for n. The `#<place>` that names a
  target in the avoided-channels list and in the avoid, put-back and stay messages counts the targets of every loaded
  list, on or off, each once, so it can differ from n.
- The list named for the target on air is the lowest-numbered list holding it that is on, or, while every list holding
  it is off, the lowest-numbered list holding it.
- Terminal: the Trunk Scan row names the list after the target (`Target: gate-b List: security`) and shows
  `[list off]` in the room `[avoided]` takes, `[avoided]` winning when both apply; a paused scan reads `Lists: 2/3 on`
  (see [the terminal UI guide](ui-terminal.md#channel-labels)). The Scan lists rows count the targets each file holds
  and mark `on air` beside every list holding the target on air; the title's total counts each target once.
- Qt and Android: the Monitor header reads `SCANNING · 3/14 · <target> · <list>` (`-/14` while every list holding the
  target is off, `HOLD` after the position while held), and the title names the list started from and how many others
  run with it (`Security + 2 lists`).
- The API: `status.scan` carries `ordinal`, `count`, `list` and `lists`.
- Every switch shows a message (`Scan list 2 (hospital) off: 2 of 3 lists on, 14 targets`,
  `All scan lists on: 40 targets`), its total counting each target once, and the log names each list at start and each
  switch:

```text
NOTICE: Trunk scan enabled with 16 targets in 3 lists
NOTICE: Trunk scan list 1 (security): 12 targets, on
NOTICE: Trunk scan list 2 (hospital): 2 targets, on
NOTICE: Trunk scan list 3 (municipality): 2 targets, off
NOTICE: Trunk scan list 2 (hospital) off; 1 of 3 lists on, 12 targets
```

### Same channel in two lists

A channel in two lists under the same `id` is one target that both lists hold (its rows must have the same settings,
see [Loading the lists](#loading-the-lists)): the rotation visits it once, and it has one avoid, one set of options and
keys and one learned state. Give the rows different ids to scan the channel as two targets.

A channel in two lists under different ids is two targets: the rotation visits each copy in its turn, each with its
own options, keys, tone list and learned state, and history names each by its own id. When a tone filter rejects a
transmission on one copy, though, the rejection never moves to another target of the same type on the same frequency,
whatever tone list it runs; it moves to a target elsewhere, or the target stays as when it has nowhere to go (see "Tone
filter" under [Analog NFM and AM targets](#analog-nfm-and-am-targets)). This is a decided limit. A digital receive
filter (colour code, RAN, NAC) is different: a copy with another filter can accept what this one rejected, so such a
rejection can move to the copy.

### Qt and Android several lists

A ready scan list's More menu (on Listen) offers **Scan with other lists…** while another ready list exists. Its sheet
has a switch for each other ready list, all off, in Home order; switch on the lists to scan along with this one and tap
**Start N lists**. The lists run as one session on this list's receiver and settings, so a list joins only when every
setting the session shares matches: the radio source, gain, PPM correction, bandwidth, bias tee, Airspy settings,
voice-only setting, skip-silent setting, default dwell and hold, fallback talkgroup file and source aliases, each
compared after defaults and path resolution. A setting the radio does not use is not compared: gain, PPM correction
and bias tee only on a USB or rtl_tcp radio, the bandwidth only on those and an Airspy. While Settings → **Receiver**
names an app receiver, the lists are compared on that receiver, so lists saved on different tuners join; the settings
each list keeps (gain on an RTL-SDR or rtl_tcp receiver, bandwidth) still have to match. A list that differs is shown
greyed out with the first difference (`Different gain`, `Different skip-silent setting`), and a session runs at most 8
lists. All the lists are checked before anything starts
(each list's own checks, the target ids two lists share, the target budget); a refusal names the list (`“Louder” can't
scan with “Security”: different gain.`), or, for a target id two lists hold with different settings, gives the
decoder's message after `Scan lists rejected: `. Every list starts switched on: the app cannot start a list switched
off, a decided limit; switch it off in the session instead.

Imported target CSVs share targets by id as files on the command line do (see [Loading the lists](#loading-the-lists)),
and so do two lists over one imported file, whatever files its rows name. Two imports of the same file are another
matter, a decided limit: each import keeps its own copies of the channel maps, band plans, key files and group files
it names, so a row naming one of them is a different file in each and refuses the start, naming that column; rows that
name none share. Lists built in the app's editor never share a target, since each entry's id is its own (see
[Qt and Android scan lists](#qt-and-android-scan-lists)).

While the session runs, Session options > **Scan lists** has a switch per list with the targets its file holds and
**On air** beside every list holding the target on air, and its summary counts each target once
(`3 of 3 on · 14 targets`). A switch waits for the decoder's answer (`Switching off…`); a refusal turns it back and
says why under the list, in the app's words (`Nothing else to scan. Switch on another list first.`). While the scan is
paused the switches cannot be used and the sheet says `Resume the scan to change lists.`

A session of several lists records into one place: its calls, whichever list's target they were heard on, are filed
under the call recordings of the list it was started from (in **Call recordings** and its folder), not under each
list's own.

The session remembers its lists: Retry, a USB permission prompt, a recreated screen and auto-start bring back the same
lists in the same order. A list removed meanwhile is left out of the next start and the rest still start; a list removed
while its session runs keeps its number until the session ends. A restore forgets the remembered lists. Each list's CSV
is named after the list (see [Qt and Android scan lists](#qt-and-android-scan-lists)), so the decoder, its messages and
its log name the lists as the app does.

## Troubleshooting

`--trunk-scan requires a target CSV path`

Set `--trunk-scan <path>` on the CLI, or set both `enabled = true` and `targets_csv = "..."`
in `[trunk_scan]`.

`trunk scan target CSV header must start with ...`

The first line must begin with `id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes`. Optional column
names after it are matched case-insensitively.

`row N has invalid frequency_hz`

Use decimal Hz only, for example `851012500`. Frequency suffixes such as `851.0125M` are valid in CLI/config tuning
fields, but not in the target CSV.

`row N has invalid modulation`

Use `auto`, `c4fm`, or `cqpsk` for P25 targets. Use `auto` or `gfsk` for DMR and both NXDN rates. Leave the field empty
to keep global/default modulation handling.

`row N has invalid rtl_gain`

Leave the field empty to inherit the global/default gain. Use `0` or `auto` for device automatic gain, or an integer
from `1` to `49` for manual RTL-family gain in dB.

`row N keys_hex_csv path is too long or invalid` (and `_dec_`)

The key path is resolved relative to the target CSV. Use a resolved path of at most 1023 bytes (excluding the
terminating NUL) and, for a relative reference, keep the key file next to (or below) the target CSV.

`failed to import keys for trunk scan target '<id>' from '<file>'`

The key file could not be opened or parsed. Key files use the `-K` (hex) and `-k` (decimal) formats described
in [csv-formats.md](csv-formats.md); check the header row and the delimiter.

`row N has invalid single_key_dec value` (or `single_key_hex`)

Use unsigned decimal `0..255` for `single_key_dec`, or 10, 32, or 64 hex digits for `single_key_hex`. Direct key
values are intentionally omitted from error messages.

`row N combines direct keys with keys_hex_csv/keys_dec_csv`

Remove either the `single_key_dec`/`single_key_hex` values or the key-file paths from that row. Direct and file key
sources cannot be mixed for one target.

`--trunk-scan cannot be combined with global -C/channel-map config`

Move channel maps into the target CSV `chan_csv` column. Conventional DMR, P25 and NXDN rows (both NXDN
rates) must leave `chan_csv` empty.

`--trunk-scan requires an open RTL input or rigctl tuning`

Use an RTL-family radio input, or add rigctl control for an external receiver. File, PulseAudio, UDP, TCP, and stdin
inputs cannot scan by themselves because DSD-neo has no tuner to retune.

`--trunk-scan cannot use IQ replay input because replay cannot retune`

Run trunk scan against live input. IQ replay remains useful for testing one captured control/voice path, but not for
rotating across unrelated scan targets.

`--trunk-scan cannot use an I/Q stream input: it decodes only the channel the sending program streams`

An I/Q stream (`-i iqtcp:` or `-i iqudp:`) carries the one channel another program picks, and DSD-neo cannot retune it.
Run trunk scan on a radio DSD-neo tunes. The command line refuses `--trunk-scan` beside a stream before this check.

`--trunk-scan cannot use an IF audio input: it decodes only the channel the receiver is tuned to`

An IF audio input (`-i ifaudio`, a receiver's IF on a sound card) carries the one channel the receiver is tuned to, which
DSD-neo cannot tune. The command line refuses `--trunk-scan` beside it before this check, and silent channel skip says
`... channels on an IF audio input; it needs a radio input DSD-neo tunes.`

## Analog NFM and AM targets

An `nfm-conventional` target parks on one analog narrowband FM channel and plays it through the analog FM monitor (the
`-fA` receive path); an `am-conventional` target parks on one AM channel, such as an airband frequency, and plays it
through the AM monitor (the `-fM` receive path, its envelope detector). Either runs whatever the decode mode the session
started with. Lists may mix these targets with each other and with digital ones: each retune switches the receiver
between the FM monitor, the AM monitor and the digital decoder, and the channel width, without reopening the device, and
opens the audio output the target plays through. Leaving the target and shutdown restore the configured decoder and
widths; when no other target can be retuned, the receiver stays on this target with its analog monitor and width, and
no symbol profile is applied over the monitor. Everything below applies to both types, each with its own width option.

- **Activity is carrier.** The target holds while its squelch is open over the monitor audio (above the input's level
  floor, through a 200 ms hangover, at any input rate), whether or not audio is played, so `-o null` or a muted
  frontend still hold it. A retune that has not landed, or one that failed, holds nothing.
  Each coordinator tick with the carrier open restarts `activity_hold_ms` (under a tone filter, only while it passes
  the traffic; see below); once the carrier drops, the hold runs out and `dwell_ms` of silence rotates to the next
  target. The Scan Timing row reads `Carrier` while the carrier is
  open and `Activity hold` for the tail. No decoded frame, header or voice verdict is involved, and digital activity
  reports never claim an analog target.
- **Squelch matters.** Set a threshold with the target's `--squelch-db`, `[input] rtl_sql` or the `sql` field of
  `-i rtl:`, or let the [auto squelch](cli.md#auto-squelch---squelch-auto) (`--squelch auto[+N]`, the target's own or
  the configured one) open a margin over the noise floor it learns on each target, or the
  [noise squelch](cli.md#noise-squelch---squelch-noise) (`--squelch noise[+N]`) open an FM target at N dB of
  quieting; both need no threshold per receiver and close on noise. With the squelch off, or at -100 dB or below, noise holds the target until the
  per-visit cap or a manual step or avoid moves on, and scan start warns about it once; so it does for the auto
  squelch on audio input, where it is off (the noise squelch runs there on `nfm-conventional` targets, from a reference
  it learns; see [noise squelch on audio input](cli.md#noise-squelch-on-audio-input)). A target whose carrier never stops (a birdie, a continuous broadcast) gives
  the auto squelch no noise to learn from and holds as an open squelch would; lock it out or cap its visit.
- **Width.** `--nfm-bandwidth-hz <Hz>` in the `options` column sets an `nfm-conventional` target's NFM channel width
  (whole Hz, `8000..25000`), and `--am-bandwidth-hz <Hz>` an `am-conventional` target's AM channel width (whole Hz,
  `5000..20000`, for example `8333` for 8.33 kHz airband spacing); without one the configured width of the target's kind
  (NFM 16 kHz, AM 6 kHz by default; on audio input with a rigctl peer an unset NFM width asks for `-B`, see rigctl
  below) applies. The AM default always runs its channel filter, so it is held to the DSP rate like an explicit width. A
  width the running DSP rate cannot filter, the target's own or the configured one it runs, is named with the fix at
  scan start, in the log and on the status line (and again if that rate changes, or, for a target without its own width,
  if the configured width does), and the rotation then passes that target over at every visit, without retuning it or
  a further warning, until the rate or width fits again; the scan start does not park on it either. The same applies
  to a target's own width while `DSD_NEO_CHANNEL_LPF=0` turns off the channel filter it needs. The Qt/Android preview
  of an imported target file checks the width's range only. The scan-list editor's own validation (Save, Play) holds a
  list's analog targets to the rate the list's bandwidth sets (an Airspy list's too, since an Airspy runs at its DSP
  bandwidth), an `am` entry's 6 kHz default included, and names those it would skip in a warning. While the target is
  parked, a DSP bandwidth that cannot filter its width is refused, from the DSP bandwidth
  control, Input > Switch source and a loaded config alike. While the list has a target without a width of its own, the
  configured width of its kind is in use on any session, as under `-fA` or `-fM`: a width edit, a loaded config or a DSP
  bandwidth that would leave it unfiltered is refused, whichever target is parked. A configured-width edit made while
  the target's retune is still in flight is applied once the retune lands.
- **rigctl.** With rigctl tuning an audio input, the peer demodulates. Each retune asks it for the target's demodulator
  and passband before the frequency: an `am-conventional` target sends `M AM <width>` with the AM width it runs (its
  own, else the configured one), and an `nfm-conventional` target sends `M NFM <width>` (`M FM <width>` to a peer that
  refuses the `NFM` token) with its own width, else with the configured NFM width when one is set (issue #621). A peer
  that refuses either fails that retune, as for any target it cannot tune. SDR++ and GQRX take a passband of `0` as
  "leave it unchanged", and SDR++ keeps each passband it is sent, so before a target first changes the peer's AM or FM
  passband DSD-neo asks the peer what it runs (`m`). Every other target asks for `-B` (a digital target, or an
  `nfm-conventional` one without either width, where `-B` stands in for the unset NFM width): on audio input that too
  is a passband DSD-neo sets on the peer, the one the target is heard through, so the peer's own is read first and
  kept for the later return (issue #621). Without `-B`, where an earlier target changed the peer, such a target asks
  for FM at the passband it read, which returns the peer to FM at its own passband; that request is best-effort,
  except that a peer still on an AM target's AM that refuses it fails the retune, since the target would be heard
  through AM, as does one that may be on
  AM because the reply to a request for AM was lost. A retune that fails after the peer took the new target's
  demodulator or passband (its frequency refused, say) asks the peer for what it ran before, or for the passband it read
  where DSD-neo had set none, so the target still parked is not heard through the other demodulator or the new target's
  passband. When the scan stops (shutdown, or trunk scan turned off) the AM passband an AM target changed is put back,
  then the peer is asked once more for what the session runs (on an `-fA` session its configured NFM width, else `-B`, a
  passband DSD-neo sets, so the reading of the peer's own passband stays for the session's later return to it), so it is
  left on neither an AM target's demodulator nor a target's passband. A peer that cannot answer `m` is sent passband `0`
  instead, best-effort. Requests are cached on the demodulator and passband together, so a peer already running both is
  not asked again; after a request whose reply was lost the next one is always sent. On an RTL-family input DSD-neo
  demodulates the I/Q itself and the peer only follows the frequency: it is asked for `-B`, best-effort, as before,
  whatever the target runs, and whatever demodulator the peer is on. A rigctl reconnect during the scan (the `9` key, or
  the menu's host and port) to the same host and port keeps what the scan needs to put the peer back; one to another
  host or port, while the old peer may be on an AM target's AM, asks the new peer for FM at the next FM or digital
  target's retune, a refusal failing that retune, and leaves the old peer as the scan last set it. A reconnect that
  fails keeps the connection in use.
- **Tone filter.** `--tone-allow <list>`, `--tone-block <list>` or `--no-tone-filter` in the `options` column set an
  `nfm-conventional` target's own CTCSS/DCS receive policy; without one the configured policy
  (`--tone-allow`/`--tone-block`, `[analog] tone_filter` and `tone_list`) applies (see "Tone filter" in `docs/cli.md`).
  The list takes `/` between entries: an unquoted comma ends the `options` cell, and a row whose list runs on past one
  (into a field past the header, or into a column whose whole field is then a run of `/`-separated entries with no
  space, starting with a supported tone or code, alone or followed by another row option such as `--squelch-db -60`) is
  refused with `use / between entries, not commas`, as is a quoted cell with a comma. The Qt/Android preview of an
  imported target file names it (`Tone filter: allow 100.0 Hz/D023N`, `Tone filter: off`), or `Tone filter: inherit` on
  an `nfm-conventional` target without one. The policy is a setting, shown apart from the tone or code received. Under a
  list policy each transmission is muted while it is checked (800 ms, to 1,600 ms while the list holds a DCS code and a
  received code is still being confirmed), and holds the target while its carrier lasts, under `Tone check` with no
  countdown meanwhile. The check is not activity: it restarts no `activity_hold_ms` and the target's idle dwell keeps
  running through it, so a transmission that ends before its verdict leaves no hold behind it, and repeated short bursts
  the policy never passes (kerchunks, noise) cannot park the rotation; once the dwell has run out, the tick after a
  burst advances. Traffic the policy allows is activity like any carrier and leaves the ordinary hold, then a fresh
  dwell. Traffic the policy rejects is muted and is no activity: it never restarts `activity_hold_ms`, and at the next
  tick the coordinator advances, without waiting out the hold that earlier traffic earned, which is how traffic that was
  passing and turns out to carry a blocked (or, under allow, an unlisted) tone or code releases the target. So does
  traffic rejected and ended before the next tick came: the rejection outlives its carrier for the coordinator until the
  next carrier opens or the target changes, so the hold the traffic earned while it passed is not waited out either. The
  `Y` hold keeps the target, muted. With nowhere else to go (a list with this one target, or whose other targets are
  avoided, cooling down from a failed retune, or skipped at every visit for a width the DSP rate cannot filter) the
  target mutes the traffic and stays, without rotating on its idle dwell meanwhile, and the Scan Timing row reads
  `Carrier` with no countdown; once that traffic ends, the hold and the dwell run as after any carrier. A target of
  another type on the same frequency counts as somewhere to go, since it runs no tone check (a mixed-mode repeater's
  `dmr-conventional` target takes the DMR traffic an `nfm-conventional` target's allow list rejects). A copy of the
  target under another id in another list does not (see [Same channel in two lists](#same-channel-in-two-lists)).
  Leaving the target restores the configured policy, and Config->Save never writes a target's own. An `am-conventional`
  target has no policy: the AM monitor hears no CTCSS or DCS, so its `options` refuse the switches, and while it is
  parked the configured policy judges and mutes nothing and its carrier holds it under `Carrier`. A configured list
  policy with no `nfm-conventional` target in the list has no effect, since every target runs its own type's mode, and
  scan start says so once.
- **Controls.** `--scan-max-visit-ms`, the `Y` hold, `L`/`J` and avoid work exactly as for digital targets, including
  while a carrier holds the target. The voice gate never applies to an analog target, so a global `--scan-voice-only`
  does not block one, and voice-gate switches are rejected in its `options`.
- **What it refuses.** An analog target takes no `modulation`, `chan_csv`, `p25_bandplan_csv` or key column, and its
  `options` accept only `--scan-max-visit-ms`, `--squelch-db` or `--squelch`, the width option of its own kind,
  `--no-service-names` and, on an `nfm-conventional` target, the tone filter and `--tone-name`
  ([details](csv-formats.md#analog-rows)). Live decryption changes are
  refused while it is parked. `nfm-trunk` and `am-trunk` are refused with `analog targets are conventional only`, and
  `nfm`, `am` or the analog FM spellings (`fm-conventional`, ...) with a hint naming the conventional type to use.

## Simplex digital targets

The simplex digital types each scan one conventional channel of a mode DSD-neo already decodes:

| Type | Decoder | Symbols | Receive profile |
|------|---------|---------|-----------------|
| `ysf-conventional` | YSF (`-fy`) | 4800 sym/s C4FM | 12.5 kHz |
| `dstar-conventional` | D-STAR (`-fd`) | 4800 bit/s two-level GMSK | 6.25 kHz |
| `dpmr-conventional` | dPMR (`-fm`) | 2400 sym/s 4FSK | 6.25 kHz |
| `m17-conventional` | M17 (`-fz`) | 4800 sym/s 4FSK | 12.5 kHz |
| `tetra-dmo-conventional` | TETRA (`-fT`) | 18000 sym/s pi/4-DQPSK | 25 kHz, the TETRA channel filter on the CQPSK chain |

- **One landing per visit.** Every time the scan parks on a target, its type decides the symbol rate, the slicer
  levels, the modulation, the chain and its channel filter, and the symbol timing, whatever the target before it ran
  (an NFM channel, an NXDN48 one, a TETRA one) and whatever that target left behind. The decoder is timed for the rate
  the front end delivers once the retune lands, and the front end's symbol timing for the radio's own sample rate:
  TETRA's 18000 sym/s at a 72 kHz DSP bandwidth is 4 samples per symbol.
- **Modulation.** Each class has one modulation, so the `modulation` column takes only `auto` or an empty cell.
  `auto` lands the class's own modulation even under a global `-m` lock; an empty cell leaves a lock's slicer setting
  in force, as for DMR and NXDN, while the chain stays the class's.
- **What it refuses.** No `chan_csv` or `p25_bandplan_csv`, and no `-trunk` form.
- **Skipping silent channels.** YSF and M17 are checked as 12.5 kHz channels, dPMR and D-STAR as 6.25 kHz ones. A TETRA
  DMO target gets no check: the Scan Timing row shows `No check: mode` and the log says once that TETRA DMO channels
  have no check.

`-Y` channel maps take the matching row modes `ysf`, `dstar`, `dpmr`, `m17` and `tetra-dmo` (see
[csv-formats.md](csv-formats.md)). A typed row follows the same rules as the target of its type: what holds it, the
policy table, voice-only, its keys, and for a `tetra-dmo` row the TETRA rules below (it is visited only where its
chain runs and holds only on direct mode content). A call the policy table turns away holds a typed row no longer
than an idle channel: short data under the default `--no-data-calls`, say, does not extend its hangtime (`-t`), and
neither do the frames of an M17 packet that was turned away, while the packet goes on. That holds for the refused
transmission only: the next call on the row gets the usual short wait for its frames to be checked. A blank row in the same list
runs the session's own decoder and receive chain, whatever row came before it. A
`tetra-dmo` row always runs the TETRA receive chain, even under a `-m` modulation option such as `-mc`, after an
`nfm` row, or with `DSD_NEO_CQPSK=0`. An untyped `-Y` row under a global `-fT` keeps decoding TETRA and
holds on checked TETRA content, trunked or direct.

The Qt and Android scan lists build these targets from frequency entries and saved systems
([Qt and Android scan lists](#qt-and-android-scan-lists)). A list with a TETRA DMO target runs at one bandwidth for
the whole session: **App default** is then 72 kHz, and a list set to another bandwidth is refused at start with the
fix.

### TETRA DMO targets

TETRA needs more of the receiver than the other simplex modes, so a `tetra-dmo-conventional` target (and a `tetra-dmo`
row in a `-Y` map) is visited only where its receive chain can run. When it cannot, the scan skips it at every visit,
says why once in the log and on the status line (`Skipped at every visit: ...`), and tells a typed frequency why it is
no pick. Checking the list itself (Qt, `--validate-config`) does not look at the radio.

| Needs | Otherwise |
|-------|-----------|
| A radio I/Q input DSD-neo tunes: RTL-SDR, rtl_tcp, SoapySDR or Airspy | Skipped for the session. Audio input, a rigctl peer behind audio input, an I/Q replay and an I/Q stream cannot run it. |
| A TETRA DSP rate: a multiple of 18 kHz from 36 to 144 kHz, normally the 72 kHz DSP bandwidth (`-i rtl:dev:freq:gain:ppm:72`) | Skipped until the rate changes. dsd-neo never changes the bandwidth on its own. While the radio is opening or reopening and has no rate yet, the target waits for it. |
| The channel filter on (no `DSD_NEO_CHANNEL_LPF=0`) and no `--tetra-uplink` | Skipped. |

- **Checked again on air.** Once a TETRA DMO target (or a `-Y` `tetra-dmo` row) is on air, the scan checks the timing
  the radio applied for it and that the radio runs the TETRA receive chain, and checks again all the time. If the rate
  changes, or the timing does not match it, or the radio settled on another receive chain, the scan leaves it at once
  for the next one that can be visited, even under a hold, which stays and keeps where it lands. A radio that is
  reopening keeps it. Each target or row is named once for the scan session, at the start, on air or when the DSP
  rate changes, whichever comes first: later visits it leaves for the same or another reason are not named again. The
  status line still lists it among the targets skipped at every visit. Typing the frequency of a target or row the
  scan is leaving for this reason is refused with the same reason, rather than held, and so is switching off the
  last other list when the target on air is one the scan is leaving.
- **A start that can visit nothing is refused.** When no target in the lists that are on can be visited (every one is
  a TETRA DMO target at the wrong rate, say, or an NFM target whose width the rate cannot filter), the scan does not
  start: `--trunk-scan: no target can be visited on this input; target "a" (and 1 more): ...`, with the first target's
  reason. `--trunk-scan-hold` on a TETRA DMO target that cannot be visited is refused with its reason too, and so is
  typing its frequency. Unlike a start without a hold, these do not wait for a radio that has not published its rate
  yet: a hold is tied to the park it asks for, which the scan cannot tune before the rate is known, so it would be lost
  anyway. Give the hold again, or type the frequency again, once the radio is up.
- **Every visit starts cold.** Each time the scan parks on a TETRA DMO target, even right after another TETRA DMO
  target, the TETRA decoder starts with nothing from before: no network or colour code, no calls, no polarity, nothing
  shown, no voice frame or decode error counts. So a radio heard on one row is never shown on the next. The decoder's memory is set up once for the scan and
  kept between rows, so a mixed list costs nothing extra per hop. Pausing the scan or stopping it leaves the decoder
  cold too; a session you started with `-fT` keeps decoding TETRA after it.
- **Dwell.** A DMO call sends its synchronisation bursts in frames 6, 12 and 18, about every 340 ms. A dwell shorter
  than about 400 ms can pass a busy channel without one, so give `tetra-dmo-conventional` targets a `dwell_ms` of 500
  or more.

### What holds a simplex target

A simplex target stays past its idle dwell only on content its protocol checked, heard on that target's own visit: a
frame read while another target was on air, or while the retune was still in flight, holds nothing. Sync words alone
never hold one.

| Type | Holds on | Never holds on |
|------|----------|----------------|
| `ysf-conventional` | a header (FI 0) or communication (FI 1) frame whose FICH passed its CRC | a terminator (FI 2), a test frame (FI 3), a failed FICH |
| `dstar-conventional` | an RF header, a slow-data header or a D-PRS record whose CRC passed | the resynchronization words, however many in a row |
| `dpmr-conventional` | a Communications_Start header whose CRC-8 passed; a voice frame whose two CCH halves passed their CRC-7 as a pair (frames 0/1 or 2/3) | a frame with a failed or unpaired half |
| `m17-conventional` | a link setup frame whose CRC passed, one rebuilt whole from the six LICH chunks, a packet whose CRC passed, two clean LICHs in a row | a BERT test frame, an LSF that `-F` decodes despite a failed CRC |
| `tetra-dmo-conventional` | a DSB whose SCH/S and SCH/H passed carrying DM-SETUP, DM-CONNECT ACK or DM-OCCUPIED; direct mode speech whose CRC passed and that re-encodes cleanly; short data whose FCS did not fail; an encrypted DM-2-C DSB | trunked (TMO) traffic, a DSB whose SCH/H failed, DM-RESERVED, a DM-SETUP PRES or gateway set-up before its call's DM-CONNECT ACK or DM-OCCUPIED |

- **D-STAR hold limit.** A D-STAR radio repeats its header in the slow data, but it may send text or position data
  instead for a while. If that lasts longer than the target's activity hold, the hold can run out in the middle of a
  call. Raise the target's `activity_hold_ms` if your D-STAR calls get cut that way.
- **Test transmissions.** On a `ysf`, `m17` or `tetra-dmo` row of a `-Y` list, and on the matching trunk-scan target,
  a YSF test frame, an M17 BERT frame and trunked TETRA traffic only show the channel is that mode: they do not keep
  the row and do not count as activity for [Skipping silent channels](#skipping-silent-channels). A `-Y` row with no
  mode still counts them, as before.
- **TETRA slot filter.** The DMR/P25 receive slot filter does not apply to TETRA DMO.

### The policy table

Every hold on a simplex target, a protocol report or decoded voice under `--scan-voice-only`, goes through one set of
rules:

| Family | Talkgroup and radio lists | Data calls | Private or group calls | Encryption |
|--------|---------------------------|------------|------------------------|------------|
| YSF | not used (callsigns) | DT 1 is data | CM 3 (individual) is private, CM 0 (group/CQ) group, CM 1 (radio ID) never known | never encrypted |
| D-STAR | not used (callsigns) | the header's DATA flag; a D-PRS record is never data (presence of its voice transmission) | never known | never encrypted |
| M17 | not used (callsigns); the receive CAN filter still applies | packet mode and data streams | never known | the checked LSF's encryption type |
| dPMR | the 24-bit called and calling IDs as numbers (the dial string is only shown), from the Communications_Start header that opened the call; a call joined without its header is anonymous | the checked communications mode | never known (dPMR has no group bit) | scrambled, as the decoder reads it (Version 3, which TS 102 658 calls manufacturer specific) |
| TETRA DMO | the GSSI or ISSI and the source ISSI from the call set-up | short data and circuit mode data (circuit modes 1 to 7; a reserved mode, 9 to 15, is of unknown kind); an encrypted DM-2-C burst is never data (presence) | the set-up's call type; acknowledged short data (DM-SDS DATA) is private, unacknowledged (DM-SDS UDATA) never known | the call's security class; a DM-2-C burst is encrypted |

- A setting that limits a field holds nothing while that field is unknown: with data calls off (`--no-data-calls`,
  the default) a call of unknown kind does not hold, with `--enc-lockout` a call of unknown encryption does not hold,
  and with group or private calls switched off a call of unknown party does not hold. So an M17 target under
  `--no-data-calls` holds on its LICH only after a checked link setup said the stream is voice, and a dPMR or D-STAR
  target, whose calls never say their party, holds nothing while group or private calls are switched off. Presence
  is not a call of unknown kind: a D-PRS record and an encrypted DM-2-C burst are known not to be data calls, so they
  hold under the default `--no-data-calls`; `--enc-lockout` still stops a DM-2-C burst, which is encrypted.
- A TETRA DMO burst under a DMO reserved system code (1010, 1011, 1110, 1111) counts only when its content could be
  read: an encrypted DM-2-C burst under such a code holds nothing.
- M17: a decoded end of stream, or a clean LICH that disagrees with the checked link setup's callsigns or type
  (another transmission whose end was missed), makes the reports after it anonymous until a link setup is checked
  again. Any gap in the stream (frames lost, or a missed end and link setup) does the same: the reports stay
  anonymous, and the speech does not count for `--scan-voice-only`, until a link setup passes its check again (a link
  setup frame, or one rebuilt from the LICH parts heard after the gap, at least six frames). A link setup that fails
  its check never counts. A transmission that changed only its CAN or encryption is therefore never credited with the
  old link setup's fields.
- dPMR and TETRA DMO calls go through the talkgroup and radio lists like DMR calls. A report with no target ID (a
  dPMR call whose header was not received, an encrypted DM-2-C burst) holds nothing while a talkgroup Hold or the
  allow list is on, or when the radio list blocks its known source. A dPMR call's IDs come only from the header that
  opened it; its voice frames confirm the call but never name its stations, and a frame on another colour code ends
  the call, so a dPMR call joined after its header, after a colour code change, or picked up again after a short fade
  without a new header, is anonymous until its own header.
- The M17 CAN filter: with a receive CAN set, a target holds only on a checked LSF of that CAN; an LSF of another CAN,
  and LICH frames before any checked LSF, hold nothing. On a typed `m17` row such a transmission also does not keep
  the row past `-t`, a long packet of another CAN included.
- A talkgroup Hold keeps a `tetra-dmo` target or row past its visit cap only while a direct mode call on the held
  talkgroup is heard on this visit; a trunked call on the same talkgroup does not. YSF, D-STAR and M17 calls never
  keep a target past its cap for a talkgroup Hold: they address callsigns, not talkgroups.

### Voice-only scanning

With `--scan-voice-only` a target holds only on speech its decoder decoded cleanly on this visit, clear or decrypted,
and only voice of the target's own mode counts: a YSF target takes YSF voice, a `tetra-dmo` target only direct mode
TETRA speech. Encrypted voice without a key never counts, in any mode. A dPMR call's voice is judged by the 24-bit
called and calling IDs the checked header that opened the call named, as its reports are; a call joined without its
header holds nothing under a talkgroup Hold or the allow list. Voice heard
on the visit before (on another target, or before this target's retune landed) holds nothing. TETRA voice that is
muted for policy or encryption is never decoded, so it never holds a target.

### Keys

| Type | Keys in the target's row |
|------|--------------------------|
| `ysf-conventional`, `dstar-conventional`, `tetra-dmo-conventional` | none: these modes are not decrypted, so every key option and key column is refused |
| `dpmr-conventional` | only a scoped `-R` scrambler key (0 to 32767) in `options`, with `-4`, `--no-force-key`, `--key-profile-ref` and `--no-decryption-keys`, as a saved NXDN-scrambler system carries them; no key column or key file |
| `m17-conventional` | none of its own: the session's keys apply, and any key option or key column is refused |

A live key change from the Qt/Android key sheet follows the same table. An M17 scrambler or M17 AES key is only ever
the session's: a live change of the target's own keys refuses it for every target type. The refusal says why, for example
`-R: a tetra-dmo row or target takes no key setting: it decrypts nothing`. `-Y` rows of these modes follow the same
rules.

A target's `--key-profile-ref` is 1 to 63 letters, digits, `_` or `-`, not starting with `-`, in either form
(`--key-profile-ref id`, `--key-profile-ref=id`); any other value refuses the target, never showing the value
([Scoped decryption maps](csv-formats.md#scoped-decryption-maps-and-companion-files)).

## Skipping silent channels

Skip-silent lets a scan leave a silent conventional channel early (issue #834). When the receiver lands on a
conventional trunk-scan target or a `-Y` row, DSD-neo takes one quick reading of the radio signal on that channel. If
the reading finds nothing there, the scan moves on at once instead of waiting out the target's idle dwell or the `-Y`
hangtime (`-t`). A channel that is carrying a signal DSD-neo can receive normally reads busy and keeps its normal
timing; the [limits](#limits) below list what can be missed. It is off by default, and with it off no scan timing
changes.

Turn it on with `--scan-skip-silent` (`--no-scan-skip-silent` turns it off, also over a config file value), with
`[trunking] scan_skip_silent = true`, with the terminal's Trunking > Follow > `Silent channel skip`, which applies from
the next visit (the channel on air or being tuned when you turn it on is not checked), or with a Qt/Android scan list's
**Skip silent channels** checkbox, which applies at the next start. It is one setting for the whole session: it covers
every conventional target and every `-Y` row, and it is never a row or target option (an `options` cell refuses it).
Without `-Y` or `--trunk-scan` it does nothing, and the start warns
`--scan-skip-silent has no effect without -Y or --trunk-scan` (naming `[trunking] scan_skip_silent` when the config
turned it on).

### What the check measures

- The receiver measures the power inside the channel and compares it with the receiver's own noise, read across the
  whole band it takes in, or with the noise just beside the channel where that is lower. It takes a low reading of
  the band (the level three quarters of it stand above), so other transmitters in the band, busy neighbours included,
  do not raise it, as long as they leave much of the band on the noise: when transmitters or a raised floor fill most
  of the band and the channel's sides too, with the channel itself clear, both noises read high, the channel reads
  that much quieter, and a weak signal on it can be skipped (docs/signal-search.md "Limits"). It reads nine back-to-back slices of at least
  10 ms each, so the reading covers at least 90 ms (90 to 96 ms at the RTL-SDR's default 1.536 Msps, depending on the
  channel width). The channel is silent only when every slice reads less than 5.0 dB above that noise (3.2 dB on a
  native Airspy, `-i airspy`). One busy slice
  is enough to keep the channel.
- It also reads the noise just beside the channel, on both sides. If that stands more than 8.7 dB over the band's
  noise, the band's noise does not stand for the noise at the channel, and the check gives up (below).
- The width it looks at is the channel's own: 12.5 kHz for P25 (both phases), DMR, NXDN96, YSF and M17; 6.25 kHz for
  NXDN48, dPMR and D-STAR; the channel width an `nfm` or `am` row or target runs. A typed row or target is judged in
  its mode's width. An untyped `-Y` row is judged in every width of the decoders the session runs, and is silent only
  if it is silent in all of them. With the analog monitor on beside digital decoders (`-8`) the monitor's width is
  judged too, on an untyped row and on a typed digital row or target alike, since the monitor plays there as well; an
  `-8` monitor with no NFM width set gets those rows and targets no check. Every width in a reading must read silent
  for the channel to be skipped, but judging another width is not only an added test: it changes the measurement
  itself (the transform size follows the narrowest width), so the other widths' levels move too. In rendered noise
  with a weak tone near the channel, 12.5 kHz alone read 5.015 dB (busy) while 12.5 kHz with a 5 kHz analog width read
  4.996 dB (silent): adding a width can add a skip.
- An ongoing DMR transmission from a single radio sends a 27.5 ms burst every 60 ms (ETSI TS 102 361-1 clauses 4.2.2
  and 10.2.3). Back-to-back slices of at most 13.75 ms hold one slice wholly inside one of those bursts at any phase
  once there are at least ceil(32.5 / slice length) + 2 of them: six at the check's slice lengths. The nine slices of
  the reading are three more than that, so the burst timing alone never makes such a channel read silent. This is
  about an ongoing train of bursts: a single short burst (a wake-up, a data or status burst) can fall outside the
  reading (see the [limits](#limits)).
- The threshold and the rest of the measurement come from a calibration against DSD-neo's own reception: a signal
  1 dB weaker than the weakest one DSD-neo still receives was never read as silent in the earlier calibration's tested
  conditions, in any mode, width or supported sample rate (10,316 signal conditions, 30.9 million trials). Those
  conditions were the RTL-SDR capture geometry, with busy neighbours at 1.536 Msps only, rendered rather than
  received; they do not cover the raised-sideband case under "Limits" below. Every NFM
  width was tested with both a narrow-band transmitter (one made for 12.5 kHz channels) and a wide-band one (made for
  25 kHz channels), each with a test tone and with speech-like audio. Noise alone on a flat noise floor read silent in
  every test (1,136 noise conditions, 3.41 million trials). The method and figures are in
  [Quiet-channel calibration](signal-search.md#quiet-channel-calibration). The native Airspy's 3.2 dB threshold has
  its own calibration, on the Airspy's centred capture at each of its four rates through modelled receiver responses
  (computed passband shapes, a dip at the channel and ADC noise levels; rendered, not received), with the occupancy
  check and the `-8` masks below.

  The native Airspy's calibration rendered 7,992 conditions at each of its four rates under each of eight modelled
  responses, 7,223 of them with a signal 1 dB weaker than the weakest one DSD-neo still receives: 2,000 selection and
  3,000 validation trials per condition under the nominal response, 300 and 600 under the others (52.0 million
  validation readings of a signal at each rate). No signal read silent at 3.2 dB. The lowest reading kept in validation
  was 3.81 dB with the 2 dB dip at the channel and 5.67 dB under every other response. With no miss, the one-sided 95%
  bound per condition is about 1.0e-3 under the nominal response and 5.0e-3 under the others. The tables, per response
  and rate, are under [Native Airspy calibration](signal-search.md#native-airspy-calibration).


### What a skip costs and logs

- A visit is skipped at most once. The check starts as soon as the channel lands, on a `-Y` row as on a trunk-scan
  target. It waits for the first samples from the new frequency (up to 1 second after the tune lands, or after the check
  starts again later in the visit), and starts its reading as soon as they come: it lets the first 10 ms of them go by,
  then reads for about 90 ms, and has up to 400 ms for its answer. The scan acts on the answer as soon as it comes. A
  frame being decoded comes first: noise on some channels keeps looking like the start of a frame (NXDN48 and dPMR
  noise often does), and a reading that waits for such frames to end (rather than starting at once) first lets 125 ms
  of the new channel's samples go by. So a skipped visit lasts about as long as the tune, the receiver's retune mute
  and the reading take, not a whole dwell or hangtime.
- The skip races the channel's normal wait: a trunk-scan conventional target's idle dwell (`dwell_ms`, 3 s by default;
  `-t` does not set it), or a `-Y` row's hangtime (`-t`). A dwell or hangtime shorter than the check's own time gains
  nothing: the visit ends on its dwell before the answer comes, and no skip line is logged. On the rtl_tcp loopback
  bench below a skipped visit took about 0.24 s at the default retune mute and 0.15 s with a shorter one, NXDN48 and
  dPMR noise included. The other way round, with skip-silent on a longer dwell costs little: a silent channel is still
  left as soon as the check answers, so the extra time is spent only on channels that read busy or get no check, which
  is where a call may be starting.
- Measured on a synthetic test scene over an rtl_tcp loopback (`tools/bench_scan_skip_silent.py`: 12 silent channels and
  three that each call for 4 s about every 20 s, 240 s per run, three runs, with a 3 s dwell, or `-t 2`), every silent
  DMR, NFM and P25 visit was skipped, and no channel was skipped while a call was on air through the reading. With a
  25 ms mute (`DSD_NEO_RETUNE_MUTE_MS=25`, closer to a USB dongle, but still the rtl_tcp loopback, not real hardware) a
  skipped visit took a median of 0.15 s (0.24 s before the check acted as soon as its capture and answer were there),
  and with the default mute 0.24 s (0.32 s before). On a second scene whose silent channels are NXDN48 and dPMR
  channels carrying only noise, every visit was skipped, in a median of 0.15 s (0.28 s on dPMR and 0.39 s on NXDN48
  before). On the desktop's own RTL-SDR a skip took 0.17 s over USB (0.24 s before), 0.26 s through an rtl_tcp server
  (0.35 s before) and 0.52 s through SoapySDR, unchanged: there the time is the wait for the receiver's first samples
  after the retune and the delivery of the reading's samples. CPU use was the same as before per second of scan (2.0 to
  2.8 % of one core on a host busy with other work), with more visits per second.
- A check that cannot finish (no samples in time, no answer in time, clipped samples) changes nothing: the visit runs
  its normal timing.
- Each skip logs one line, for example
  `NOTICE: scan: skipped quiet County Fire 154.000000 MHz: -97.2 dBFS, floor -98.8 dBFS (1.6 dB)` for a target (its
  label, or its id when it has none) or `NOTICE: scan: skipped quiet row 3 154.000000 MHz: ...` for a `-Y` row
  (counted from 1). It gives the channel's power, the receiver's noise it was compared with and how far apart they
  are. The line is written when the scan decides to skip, just before it moves. If the tuner then refuses the tune,
  the line is in the log but the receiver stays where it was.
- The signal reading is never activity. It never holds a channel, never counts as a decode, never extends a dwell or
  hold, and nothing it measures goes to call history, event or location files, or counts as activity for trunk scan.
  It can only make a visit shorter.

### Reading length (experts)

`--scan-skip-silent-ms <ms>` (or `[trunking] scan_skip_silent_ms`) sets how long the reading lasts, for users who
accept more missed calls for a faster scan. The value is rounded up to whole 10 ms slices: 81 to 90 gives the
calibrated nine, 60 gives six, 500 gives fifty. Each slice keeps its length at the receiver's rate (10.0 to 11.5 ms),
so the reading lasts that many slices of it: 60 reads for 60 to 69 ms. Unset (or 0 in a config file), the check reads
its calibrated nine slices, exactly as without the option. It is session-wide, like `--scan-skip-silent`, and an
`options` cell refuses it.

- Only the nine-slice reading was calibrated, on the RTL-SDR's capture and on the native Airspy's alike. The 5.0 dB
  threshold (3.2 dB on a native Airspy) and the 8.7 dB guard stay the same at every length, but below nine slices they
  are not calibrated: a weak signal, or one that fades during the reading, is more likely to read silent and be
  skipped. A short check at 1.536 Msps (not a calibration) found no live signal read silent at six slices, live DMR
  read silent at three, and weak M17 and dPMR read silent at one; no such check was run on a native Airspy.
- A channel that can carry a single DMR radio is still read for at least six slices (60 to 69 ms): a typed DMR row or
  `dmr-conventional` target, or an untyped row or a row in mode `inherit` while the DMR decoder is on. Six slices is
  the fewest that always hold one slice wholly inside a burst of an ongoing DMR transmission (above).
- Longer readings (above 90 ms) skip less often and are less likely to skip a weak live signal, at the cost of a
  longer skip. The time the scan waits for the answer grows with them.
- When the setting shortens the reading, the first check logs, on every receiver,
  `WARNING: scan: --scan-skip-silent-ms 50 reads 5 slices (50 to 53 ms), shorter than the calibrated 9: a weak or fading signal can read silent and be skipped.`
  (with the span at the receiver's rate), and the first DMR channel read for its floor logs
  `WARNING: scan: --scan-skip-silent-ms 50: DMR channels are read for 6 slices (60 to 64 ms), the fewest that always hold one whole slice inside a burst of an ongoing DMR transmission.`
  A value that rounds to nine or more slices logs nothing. The option has no effect without `--scan-skip-silent`, and
  says so at start.

### When a channel is never skipped

- Trunked targets: they are never checked.
- A held target or row (`Y`, or a target or row you typed the frequency of), a conventional activity hold, a target
  whose tone check is still running, and an open analog carrier, whatever its tone or code.
- A `-Y` row under `--scan-voice-only` whose voice the voice gate has heard: the voice gate decides when it steps. A row
  still in its qualify window can be skipped as under any other setting, as long as nothing it received passed its
  protocol's checks (below).
- A list with nowhere else to go: one target or row, or every other one avoided, cooling down after a failed retune,
  or skipped at every visit for its width.
- A row whose step, walk or entry tune is still pending.
- A visit with a carrier, or with a frame whose content passed its protocol's checks (its CRC or error correction), at
  any point, counted from the moment the scan starts tuning to the channel: that ends the visit's check, and the visit
  runs its normal dwell, hangtime or hold. Any carrier counts, whatever its tone or code, even one that ends before its
  tone check finishes. A sync alone does not count: noise that only looks like the start of a frame (NXDN48 and dPMR
  noise often does) no longer keeps a silent channel. A frame whose verdict is still open (one that passed part of its
  checks and waits on the rest, such as a D-STAR voice frame waiting for its header, or a dPMR voice frame with one of
  its two control halves checked) holds the skip back while it waits; if the check's answer is more than a quarter of a
  second old by then, the visit keeps its normal timing. A D-STAR transmission proved only by its sync words (two
  resync words in a row, with no header or D-PRS CRC) plays, but it is no checked content: its superframes hold the skip
  back while they keep coming, and the check can still skip the channel once they stop.
- A hold, an edit to the list or channel map, a width change, an input switch, a pause or a loaded config throws the
  reading away. Once nothing keeps the channel any more, the check can run again on the same visit.
- A Signal search start, or turning the setting off, ends the check. Turning the setting on (from the terminal, the API
  or a loaded config) leaves the channel on air, or the one being tuned, unchecked: calls it carried while the setting
  was off were not counted, so the setting applies from the next tune.
- A band where more of it stands over the noise than noise alone explains: when the share of the band's noise
  reading that stands over its noise is more than 5% over the 2% noise alone puts there (strong transmitters or a
  raised floor over part of the band), the check gives up on that visit (the occupancy check). In a crowded band that
  means fewer skips; it never adds one.
- A channel whose neighbours on both sides raise the noise beside it by more than 8.7 dB over the receiver's own
  noise: the check gives up on it. A steeply sloping noise floor or a broad interferer usually makes it give up too.
  That costs speed, never a missed signal.

### Receivers and settings that get no check

On these the scan keeps its normal timing, as if the setting were off. The Scan Timing row names the reason (in
brackets below), and the log says how to fix it; see
[What the screens and the log show](#what-the-screens-and-the-log-show).

- An Airspy through SoapySDR (`-i soapy:driver=airspy`), at any rate (`rate`): use the native Airspy input
  (`-i airspy`), which is checked at 2.5, 3, 6 and 10 MS/s. A SoapySDR device reached through SoapyRemote (named or
  found by discovery), or opened by a SoapySDR module dsd-neo does not know, gets no check at any rate either, since
  it may be an Airspy (`rate`). A
  HackRF through SoapySDR is checked at the 10 MS/s it normally runs (a HackRF moved to a lower rate near the top of
  the tuning range is checked only if that rate is one the check covers).
- An RTL-SDR whose tuner takes offset tuning (an E4000, for example), which DSD-neo turns on by default over USB and
  which also removes that shift (`tuner`).
  Setting `DSD_NEO_RTL_OFFSET_TUNING=0` gives it the check. The common R820T and R828D tuners refuse offset tuning
  and are checked, and so is rtl_tcp unless `DSD_NEO_RTL_OFFSET_TUNING=1` turns offset tuning on there.
- `DSD_NEO_DISABLE_FS4_SHIFT=1` on an RTL-SDR, rtl_tcp or SoapySDR input, which turns that shift off (`tuner`). A
  native Airspy (`-i airspy`) takes no shift, so the setting leaves its check as it is.
- A native Airspy (`-i airspy`) at a rate its firmware lists other than 2.5, 3, 6 and 10 MS/s (`rate`): set
  `--airspy-sample-rate` to one of those four that the Airspy lists (in samples per second, for example 2500000 or
  10000000 on an R2, 3000000 or 6000000 on a Mini). Leaving the rate to the device does not choose among those four:
  it takes the highest rate the firmware lists on the desktop and the lowest on Android. At those four rates it is
  checked at 3.2 dB.
- A sample rate the calibration did not cover (`rate`). Checked rates are 0.96, 1.024, 1.152, 1.2, 1.28, 1.44, 1.536,
  1.6, 1.8, 1.92, 2.048 and 2.4 Msps, and an Airspy's 2.5, 3, 6 and 10 MS/s, exactly. An RTL-SDR or rtl_tcp stream
  runs 1.024, 1.152 or 1.536 Msps at every DSP bandwidth; a SoapySDR device picks its own rate and gets no check at
  any other. An Airspy HF+ through SoapySDR runs its own rates below 1 MS/s and gets no check.
- Audio inputs (rigctl with TCP, UDP or Pulse audio, files), I/Q replay, an IF audio input (`-i ifaudio`), an I/Q stream (`-i iqtcp:`, `-i iqudp:`,
  which no scan starts on), and builds without radio support (`input`).
- An analog width the calibration did not cover (`width`). Checked NFM widths are 8, 10, 11.25, 12, 12.5, 15, 16, 20
  and 25 kHz; checked AM widths are 5, 6, 8, 8.333 (8333 Hz), 10, 15 and 20 kHz, exactly. Any other width gets no
  check, for example NFM 13.5 kHz or AM 12.5 kHz.
- An NFM row, target or session with no width set: its default filter is not one fixed width (`width`). Set a width
  (the row's `--nfm-bandwidth-hz`, or the configured `--nfm-bandwidth-hz`) to give it the check. An AM channel with no
  width set is checked at its 6 kHz default. The same goes for the `-8` analog monitor beside a digital decoder: with
  no NFM width set, the rows and targets it plays on get no check.
- A `tetra-dmo` row or `tetra-dmo-conventional` target (`mode`): the check has no TETRA calibration, and nothing set on
  the row gives it one.
- An untyped `-Y` row under a decoder set that holds ProVoice, X2-TDMA or TETRA, which have no known channel width for
  the check (`modes`). TETRA frames are still checked for the `-Y` hangtime (see below); only this quiet check has no
  TETRA width. Auto (`-fa`, the default) holds ProVoice and X2-TDMA, so untyped rows under Auto are never
  checked. Type the rows (a `mode` column), or choose decoders without those modes. An untyped row also gets no check
  while the M17 encoder runs, or when none of the decoders in use is one the check knows (P25, DMR, NXDN, YSF, M17,
  dPMR or D-STAR).

### What the screens and the log show

With the setting on, the terminal's Scan Timing row and the Monitor screen's scan timing line in the Qt and Android
app show where the check stands, in place of `Idle dwell`, the voice gate's `Qualify` or a `-Y` row's `Hangtime`:

- `Quiet check`: the check is running on this channel. If it finds the channel silent, the scan moves on early. If
  the channel reads busy, the usual phrase comes back and the channel keeps its normal timing.
- `No check: input`, `No check: tuner`, `No check: rate`, `No check: width`, `No check: modes` or `No check: mode`
  (a TETRA DMO row or target): this channel cannot be checked, for the reason named in the list above, and keeps its
  normal timing. On a `-Y` scan it shows while the channel the receiver is on has carried no call, and goes once a
  call is heard there, a digital call or an analog call that passed the squelch and any tone check: on a row, from the
  moment the scan landed on it; before the first row, or after a channel change that failed or an input switch, from
  that moment.

The countdown beside the phrase is the same either way. A trunked target shows neither. In the Qt and Android app a
screen reader also hears what the phrase means, once each time it changes, for example "Skip silent channels can't
check channels on this input. Normal scan timing applies."

When a reason first applies, the log gets one line that says what cannot be checked and how to fix it. Each line
starts with `WARNING: scan: silent channel skip cannot check` and ends with `Normal scan timing applies.` A reason
that covers the whole receiver is logged once, and again when the input changes, or, for a line that names a sample
rate, when that rate changes; the SoapySDR Airspy and SoapySDR device lines below name no rate and are logged once for
the input, whatever rates its lists run at. A channel's reason is logged once for each channel, and again after that
channel, its list or the decoders change. Turning the setting off and on logs them again. `<channel>` is a target's
label (or its id when it has none), or `row N` for a `-Y` row, counted from 1:

- `input`: `... channels on audio input; it needs a radio input (rtl, rtltcp, soapy or airspy).`,
  `... channels in an I/Q replay; it needs a live radio input.`,
  `... channels on an I/Q stream; it needs a radio input DSD-neo tunes.`, or
  `... channels: this build has no radio support.` Use a radio input, live.
- `tuner`: `... channels while offset tuning is on or DSD_NEO_DISABLE_FS4_SHIFT is set; set
  DSD_NEO_RTL_OFFSET_TUNING=0, or unset DSD_NEO_DISABLE_FS4_SHIFT, to have them checked.`, or, on a native Airspy
  capture that is not centred (which a working native input never gives), `... channels on this native Airspy
  capture: its I/Q is not centred on the tuned frequency, which the check needs.`
- `rate`: `... channels at 3.2 Msps, a sample rate it was not calibrated for; docs/trunk-scan.md lists the rates it
  checks.` The checked rates are in the list above; on SoapySDR choose a device rate among them. A native Airspy at a
  rate its firmware lists beyond those logs `... channels on this native Airspy at 5 Msps, a sample rate it was not
  calibrated for; it checks 2.5, 3, 6 and 10 Msps: set --airspy-sample-rate to 2500000, 3000000, 6000000 or
  10000000, one the Airspy lists, to have them checked.` An Airspy through SoapySDR logs `... channels on an Airspy
  through SoapySDR; use the native Airspy input (-i airspy, in a build with native Airspy support) to have them
  checked.`, and a SoapySDR device that may be an Airspy `... channels on this SoapySDR device: it is reached through a
  proxy, or its driver did not say which device it is, so an Airspy, which it cannot check through SoapySDR, cannot be
  ruled out. For an Airspy, use the native Airspy input (-i airspy, in a build with native Airspy support).` A build
  without native Airspy support (`DSD_ENABLE_AIRSPY=OFF`, or no libairspy found) has no `-i airspy`: an Airspy gets no
  check there.
- `width`: `... <channel> <MHz> MHz at NFM 13.5 kHz, a width it was not calibrated for; set --nfm-bandwidth-hz to
  8000, 10000, 11250, 12000, 12500, 15000, 16000, 20000 or 25000 to have it checked.` (on AM: `--am-bandwidth-hz` to
  5000, 6000, 8000, 8333, 10000, 15000 or 20000), `... <channel> <MHz> MHz: it has no NFM width set; set
  --nfm-bandwidth-hz for it, or for the session, to have it checked.`, or `... <channel> <MHz> MHz: the -8 analog
  monitor beside its decoder has no NFM width set; set --nfm-bandwidth-hz for the session, or turn -8 off, to have it
  checked.`
- `modes`: `... row N <MHz> MHz: ProVoice, among the decoders in use, has no known channel width; give the row a mode
  (the mode column), or turn it off, to have it checked.` (naming each such decoder in use), `... row N <MHz> MHz
  while the M17 encoder runs; turn the encoder off to have it checked.`, or `... row N <MHz> MHz: none of the
  decoders in use has a known channel width; give the row a mode (the mode column), or turn on a decoder it checks
  (P25, DMR, NXDN, YSF, M17, dPMR or D-STAR), to have it checked.`

### Limits

Turning the setting on accepts these:

- A transmission that starts late in the reading, or just after it, is missed for that visit.
- A single short burst outside the reading is missed: a DMR wake-up burst, a short data or status burst.
- A channel that drops its carrier between transmissions can be checked in a gap and skipped: a DMR repeater after its
  hang time, or dPMR Mode 2 replies sent without a hang period.
- A signal more than about 1 dB weaker than the weakest one DSD-neo still receives can read silent, so a weak
  transmission can be skipped.
- The calibration used steady signals (with the power droop inside a DMR burst), not fading: a signal that fades
  through the whole reading, from a radio on the move for example, can read silent and be skipped.
- A channel left clear while transmitters or a raised floor fill much of the band round it and its sides (about three
  quarters of the band, sometimes less) reads quieter by about the raise, which the check cannot see; a raise of
  1.5 dB is enough for a signal DSD-neo receives to read silent and be skipped (docs/signal-search.md "Limits").
- An always-keyed channel (a control channel, a repeater that never drops) is normally not skipped, since its carrier
  reads busy at every visit and the setting saves nothing there. That holds only while the reading sees the carrier:
  a weak one in a band raised round it (the raised-sideband limit above) can still read silent and be skipped before
  the decoder hears it.
- Busy neighbours were tested 12.5 or 25 kHz away, on one side and on both, from 5 to 50 dB stronger than the wanted
  signal, and never made a signal DSD-neo can receive read silent. Those tests used a P25 Phase 1 neighbour, at
  1.536 Msps on the RTL-SDR path and at each of a native Airspy's four rates; other sample rates and other kinds of
  neighbour were not tested.
- An AM carrier outside the configured channel width is not seen: on a wide offset-carrier AM system set a width that
  takes in every carrier.
- With the `-8` monitor on, a digital row or target is judged in its own width and the monitor's analog width
  together. The calibration rendered each digital mode under each such pair on a plain noise floor, and with busy
  neighbours only beside the narrowest and the widest analog width (AM 5 kHz and NFM 25 kHz); it rendered no sloped
  floor, broad interferer or crowded band under a pair.

  The lowest reading kept under a pair, over selection and validation, was 5.77 dB on the RTL-SDR path (threshold
  5.0 dB), and 5.79 dB in the cross group, which adds busy neighbours, offsets and a DMR mobile's droop beside AM 5 kHz
  and NFM 25 kHz. On a native Airspy (threshold 3.2 dB) it was 3.92, 3.93, 3.99 and 3.87 dB at 2.5, 3, 6 and 10 MS/s
  with the 2 dB dip, and 5.83, 5.83, 5.79 and 5.81 dB under the other responses. No pair read silent in validation: the
  one-sided 95% bound per condition is about 1.0e-3 on the RTL-SDR path and under the native nominal response
  (3,000 trials), and 5.0e-3 under the other native responses (600).
- The occupancy check gives up on a band it reads as crowded, which only withdraws skips, but it reads its level from
  the band itself: a band raised almost everywhere, the channel's sides included, looks like plain noise to it (the
  raised-band limit above).
- Every receiver, input, width, rate and decoder set listed above runs without the check.
- The check assumes the receiver's noise floor is about level across the band it takes in. A floor that sits lower
  right at the channel than across the rest of the band makes a weak signal there read quieter. Real RTL-SDR noise
  recordings at 1.152 and 1.536 Msps were level enough; no real 2.4 Msps or Airspy noise recording was available, so
  at those rates the check was tested on computed noise only.
- The calibration's own limits, with their figures, are under [Limits](signal-search.md#limits) in the Signal search
  guide.

While a trunk scan or `-Y` runs, a sync search that gets no samples at all (a stalled rtl_tcp server, a network or
stdin audio source that stops sending) gives up its read after 100 ms on a radio input, and on UDP, TCP or stdin audio
input after about 600 ms (a first 100 ms wait that comes back empty, then 500 ms more of silence). The scan's own timers
(dwell, visit cap, hangtime, departures) then run as on a silent channel, whether or not skip-silent is on. A sound-card
input (PulseAudio, PortAudio, AAudio) waits for its source instead: a sound card keeps sending, silence included, but a
source that is suspended or stops sending holds the scan, its timers included, until it sends again.

Under `-Y`, whether or not skip-silent is on, only frames whose content passed their protocol's checks keep a row past
its hangtime. Noise that keeps looking like the start of a frame, NXDN48 noise in particular, used to keep a `-Y` row on
an empty channel until the visit cap, or for good with no cap. Now the row leaves once `-t` has passed since it landed
or since its last checked frame, whichever is later. On an RTL-SDR-family receiver the row also stays until `-t` has
passed since the radio started listening again after the retune: a retune mutes the input for a moment (over half a
second on a HackRF at its lowest rates), and a row is never left before it has been heard for `-t`. The Scan Timing
countdown shows that later deadline. A frame whose verdict is still open (one that passed part of its
checks and waits on the rest, or a dPMR frame type that carries no check of its own) holds the row up to 1 s after each
such frame, so a late-joined D-STAR call waiting for its header is not cut. A D-STAR call's resync words alone are
not checked content: the row leaves once `-t` has passed since the call's last header, slow-data header or D-PRS record
whose CRC passed (since the landing when none did), however long its superframes keep coming, unless
`--scan-voice-only` holds it on its decoded voice. ProVoice and X2-TDMA frames, which have no such check, keep the row
while they keep coming. TETRA bursts keep it only when their checks passed on something the channel carries: trunked
signalling or speech (an idle control channel included, under `-fT`), a direct mode call or short data message, an
encrypted DM-2-C direct mode burst, or direct mode speech. A burst that failed its checks, a direct mode burst of which
only the first half decoded, and a direct mode channel reservation do not keep it, so a reserved channel with no talker
is left once `-t` has run out. DMR, P25, ProVoice and EDACS syncs restart the hangtime
themselves, as before. NXDN on a conventional `-Y` scan holds the row its two extra seconds only after a frame whose own
check passed: one short check that a noise frame passes by chance does not count, and neither does a run of failed
control-channel checks. The one exception is the start of an NXDN48 call whose first frame passed a strong check on
its own: that check counts once the next frame arrives exactly one frame later, so the hold starts on that second
frame even if none of its own checks pass. The frames after it only keep the hold going when their own checks pass.

## Limitations

- P25 trunk, P25 conventional, DMR trunk, DMR conventional, NXDN trunk at both rates (`nxdn-trunk`, `nxdn48-trunk`),
  NXDN96 conventional, NXDN48 conventional, the simplex digital types (YSF, D-STAR, dPMR, M17 and TETRA DMO, each
  conventional only; [their limits](#simplex-digital-targets)) and analog NFM and AM conventional targets are
  supported. NXDN Type-C sites
  use one control-channel format at 4800 and 9600 bps (NXDN TS 1-A), so `nxdn48-trunk` shares every decoding path with
  `nxdn-trunk` and differs only in symbol rate and channel filter; neither the Type-C nor the Type-D NXDN48 path has
  been verified against a live NXDN48 trunked site from trunk scan. `-Y` with `-fi` remains available for scanning
  NXDN48 channels outside trunk scan.
- Phase 1 P25 decode captures are available for replay verification; a replay checks decoding, not live target
  rotation or conventional activity holds. P25 conventional target holds have not been verified on air, and
  Phase 2 conventional parking remains untested on air.
- Trunked TETRA is not a target type (`tetra-dmo-conventional` scans a direct mode channel). A TETRA site is followed on
  its own with `-fT -T`: its trunking state machine belongs to the session, not to a target, and no target snapshot
  carries it.
- There is one active receiver. Traffic on targets that are not currently parked can be missed.
- Group policy is global across all scan targets.
- Target CSV files are simple comma-delimited files, not full RFC 4180 CSV.
- The feature is not a replacement for a multi-receiver trunking setup when missed calls are unacceptable.

## Migrating From Existing Trunking Runs

Existing single-system trunking commands still work:

```sh
dsd-neo -ft -i rtl:0:851.0125M:22:0:48:0:2 -T -C dmr_t3_chan.csv -G group.csv --frontend terminal
```

To scan multiple systems with one receiver:

1. Keep `-G group.csv` if you want the same labels and allow/block policy for all targets.
2. Remove global `-C` or `[trunking] chan_csv`.
3. Put each trunk system's channel map in the target CSV `chan_csv` column.
4. Replace `-T` with `--trunk-scan targets.csv`.

`-Y` conventional scanning remains a separate mode for fast conventional sync scanning and is mutually exclusive
with trunk scan.

### Per-target options

The optional `options` column accepts the same [scoped switches](csv-formats.md#scoped-row-options) as conventional
channel maps. The target `type` validates protocol-specific switches. A DMR system can use `-K Keys.csv -G Groups.csv
-0 -F`; a conventional NXDN target can use `-R 1`, and so can a `dpmr-conventional` one, the only key a simplex
digital target takes ([Keys](#keys)). Relative paths refer to the target-list directory.
Unspecified settings inherit the configured defaults, and `--no-force-key` can disable inherited forcing.
A row's `-e` / `--no-data-calls` and `--enc-lockout` / `--enc-follow` override the CLI/config data-call and
encrypted-call policy while that target is parked. The terminal `d`/`e` toggles still edit the configured global
value; the data-call label under Trunking > Follow and the encrypted-call label under Encryption append
`(target: On)` or `(target: Off)` when the parked row's effective value differs.
Targets without these switches inherit that edited baseline.
Saving configuration while parked also records the global data/encrypted-call baseline, not the row's overrides.
With data calls on, a P25 trunk target does not follow a packet data grant with NSAPI 0, as without trunk scan (see the
tune controls under [Trunking & Scanning](cli.md#trunking--scanning)).

Group policies and keys are preloaded and isolated between targets. Re-parking, failed-tune recovery and shutdown
restore the associated options with the target. Conventional voice-gate switches are accepted on digital conventional
target types only; trunk systems keep their existing activity-hold policy, and an analog target holds on its
carrier. While the voice gate is on, a conventional target's `--scan-voice-hold-ms` replaces its `activity_hold_ms` as
the hold after the last voice frame and `--scan-voice-qualify-ms` replaces its `dwell_ms` as the window in which voice
must appear; targets without them keep the column values. Row metadata in a target's `chan_csv` is validated and
discarded; put system options on the target itself.

`--scan-max-visit-ms <ms>` is the exception to that conventional-only rule: every target type accepts it, trunked
included. A target that carries it wins over the global `--scan-max-visit-ms` / `[trunking] scan_max_visit_ms`
outright, including a row `0`, which exempts that target while the global cap stays in force elsewhere; a target
without it inherits the global. Accepted values are `0` or `1000..3600000`, the same bounds as the CLI switch. Saving
configuration while a target is parked records the configured global, not the parked target's override.

`--squelch-db <dB>` is accepted on every target type as well. It sets the squelch while the target is
parked: whole dB from `-120` to `0`, the units of `[input] rtl_sql`, where `0` switches the squelch off for that
target and omitting the switch inherits the configured default. `--squelch <setting>` is the same option in the
squelch grammar: `off`, a level, on `nfm-conventional` and `am-conventional` targets `auto[+N]`, and on
`nfm-conventional` targets `noise[+N]`; an auto or noise squelch inherited by a digital target is off there, and a
noise squelch inherited by an `am-conventional` target runs as auto. Advancing to the next target, a failed retune that
rolls back to the original, and shutdown each restore the right value: the incoming target's own, the original
target's own, or the configured default. On an RTL-family input the threshold gates the demodulator; on a
`p25-trunk`, `dmr-trunk` or `nxdn*-trunk` target that includes the control channel, so a threshold above the control
channel's level makes the whole system look dead. With rigctl tuning a PCM, UDP or TCP audio source the value
cannot gate digital acquisition: it only gates the analog input monitor (`-8`, with audio output on) and the carrier
activity that monitor stamps, and scan start logs a warning naming each such digital target; an analog target's squelch
gates exactly its monitor and carrier, so it draws none. Terminal, Qt and Android show the target's threshold with the
configured default beside it; the squelch controls and Config->Save work on the configured default.

A row that names key material in `options` (`-b`, `-H`, `-1`, `-R`, `-K`, `-k`) may still fill the legacy key
columns for the other families; the merge rejects a column that duplicates an option. Optional header names,
including `options` and its `relevant_CLI_switches` alias, match ASCII case-insensitively.

### Frontend validation boundary

The facade reserved for future Qt target-CSV validation is `dsd_app_trunk_scan_validate_targets_csv` in
`app_control/trunk_scan_validate.h`. It calls the same parser as the engine and
always resets the owned target list, including parsed key material. It returns
zero on success and a target count; failed validation resets the count to zero.
Only the target CSV itself is parsed. Referenced channel/key CSVs and profiles
are not opened or checked for readability; startup can still fail on those files.
Qt must not include engine headers. The architecture checker rejects that include
at configure time as well as in `tools/check_arch_rules.sh`.

`dsd_app_trunk_scan_validate_bundle()`, which the library runs on an imported
targets list, goes further and dry-runs every file the list names, a channel
map's own companions included. One call checks each file once: rows naming the
same channel map or key list share its inspection and its dry run, with the same
results and the same first error.

The Qt/Android monitor labels the active target alongside its ordinal/count and hold state: the target's `label` when
it has one, else its saved-system or frequency-entry name, else for a target CSV its id. Internal entry UIDs are not
displayed: the generated target CSV gives each target the entry's name in its `label` column (an unnamed entry its
protocol and frequency, "P25 · 851.5 MHz", as the scan list shows it), and a call with no name of its own and its history
row read the entry's name through the app's own map of scan-list ids.

The UI clears live model caches when `trunk_scan_active_ordinal` changes. A quiet
new target must not inherit the old target's held sync indication. History keeps
calls across these boundaries.

### Qt and Android scan lists

Listen → **Scan lists** tab → **+ Add a scan list** → **Import target CSV** imports
a prepared target list, including
`examples/trunk_scan_targets.csv`. It is also available as **Trunk scan targets**
in the imported-files library. Choose the CSV and any requested companion files,
review the target preview, name the list, select its receiver settings, and Save.
The list's Play button starts the imported CSV directly. On Android a target CSV can
also come from another app: open it with **Open with** or **Share** → DSD-neo and
choose **Target CSV**, which opens the editor on a new list with those targets, as
Import target CSV does (`android/README.md` "Opening files from other apps").

The CSV stays authoritative. Its target IDs, order, columns and supported `options`
are preserved; the preview shows inherited timing, squelch and NFM or AM bandwidth separately from explicit values.
An explicit target option overrides the corresponding session default, and leaving
the target restores the baseline. For example, a target can use `--enc-follow`,
`--no-force-key`, or its own `--scan-max-visit-ms`. The manual editor's restriction
on saved-system Extra arguments does not apply to a CSV's validated scoped options.
A manual list refuses a saved system with Extra arguments, with one exception: an NFM or AM system
whose Extra arguments are only its own channel width (`--nfm-bandwidth-hz N` for NFM,
`--am-bandwidth-hz N` for AM), as **Save as system** from Signal search writes them. The list
scans that system at that width.
Imported targets are read-only in the editor; use **Update from file** in the
imports library to replace their contents.

Imports make a private, durable bundle of channel maps, band plans, key files,
scoped group/DMR mapping files, and any file dependencies within channel maps.
Desktop companions resolve relative to the source document using the usual path
rules. Android asks for missing documents explicitly, including the containing
map's name for nested references. Rewritten paths are relative to the stored
document, so moving or deleting the original documents does not break the list.
Target and channel-map documents are limited to 64 MiB; the engine's target and row limits
still apply. Keys and raw option cells are excluded from previews and metadata.

Import, Validate and Play check required companions using the backend loaders.
An invalid replacement leaves the previous bundle usable. Target CSV replacement
and removal require the decoder to be idle. Removing a scan list keeps its shared
imported asset; removing that asset makes referencing lists drafts until another
target CSV is selected. Imported counts come from the library and Monitor uses the
CSV's target ID. Existing manual lists keep their original behavior below.

On a computer the terminal program starts the same lists with `dsd-neo --systems` or
`dsd-neo --system "Name"`. They are made and edited in the desktop window.

Listen's **Scan lists** tab starts saved systems and bare frequencies as one
`--trunk-scan` session. Long-press a list to edit, reorder, enable or remove entries.
Saving a manual list checks the list, not the files its systems name: a list whose key
file the decoder refuses (a saved system's key CSV, or one its channel map names) is
saved as it is, and the scan refuses to start, naming the target.
The editor selects USB or RTL-TCP and one tuner configuration for the entire list.
System source, host, port, PPM, bandwidth and bias-tee settings are replaced by the
list's settings. While Settings → **Receiver** names an app receiver
([App receiver](../android/README.md#app-receiver)), it replaces the list's source,
serial, host, port, PPM, bias tee and Airspy settings in turn; the list's gain and
bandwidth stay. Entry gain overrides system gain; otherwise system gain overrides
the list's default. Zero dwell/hold, negative-one gain/bandwidth/bias-tee and blank
PPM/modulation inherit their corresponding defaults. Nonzero dwell/hold must be
250–600000 ms. Lists use the app's voice hang time, not per-system hang-time overrides;
Extra decoder arguments containing `-t` still take precedence. Voice/sync-loss hang time
is separate from idle dwell on every target and the activity hold on conventional targets.
The editor's Advanced section has **Voice only** and **Skip silent channels** checkboxes. Each list
stores its own, but they are session settings (`--scan-voice-only`, `--scan-skip-silent`): lists that differ cannot
scan together, Extra decoder arguments may not carry those switches, and a change applies at the next start. An
unchecked box starts the scan with `--no-scan-voice-only` or `--no-scan-skip-silent`, so a config file loaded with
`--config` in Extra decoder arguments cannot turn that setting on. The checkbox does not set how long the check
reads: Extra decoder arguments may carry `--scan-skip-silent-ms <ms>` (or `--scan-skip-silent-ms=<ms>`) for the
whole session, and the decoder checks its range. See [Skipping silent channels](#skipping-silent-channels) and
[Reading length (experts)](#reading-length-experts).
The editor does not model the per-visit cap: put `--scan-max-visit-ms <ms>` in Extra decoder
arguments to cap every target in the session, or import a target CSV whose `options`
cells cap individual targets. Per-target squelch is likewise CSV-only: import a target CSV
whose `options` cells carry `--squelch-db <dB>`, and so is an analog entry's own channel
width (`--nfm-bandwidth-hz`, `--am-bandwidth-hz`).
The older channel-scanning mode enabled with `-Y` instead uses `-t` as its dwell
timer, so changing the app default or a saved-system hang-time override also
changes that mode's rotation timing.

Lists persist in `scan_lists.json`, on a computer in the `library` folder that both programs use
([Your saved lists](config-system.md#your-saved-lists)). Lists and entries have stable UIDs; system entries
reference saved-system UIDs, so deleting or reordering a saved system cannot silently
select a different system. A missing referenced system prevents start. An entry's UID is
its target id in the generated CSV, so no two lists' entries share one: an entry that
carries a UID another list already holds (a hand-edited or older `scan_lists.json`) gets
a new UID when the lists load, the first list keeping the old one, and the repair is
saved at once. History rows logged before that repair under the UID the two entries
shared keep whatever name the app's map of scan-list ids gives them, since a history row
records no list (a decided limit). Frequency entries select, in the picker's order, P25, DMR,
NXDN96, NXDN48, dPMR, D-STAR, YSF (C4FM), M17 or TETRA DMO conventional decoding (issue
#890: `dpmr-conventional`, `dstar-conventional`, `ysf-conventional`, `m17-conventional`,
`tetra-dmo-conventional`), or an analog channel: **NFM (analog)** (`nfm-conventional`) or
**AM (analog)** (`am-conventional`).

Saved P25 (`-ft`, `-f1`, `-mq`, `-^`), DMR (`-fs`), NXDN48 (`-fi`) and NXDN96
(`-fn`) modes retain their trunked/conventional choice. `-mq` also selects CQPSK.
Saved analog systems (`-fA` NFM, `-fM` AM) become `nfm-conventional` and
`am-conventional` targets; a saved analog system marked trunked is refused, since
analog targets are conventional only. An analog entry holds on carrier: the editor
hides its modulation and decryption choices, and the generated target carries no
modulation, keys, key files or group file, including a saved analog system's. It
sets no tone filter either, so an NFM entry runs the configured one (`--tone-allow`,
`--tone-block`, `[analog] tone_filter`); a target CSV sets one per
`nfm-conventional` target in its `options` column.
RadioReference P25 imports (`-ft -^` and `-mq -^`) retain both their modulation
and their per-target preference for learned control-channel candidates. That
preference is restored to the configured default when leaving the target.
Saved dPMR (`-fm`), D-STAR (`-fd`), YSF (`-fy`), M17 (`-fz`) and TETRA (`-fT`) systems
become conventional targets of those types (a TETRA system scans as TETRA DMO); one
marked trunked is refused, since these targets are conventional only. Their class runs
its own modulation, so the editor hides the choice and none is written: a modulation
saved in such a system's Radio settings is refused, with the fix named. Keys follow what
each protocol can decrypt: dPMR takes its scrambler key (`-R`, direct or from a profile)
and refuses any other key, a key file or an algorithm fallback in its Force key setting
(privacy forcing passes); M17 uses the session's keys (set in the app's
decoder options) and refuses a saved system that sets its own; YSF, D-STAR and TETRA DMO
decrypt nothing, so the editor hides the decryption choice and their rows carry no keys.
Auto, `-Y`, ProVoice and EDACS are refused. Systems with extra options are
refused because those options cannot be scoped safely. Channel maps require a
trunked target; P25 band plans require a P25 trunked target.

A scan with a TETRA DMO target runs at one bandwidth for the whole session, every list
started together included: **App default** is then 72 kHz, the bandwidth TETRA decodes
at, and the editor's note says so. A list with its own bandwidth other than 72 kHz is
refused at start with the fix (set 72 kHz or App default), and the editor says so under
the Bandwidth choice. A TETRA DMO entry that is switched off is not scanned, so it does
not count. **Scan with other lists** judges each list with the ones already switched on,
so it does not offer a list the start would refuse for its bandwidth.

Every saved system takes only the keys its target type's options column takes, and any other
key setting is refused with the reason before the list is written. P25 takes Hytera / AES (32
or 64 hex digits) and RC4 / DES keys and key files, but no Basic Privacy key, scrambler or
Force key setting; NXDN48 and NXDN96 take Hytera / AES (64 hex digits), RC4 / DES and scrambler
keys, key files and privacy forcing, but no Basic Privacy key, DMR talkgroup key map or algorithm
fallback; DMR takes every key setting but a scrambler key.

Each system's group file becomes a scoped `-G` option. The list's group file is
only the fallback for entries without their own file. Key CSVs retain their
hex/decimal interpretation. Direct keys become scoped `-b`, `-H`, `-1` or `-R`
options, with `-4`/`-0` forcing when selected; the legacy `single_key_*` columns
are not used. Combining a direct key with a key CSV is refused. Source aliases
remain global: the list's source file wins, with a warning for differing system
source files.

The starter checks files and writes a private `<AppData>/scan_lists/<uid>/<name>.csv` using `QSaveFile` (the list's
name, made safe for a file name, so the decoder names the list after it: characters no file name can hold, a `$` and a
leading `~` become `_`, and a Windows device name such as `CON` or `CON.local` gets a `_` after it; a list over an imported target CSV gets a copy
there, with each side file it names rewritten relative to the copy's folder, and the imported file is never written;
when no copy can be made, the list runs from the imported file, the decoder names it after that file, and the log says
so with a `NOTICE: Scan list "<name>" runs from its imported file` line), then validates it through the app-control
facade, at the path the decoder will open and through the decoder's own opener, before asking the host to start. Missing/unreadable files, commas, double quotes, CR/LF in paths, duplicate
type/frequency pairs and empty enabled lists are refused.
Relative saved paths are resolved against the working directory before generating
the target CSV, preserving their standalone meaning. Preference extra options are token-screened against session/scan/decode overrides
and `--show-keys`. Runtime initialization failures use the host's existing failure
surface. Recency and `lastStartedKind=scan`/`lastStartedUid` are written only on
`sessionInitialized`, never merely because a start was queued.

Monitor displays `SCANNING · n/m`, then `HOLD` while held, then the target's name (with several lists, the list's
name last; see [Qt and Android several lists](#qt-and-android-several-lists)). Existing Hold/Avoid/Prev/Next/Clear
controls operate on these targets: Hold, Avoid, Prev and Next sit in the live strip under the hero (Hold shows a
hold as checked; Prev steps back one target and the scan carries on forward from there), and the avoided count with its
Clear is in the "Signal & site" readings. Target identity clears with the other live
metrics on lifecycle transitions. While the scan is paused (see [Runtime Behavior](#runtime-behavior)) the header reads
`SCAN PAUSED · 3 targets`, **Resume scan** takes the place of Hold, Avoid, Prev and Next, and Spectrum tunes as
Explore does until the resume. Spectrum **Go to** on a target's frequency, running or paused, moves the scan to that
target and holds it ([Typing a target's frequency](#runtime-behavior)); Hold shows that hold too, and releases it. In
Explore, a frequency that is a scan list's entry offers **Listen with its settings**, which starts that list held on
the entry (`--trunk-scan-hold`); see `android/README.md`.

Generated CSVs can contain direct keys and are owner-readable/writable only. They
are internal session inputs, not exports; removing a list removes its generated
CSV. Owned UTF-8 generator storage is erased on disposal. QString/QML copies of
keys cannot promise erasure and must never be displayed or included in diagnostics.

### Live decryption changes from Qt/Android

Scan entries may inherit a saved system's decryption profile, select a different
profile, or explicitly select no keys. Profile compatibility and all referenced
files are checked before the generated CSV becomes usable. Vendor keystream modes
are rejected because their state is outside the scoped key-set ownership contract.

The retained `DECRYPTION_APPLY` result distinguishes session-default changes from
active-target changes. A target request carries its stable ID, tuning generation
and key epoch. Stale requests are rejected. A successful target update survives
leaving and returning to that target; other targets and the global baseline retain
their own keys and DMR maps. Session defaults change beneath explicit target profiles.
These live changes do not rewrite the saved profile or alter talkgroup exclusions.
Legacy `-Y` rows support their configured per-row profiles; live target replacement
is exposed for the trunk-scan coordinator's stable target IDs only.

### Receive admission and names

Targets accept compatible slot/DCC/RAN/NAC filters and service-name rules in `options`; see
[CSV receive options](csv-formats.md#receive-filters-and-service-names). A target replaces each specified filter
kind or its naming table and otherwise inherits global `[receive]` defaults. Rejected traffic is muted and creates
no call events or recordings, and does not refresh activity holds. Control-channel acquisition remains possible;
voice grants lacking destination access-code evidence have a bounded acquisition window, and a new voice channel gets
a window of its own. A grant to a voice channel whose verified NAC or colour code the policy rejects is not followed
again: each trunking context remembers the code it last verified on up to 16 voice frequencies, judged by the policy
in force, so an edit that admits the code makes its grants followed again. Manual conventional-channel
hold keeps a rejected channel selected and muted. A restored target must validate its received identifier again.
Names reflect received services without changing the target ID or base channel label.

One row can carry several services that share a frequency. Name each one by the identifier that tells it apart, as
`value=Name` on the option for that identifier: `--dcc-name`, `--ran-name`, `--nac-name`, `--slot-name` or
`--tone-name` (CTCSS or DCS). Traffic no name matches keeps the row's own label:

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation,rtl_gain,keys_hex_csv,single_key_dec,single_key_hex,options,p25_bandplan_csv
Mall,dmr-conventional,464125000,,500,,,auto,,,,,--dcc-name 7=Hospital --dcc-name 14=Municipality,
20R Local,nfm-conventional,462675000,,500,500,,,,,,,--squelch noise+3 --nfm-bandwidth-hz 8000 --tone-allow 97.4/141.3 --tone-name '141.3=20R Traveler',
```

Here colour code 2 traffic shows as **Mall**, colour code 7 as **Hospital** and 14 as **Municipality**, and 20R Local
hears 97.4 Hz and 141.3 Hz, naming the 141.3 Hz traffic **20R Traveler**. The name appears in the call display, the
event history and the per-call recording's file name (`-P`, as an `_SVC_` component; an NFM call's name also carries its
frequency and tone, [CLI reference](cli.md)). Rdio-scanner exports of digital calls carry it as the talkgroup label. An
NFM call is exported under its frequency in kHz and labelled by the row's `id` instead, since the services on one
channel share its talkgroup (see [Analog calls in rdio-scanner](cli.md#analog-calls-in-rdio-scanner)). The CSV file
itself is never changed. Quote a name with spaces in single or double quotes.

Naming adds no separate wait and takes no time from a visit: the name is looked up from the identifier the call is
received with. A matching identifier must be validated during the reception (a verified colour code, RAN or NAC, a slot
two bursts proved, a locked CTCSS or DCS tone); otherwise the call keeps the target's label. Each visit proves its codes
again, so a short visit can hear a call without learning its identifier. Activity holds follow admitted traffic as
described above, for analog targets and the voice gate under their own rules.
