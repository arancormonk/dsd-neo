# CSV Input Formats

DSD-neo uses small, purpose-built CSV importers for trunking helpers (channel maps, group lists), source ID
labels, and key lists. These parsers are intentionally minimal and **not** full RFC 4180 CSV parsers.

If you want known-good starting points, see `examples/` in the repository.

DSD-neo also writes a few CSV files of its own; those follow standard CSV rules and are described last, in
[Files dsd-neo writes (not read back)](#files-dsd-neo-writes-not-read-back).

Group, source, key, and P25 band-plan CSVs consume each physical line in full. Lines over 998 content bytes
(excluding LF/CRLF) or containing NUL are skipped once, without interpreting their tails as extra rows.
The mapping importers (DMR TG-to-key and Vertex keystream) reject such data rows and retain the previous mapping.
Channel maps retain their support for longer rows with mode/key options; a NUL byte rejects the import.

## General Rules (Unless A Format Says Otherwise)

- The **first line is treated as a header and is ignored**. Keep the header line (it can be any text).
- Fields are split on literal commas (`,`). Quoting/escaping is **not supported**.
  - Do not include commas inside a field.
- Avoid blank lines and comment-only lines (they may be parsed as data).
- Extra columns after the required ones are ignored, except where a format names an optional column by header (such as
  a channel map's `name` or key columns). Use the rest for notes/labels.
- Imported text fields are copied into fixed-size runtime buffers. Keep short fields concise; long `mode` and `name`
  values are truncated in runtime display/policy state.

## Importing on a computer

`-C`, `-G`, `-k` and the other options read a file where it lies. The desktop window (**Settings → Imported files** and
the forms of a saved system) and the RadioReference import of the terminal program copy theirs into one `imports` folder
beside the default config file, which both programs use ([Your saved lists](config-system.md#your-saved-lists)). Change
an imported file with **Update from file** in the window, not in the folder. Key files there are not encrypted.

What follows about the app's **Settings → Imported files** holds for the desktop window too, but for what is said of
Android's storage and file picker.

## Importing on Android

The Android app does not take CLI flags directly. Import CSVs through the UI instead: **Settings → Imported files**
manages the library (import, update, remove), and the add/edit-system wizard's **Trunking data** panel assigns a
channel map, talkgroup list, key file, P25 band plan, or source ID list (**Radio IDs**, kind `src`) to a system.
Files are picked with the app's document picker (Android's file picker, or any installed app that can hand over a
document) and copied into app-private storage (`files/imports/`), so the original can live anywhere (Downloads, Drive,
…) and is not read again after import — use "Update from file" to pull in a changed original (a target list is updated
only while the decoder is stopped, because the running decoder uses it). A device with no file picker gets a message
saying so instead of a picker that never opens. The copy runs in the background while a sheet shows its name and
**Cancel**. A CSV can be up to 32 MiB, and a CSV with the files it names up to 64 MiB together (see [Scoped decryption
maps and companion files](#scoped-decryption-maps-and-companion-files)). Each import is validated immediately and the
row shows how many entries loaded ("412 talkgroups · 3 rows skipped"); a file whose rows all fail to parse is flagged
"No usable rows". A talkgroup list with a header and no rows is a list emptied on purpose, not a wrong file: its row
reads "Empty list", and it loads as an empty list. While a session is running, "Update from file" and
**Refresh from RadioReference** of a talkgroup list or channel map also send the new file to the session, which
reloads it if it is the file the session uses (the notice adds "sent to the running session"); a file the session
does not use is left alone. A refresh whose file changed while it was fetching (the session saved a talkgroup change
into it, say) leaves the file as it is and says so. No talkgroup list or channel map can be removed from Imports while
a session runs (a scan comes back to its other targets' lists, and the session writes its talkgroup list as it goes);
stop listening first. To change the files of a running session, open the monitor's session menu and choose
**Edit saved system**; saving applies the files that changed to the live session immediately, including clearing a
field to "None" — that unloads the channel map, talkgroup list, keys, or source ID list from the running session. A
talkgroup list chosen there (an imported file) whose rows all fail to load, or that cannot be read, is not loaded: the
session's list is cleared instead, so the previous system's talkgroups do not stay in use. A file outside the library
is sent to the decoder as it is; one the decoder refuses keeps the session's list. This action is available only for
a session this app instance started, which under Qt 6.11.3 is every session: a recreated Activity restarts the app and
ends the session (`android/README.md` "Known limits").

A CSV can also be opened from another app with **Open with** or **Share** → DSD-neo: the app asks what the file
contains (the same kinds as **Import file**, and decimal or hex for keys) and imports it into the library, or, for
**Target CSV**, starts a new scan list with it. Only files the other app labels `text/csv`,
`text/comma-separated-values` or `application/octet-stream` (and `text/plain` for Open with) list DSD-neo; see
`android/README.md` "Opening files from other apps" for this and the other limits.

Applying a channel map **replaces** the live one rather than merging into it, so anything the decoder learned on the
air is discarded along with the previous file's entries; a grant for a channel the new file omits stays unresolved
until the site announces it again.

The library validates against the kind you picked, by content rather than by file name. A channel map and a decimal key
file share the same `number,number` grammar and the header line is free text, so what separates them is the frequency
column: picking a key list as a channel map reports "No usable rows". Two files of the same kind are still
indistinguishable — nothing stops one site's map being picked for another. A group list (`id,mode,name`) and a
source ID list (`id,name`) are not distinguishable by content either; the library validates against the kind you
picked, so select **Radio IDs** for a source ID list.

A decimal or hex key file with rows none of which loads is not taken (it is "not a valid" key file), as a new file or
as the update of one the library holds, which then keeps its old copy; a header-only key file is taken, with no rows.

Programmatic validation uses the same dry-run parser: `dsd_csv_validate_*` in `<dsd-neo/core/csv_validate.h>` reports
accepted/skipped/total row counts without touching live decoder state. The key file validators keep reporting the
counts of a file with no usable row; `dsd_csv_admit_key_file()` judges a key file as the loaders take it, refusing one
with data rows none of which loads.

### Generated imports

The RadioReference import (`docs/radioreference-import.md`) writes into the same library through the same validator,
and its files are ordinary CSVs in the formats below — nothing reads them differently. Two things distinguish them:

- **Their header line names its origin.** `DEC,Mode,Name,Category,(generated from RadioReference)` for a group list; a
  trunked channel map gets `ChannelNumber(dec),frequency(Hz) (generated from RadioReference; do not delete this
  line)`. A **conventional** channel map's header differs —
  `ChannelNumber(dec),frequency(Hz),name,(generated from RadioReference; do not delete this line)` — because its
  third field is exactly `name`, which is what opts every row into the channel map's optional name column (see
  below); a trunked map has no per-channel name to offer, so its header stays two-field and the note stays free
  text. Headers are required: group categories and conventional channel names opt in through named columns,
  while deleting the header causes the parser to consume the first data row as the header.
- **Their library row records provenance**, so the file can be re-fetched later. In
  `files/imported_files.json` those rows carry five extra keys beyond the ordinary
  `name`/`path`/`type`/`importedAt`/`accepted`/`skipped`: `origin` (`"radioreference"`), `rrSid` (the RadioReference
  system ID), `rrSiteIds` (every selected site's RadioReference `siteId`, comma-joined in selection order — a
  Conventional Networked import selects several repeaters, and the RF site *number* cannot be used because a system
  numbers several sites the same), `rrKind` (`"group"` or `"chan"`), and `rrPartialEnc` (the "treat partly encrypted
  as encrypted" answer the import was given). A picked file has none of them, and a row missing any of them loads
  with it defaulted.

An import writes a channel map only for a system that needs one (never for TETRA, whose decoder learns the carriers
from the air), and a group list only when at least one talkgroup has an ID the protocol can carry (a TETRA group ID
is 24 bits, so 0 to 16777215). An import can therefore write no file at all.

## Channel Map CSV (`-C <file>` / `[trunking] chan_csv`)

Purpose: Map a trunking channel number to an RF frequency.

Required columns:

1. `channel_number` (`0 <= channel_number < 65535`), in any of three spellings:
   - decimal: `10822`
   - hex with a `0x` prefix: `0x2A46` (what the P25 event history prints as `Active Ch: 2A46`)
   - `<iden>-<chan>`: `2-2630` (identifier `0..15`, dash, decimal channel `0..4095`; the form DSDPlus uses and the
     one printed in parentheses after every P25 channel in this program's event history)
2. `frequency_hz` (integer Hz)

Optional column:

3. `name` (free text) - a label for the channel, shown while you listen to it.

Notes:

- `frequency_hz` is parsed as an integer (no `K/M/G` suffixes).
- `frequency_hz` must be between 100000 (100 kHz) and 2147483647 (about 2.147 GHz) on every platform — the highest
  frequency a trunk channel is stored and tuned at, far above any trunking band. A row outside it (including `0`) is
  skipped with a warning, and its slot in the LCN list below is left at 0 so later rows keep their LCN numbers. This is
  what tells a channel map apart from a decimal key list, which has the same `number,number` shape.
- DMR Tier III: a row resolves a logical channel grant wherever the grant is heard, on the control channel or on a
  voice channel (a hold or preemption candidate, or a grant for the slot being followed). Only a frequency the decoder
  learned itself away from the control channel, and has not yet confirmed there, is not acted on off the control
  channel.
- Optional headers after the two required columns are matched case-insensitively, with surrounding whitespace
  trimmed: `name`, `mode`, `keys_hex_csv`, `keys_dec_csv`, `single_key_hex`, `single_key_dec`, and `options` (`relevant_CLI_switches`). They may appear in
  any order, including after column 16. Unrecognized columns are ignored. The first `name` column wins; duplicate
  `mode`, key, or `options` headers reject the file, including `options` repeated through its
  `relevant_CLI_switches` alias. This preserves legacy free-text note columns, including notes with commas.
- Channel-map headers and data rows are read in full up to 1 MiB (including the line ending and terminating NUL).
  Longer rows reject the import with an error; they are never split into additional channels.
- `mode` accepts `p25`, `dmr`, `nxdn96`, `nxdn48`, `dpmr`, `dstar`, `ysf`, `m17`, `tetra-dmo` (TETRA Direct Mode, the
  TETRA decoder on one simplex channel), `nfm` (analog narrowband FM) and `am` (analog AM), case-insensitively and
  trimmed. Empty or missing values inherit the configured global decoder
  settings. Invalid nonempty values reject the import with file and row diagnostics, including on rows whose channel
  number is invalid; the diagnostic lists the accepted modes. There are no aliases: `fm`, `analog`, `wfm`, `nbfm` and
  `fm-conventional` are rejected with the hint `use nfm`.
- An `nfm` row runs the analog FM monitor (the `-fA` receive path) while it is on air, and an `am` row the AM monitor
  (the `-fM` receive path, its envelope detector), on a digital session too, and the scanner puts the configured
  decoder back when it moves on. Their activity is carrier, not a decoded frame: see [Analog rows](#analog-rows)
  below. Key columns (`keys_hex_csv`, `keys_dec_csv`, `single_key_hex`, `single_key_dec`) on an `nfm` or `am` row
  reject the import, since an analog row decrypts nothing.
- Under `-Y`, a declared mode selects its decoder class even when the global preset excludes it. P25 enables both
  phases and excludes DMR and X2-TDMA. Fully declared mixed lists work without `-fa`; untyped lists retain their
  existing behavior. The initial input uses global settings until the first scheduled row entry, so what the session's
  decoder receives on the opening frequency (`-fa` decoding a call there, say) keeps the scan from its first row while
  it lasts, without that row's keys and options. An analog session (`-fA`, `-fM`) is the exception: a carrier there
  does not hold a list with a digital row the scan can reach, which enters its first row `-t` after the start. A row's
  own receive filters and service names, like its mode, apply from then on, while the global ones apply from startup.
  Explicit global modulation locks remain effective. Manual `L` and `J` steps and avoid/advance use the same row-entry
  rules and visit same-frequency rows with different metadata. Zero-frequency placeholders change neither the mode nor
  keys.
  An NXDN48 row needs only `mode=nxdn48`, not an outer `-fi` or a decoder switch in `options`. Audio keeps the
  startup output layout; mono voice is duplicated into both channels when that layout is stereo.
- Modes are stored by scan-list slot: duplicate channel numbers and repeated frequencies remain distinct rows.
  Trunk-scan target `type` is authoritative; `mode` values inside a target's `chan_csv` are validated and discarded.
- A `name` is trimmed of surrounding whitespace, capped at 63 bytes (never splitting a UTF-8 character), and must not
  contain a comma. It is stored per row of the LCN list below, so a row whose frequency was skipped keeps its name and
  the rest stay aligned. A row whose *channel number* does not parse is different: it takes no LCN slot at all, so it
  stores no name either.
- A row skipped for an unusable frequency keeps its name in the file's numbering but is never shown, because the
  scanner parks on the frequency it is already on rather than tuning such a row.
- Two optional columns carry per-row key files for the `-Y` scanner: `keys_hex_csv` (loaded like `-K`) and
  `keys_dec_csv` (loaded like `-k`). They opt in by header name at any column position past the frequency (like
  `name`, matched case-insensitively); a duplicated key header rejects the file. A row may fill both columns;
  they load into one per-row key set.
- Each key cell names a key file path, resolved relative to the channel map. Blank cells store nothing, and a row
  whose channel number does not parse takes no slot and stores nothing. A file-only key path on such a row is not
  opened. Paths cannot contain commas: the splitter does no quote handling.
- `single_key_dec` embeds the `-b` Motorola Basic Privacy key number directly in a row. It accepts unsigned decimal
  `0..255`. `single_key_hex` embeds the `-H` key: an optional leading `0x`, embedded ASCII whitespace, and exactly
  10, 32, or 64 hexadecimal digits are accepted. Both direct columns may be filled together. They are also matched
  case-insensitively at any position past the frequency.
- A row must choose one source family: any nonblank `single_key_dec`/`single_key_hex` value together with a nonblank
  `keys_dec_csv`/`keys_hex_csv` path rejects the import. This source conflict and direct-key syntax are validated even
  when the channel number does not parse, although that row still takes no slot. Blank direct cells are absent; an
  explicit decimal `0` or an all-zero hex key is present. A direct-key row installs a complete replacement key set,
  so scalar key families not supplied by that row and all file-backed keyring entries are cleared while it is active.
- Row keys take effect only under `-Y`: hopping onto a keyed row installs its set, hopping back onto an unkeyed
  row restores the global keys. Under plain trunking `-C` they are stored but never applied (one warning); under
  trunk-scan per-target `chan_csv` they are discarded, like `name`.
- A frequency typed by hand (the terminal's `=`, Qt/Android **Go to**, the API's `rtl_set_freq`) that is exactly a row's
  `frequency_hz` while `-Y` runs or is paused takes that row (issue #644): its `mode`, `options`, keys and `name` apply
  as on any visit, and the scan holds there (see [Trunking & Scanning](cli.md#trunking--scanning)). Any other typed
  frequency, and one on a row that is avoided or whose width the input cannot take, pauses the scan and runs with the
  configured decoder, options and global keys. A spectrum tap or drag never takes a row's settings.
- Validation opens key files and validates direct values, so an unloadable path or malformed direct key fails the
  import. Diagnostics name the field but never repeat a direct key value. The Qt/Android picker flow supports direct
  values, which travel inside the copied channel map, and copies the per-row key files a row names along with it (see
  [Scoped decryption maps and companion files](#scoped-decryption-maps-and-companion-files)).
- Where a name shows: the end of the `-Y` conventional scanner's **Scan Mode** row, a `Channel:` line at the top of
  the Call Info panel, and as a prefix on the event history rows recorded while that channel is tuned. Encrypted
  traffic that reports no talkgroup still says which channel it was heard on. While a `--trunk-scan` target is on
  air its id is the label instead, and the Scan Mode row shows no name. Traffic a service name labels
  (`--dcc-name` and the other [naming options](cli.md#receive-filters-and-service-names)) carries that name in the
  event-row prefix instead; the `Channel:` line still names the row.
- Every column is positional, so an empty middle field is an empty frequency: `1,,851000000` is a row with no
  frequency and is skipped, not a channel at 851 MHz.
- **P25 keys.** A P25 channel is a 16-bit number: the 4-bit band-plan identifier in the top nibble and the 12-bit
  channel in the rest, `(iden << 12) | chan`. `2A46` hex, `2-2630`, and `10822` are the same channel. A row whose
  key is a valid spelling but cannot be a channel (`16-0`, `2-4096`, `15-4095` = the `65535` sentinel) is skipped
  like an unparsable one. Sites that broadcast their band plan (`IDEN_UP`) purge the map entries of a band the
  moment the plan arrives; a map is the workaround for sites that never do, and a [P25 band plan CSV](#p25-band-plan-csv---p25-bandplan-file--trunking-p25_bandplan_csv)
  replaces it with one row per identifier.
- In a trunked single-system session the rows are also the control-channel hunt list, in file order: a session whose
  start frequency carries no control channel searches them
  ([Startup control-channel hunt](cli.md#startup-control-channel-hunt)).
- For EDACS-style workflows, DSD-neo also records the `frequency_hz` values in **row order** as an LCN frequency list,
  so keep rows in the LCN order you want. An imported LCN list has no length limit; it is bounded only by memory.
  Site broadcasts never write into an imported list or shorten it - the list is positional, so a skipped row's 0
  holds that LCN's place, also when an EDACS site names that LCN as its control channel (the frequency it is heard on
  is recorded there only with no list imported). Under `-T` that control channel is still learned from the frequency
  it is heard on, so the returns to it work while the list keeps its 0; on audio input with a rigctl peer that
  frequency is asked of the peer when the site first names the LCN after DSD-neo moved the receiver, or names another
  one, so a retune made on the peer itself is noticed once the site names another site ID, system or LCN. Frequencies
  learned from site broadcasts (with no list imported) are capped at 26, and a `-Y` scan never steps to them. For
  EDACS they last while DSD-neo stays with the site: following its calls and returning to its control channel keep
  them, any other move of the receiver, or another site or system naming itself, drops them, and each is learned again
  when a site names it as its control channel.
- **DMR Tier III keys.** A Tier III row is keyed by the decimal channel number (LPCN) a grant names, `1..4094`; a
  row keyed `0` seeds the control-channel hunt and names no channel a grant uses. See [DMR Tier III](#dmr-tier-iii)
  below.

Example (a Connect Plus map, as in `examples/connect_plus_chan.csv`):

```csv
ChannelNumber(dec),frequency(Hz),note
999,862093750,default cc
1,863093750
2,862093750
```

The `999` row seeds the control channel at the front of the hunt list. That works for Connect Plus, whose channel
numbers never reach 999. On DMR Tier III, 999 is a real channel number, so a grant to channel 999 would tune the
control channel: seed it under key `0` instead. A key `0` row takes its place in the list and names no channel a DMR
grant can use. It does fill channel `0` of the shared map, so in one session that decodes both DMR and P25, a P25
grant for channel `0` can resolve to that row until the site's band plan arrives; trunk-scan targets keep their own
channel `0`.

```csv
ChannelNumber(dec),frequency(Hz),note
0,451112500,default cc
5,451012500
7,451312500
```

Example with names (`examples/conventional_scan_named.csv`):

```csv
channel,frequency_hz,name
1,462562500,GMRS 1
2,462587500,GMRS 2
```

Example with file-backed and direct per-row keys (`examples/conventional_scan_keyed.csv`):

```csv
channel,frequency_hz,name,keys_hex_csv,keys_dec_csv,single_key_dec,single_key_hex
1,462562500,System A,multi_key_hex.csv,,,
2,462587500,System B,,multi_key.csv,,
3,462612500,Shared,,,1,0000001F00
```

Example mixing analog AM, analog NFM and digital rows (`examples/conventional_scan_analog.csv` is a runnable copy;
`examples/conventional_scan_modes.csv` carries every mode):

```csv
channel,frequency_hz,name,mode,options
1,118300000,Tower AM 8.33 kHz,am,--am-bandwidth-hz 8333 --squelch-db -55
2,121500000,Guard AM default width,am,--squelch-db -60 --scan-max-visit-ms 30000
3,154430000,Fire dispatch NFM 12.5 kHz,nfm,--nfm-bandwidth-hz 12500 --squelch-db -60
4,155475000,Mutual aid NFM auto squelch,nfm,--squelch auto
5,461000000,DMR repeater,dmr,--scan-max-visit-ms 20000
6,851012500,P25 conventional,p25,--squelch-db -55
7,150000000,Inherit configured decoder,,
8,453212500,Public works NFM noise squelch,nfm,--nfm-bandwidth-hz 12500 --squelch noise+12
```

### DMR Tier III

A Tier III row is keyed by the channel number a grant names: the logical physical channel number (LPCN), in decimal,
`1..4094`. It is the number dsd-neo shows for Tier III everywhere (the event history, the terminal's Channels panel,
the app's Channels sheet); Tier III numbers are never shown in hex.

- **Lists that count timeslots.** DSD+ and some RadioReference sites give each timeslot its own number
  (`2 x channel + slot`). Convert such a number `N` to `floor((N - 1) / 2)`: `603` and `604` are both channel `301`.
  If the channel numbers dsd-neo shows are about half of the ones in your list, your list counts timeslots. See
  [DMR Tier III channel maps](radioreference-import.md#dmr-tier-iii-channel-maps) for RadioReference's Ch ID.
- **Key `0` rows seed the hunt.** Channel `0` is the null channel, which no grant names. A row keyed `0` puts its
  frequency in the control-channel hunt list, in file order; that is how a control channel frequency is given. It
  also fills channel `0` of the shared map, which only matters when one session decodes both DMR and P25 (see the
  Connect Plus note above). Do not seed it under `999` as Connect Plus maps do: on Tier III, 999 is a real channel.
- **What dsd-neo learns by itself.** Frequencies the site sends over the air, from messages that passed their check:
  a grant that carries its own frequency (an absolute grant), the channel frequency announcement (C_BCAST
  Chan_Freq), and the control channel an absolute announcement (Ann_WD_TSCC) or move (C_MOVE, P_CLEAR) names. A
  learned frequency fills a row the map leaves empty or replaces an earlier learned one; it never replaces a row from
  your file or one you entered. A neighbour site's frequencies (Vote_Now, Adjacent_Site) only fill empty rows. The
  learned rows are dropped when the receiver moves to another network; the rows from your file stay.
- **What needs entering.** Many sites send only a channel number in their grants and never that channel's
  frequency. dsd-neo cannot follow calls on such a channel until it has a frequency: give it in the channel map, in
  the `--dmr-chan-overrides` file below, or in the app's Channels sheet. Each one is logged once (`DMR Tier III:
  channel 12 has no frequency; dsd-neo cannot retune to its calls`), the terminal's Channels panel lists it, the app
  shows a NO FREQ count, and the summary at exit lists them all. `(unchecked)` marks a channel only grants that `-F`
  accepted as RAS named.

#### Your channels file (`--dmr-chan-overrides <file>`)

Your own Tier III channels. DMR Tier III uses them in place of the channel map's rows for those channels; the channel
map itself is not changed, so P25, NXDN and the other trunking protocols, which share its channel numbers, never see
them.

1. `lpcn` (decimal, `1..4094`): the channel number dsd-neo shows.
2. `frequency_hz` (decimal Hz, `100000..2147483647`), or `0` to hide the channel: its calls are not followed, and it
   is not reported as missing.

```csv
lpcn,frequency_hz
12,451012500
40,451137500
41,0
```

- A first line that does not start with a number is a header. Blank lines are skipped.
- A row with another shape or a number out of range is skipped with a warning, as `-C` skips its rows. A channel
  given twice keeps its later row.
- At most 256 channels; a row naming one more is skipped with a warning.
- The rows are applied before the first frame and stay in force when the map is imported again, reloaded, cleared or
  refreshed from RadioReference. Nothing heard over the air replaces them. Take a row out and, from the next start,
  the channel's frequency from the map or the air is used again; Remove in the app does the same at once.
- dsd-neo never writes the file and never changes the channel map file. The Android app writes one into its private
  folder for each start of a saved system that has channels of yours.
- Applied only when the session decodes DMR frames and runs no trunk scan, judged after the config file (its
  `[mode] decode`), `--profile` and the command line. MBE playback (`-r`), M17 encoding and the M17 UDP/IP decoder
  (`-fU`) decode no frames. Any other session starts without it, logs one notice
  (`DMR Tier III channels in <file> not applied: ...`) and never opens the file, so a missing file does not stop it.
  A session that applies it stops at start when the file is missing or cannot be read. There is no INI key.

### Scoped row options

Channel maps and trunk-scan targets accept an optional `options` column. `relevant_CLI_switches` is an alias;
headers match case-insensitively and naming both rejects the file. Combine `mode` and `options` in the same map
(`examples/conventional_scan_options.csv`); run it with `-Y -C examples/conventional_scan_options.csv`.

Options are parsed once when the list is loaded. They are a restricted argument list, with the following switches:

| Switch | Meaning and accepted modes |
| --- | --- |
| `-b <decimal>` | Motorola BP number, `0..255`; DMR. |
| `-H <hex>` | Hytera/AES key; DMR accepts 10/32/64 digits, P25 32/64, NXDN 64. |
| `-1 <hex>` | Direct RC4/DES key, 1..16 digits; DMR/P25/NXDN. |
| `-R <decimal>` | Direct scrambler key, `0..32767`; NXDN/dPMR. |
| `-k <file>`, `-K <file>` | Decimal/hex key files; DMR/P25/NXDN. |
| `-G <file>` | Group names and policy for this row or system; digital modes (an analog row rejects it). |
| `-4` | Force loaded privacy keys over signalling; DMR/NXDN. |
| `-0`, `--dmr-force-algid <hex>` | DMR algorithm fallback when identifiers are missing. `-0` means ALGID `21`. |
| `-F` | Relax CRC checks; DMR/P25/M17. |
| `-^` | Prefer learned P25 control-channel candidates for this target; P25. Restores the configured default on target exit. |
| `--strict-crc` | Restore strict CRC checks; every digital mode, including inherited mode. |
| `--no-force-key` | Disable privacy forcing and algorithm fallback for this row; digital modes. |
| `-e`, `--no-data-calls` | Enable/disable data-call tuning and conventional data-header holds; all digital modes. |
| `--enc-lockout`, `--enc-follow` | Disable/enable encrypted-call following; all digital modes. |
| `--scan-voice-only`, `--no-scan-voice-only` | Enable/disable the conventional voice gate; digital modes (an analog row holds on carrier instead). |
| `--scan-voice-qualify-ms`, `--scan-voice-hold-ms` | Conventional voice-gate intervals, `100..600000` milliseconds; digital modes. |
| `--scan-max-visit-ms <ms>` | Maximum time on this row or target per visit; `0` disables the cap for it, otherwise `1000..3600000` milliseconds. All modes, and every trunk-target type. |
| `--squelch-db <dB>` | This row's or target's squelch threshold, in whole dB from `-120` to `0`, the same units as `[input] rtl_sql` and the `sql` field of `-i rtl:`; `0` switches the squelch off for this row alone. All modes, and every trunk-target type. |
| `--squelch <setting>` | The same option in the squelch grammar: `off`, whole dB from `-120` to `0`, `auto[+N]`, the [auto squelch](cli.md#auto-squelch---squelch-auto) N dB (3 to 30, default 10) over the noise floor learned on this channel, or `noise[+N]`, the [noise squelch](cli.md#noise-squelch---squelch-noise) opening at N dB (3 to 30, default 10) of FM quieting. Levels and `off` on every row and trunk-target type; `auto` on `nfm` and `am` rows and `nfm-conventional` and `am-conventional` targets only; `noise` on `nfm` rows and `nfm-conventional` targets only. A row names one of `--squelch` and `--squelch-db`. |
| `--nfm-bandwidth-hz <Hz>` | This analog row's or target's NFM channel width, whole Hz from `8000` to `25000` (for example `12500`). `nfm` rows and `nfm-conventional` targets only; a digital or blank row is told it `needs mode nfm`, and an `am` row refuses it as `not supported for this mode/target`. |
| `--am-bandwidth-hz <Hz>` | This analog row's or target's AM channel width, whole Hz from `5000` to `20000` (for example `8333` for 8.33 kHz airband spacing). `am` rows and `am-conventional` targets only; a digital or blank row is told it `needs mode am`, and an `nfm` row refuses it as `not supported for this mode/target`. A row carries one width. |
| `--tone-allow <list>`, `--tone-block <list>`, `--no-tone-filter` | This analog row's or target's CTCSS/DCS receive policy (see [Analog rows](#analog-rows)): hear only traffic carrying a listed tone or code, mute it, or no filter on this row whatever is configured. `<list>` is supported CTCSS tones and DCS codes separated by `/`, such as `67.0/100.0/D023N`. One option in three spellings, so a row names one of them once. `nfm` rows and `nfm-conventional` targets only; a digital or blank row is told it `needs mode nfm`, and an `am` row refuses it as `not supported for this mode/target`. |

Protocol-specific options require a declared `mode`; trunk targets use their `type`. A channel map whose rows carry
`options` but no `mode` still runs through the typed scanner (blank rows inherit the configured decoder), since the
legacy `-Y` scanner applies row keys but not row options, so a legacy list always uses the global
`--scan-max-visit-ms`. Trunk-system targets reject voice-gate options: their existing `dwell_ms` and
`activity_hold_ms` columns retain their roles, while a conventional target's voice-gate intervals replace those two
columns while the gate is on (see `docs/trunk-scan.md`). `--scan-max-visit-ms` is the one scan-timing switch
trunk-system targets do accept, since the per-visit cap applies to every target type. Input/output, frontend
selection, decoder flags and scanner-wide `-t` are not accepted in `options`.

`--squelch-db` (or `--squelch`) sets the channel squelch while the row or target is on air and restores the
configured default when the scanner moves on or stops. A row that omits it inherits the default (`--squelch`,
`[input] rtl_sql`, the `sql` field of `-i rtl:...`, or whatever the squelch control last set, an auto squelch
included); `0` or `off` switches the squelch off for that row only; any other value is a threshold in dB.
Positive numbers (the legacy linear form some CLI inputs accept), values below `-120` and fractional dB are rejected
with a row diagnostic, and so is `auto` on a digital or blank row: a digital channel runs no auto squelch, so an
inherited one is off there. On an RTL-SDR, rtl_tcp, SoapySDR or Airspy input the threshold
gates the demodulator, so a row set well above its signal level decodes nothing: on a trunk-system target it gates
the control channel too, and a high threshold there makes the whole system look dead. On any other input (rigctl
tuning a PCM, UDP or TCP audio source) there is no demodulator for it to gate, so it cannot gate digital
acquisition: it only gates the analog input monitor (`-8`, with audio output on) and the carrier activity that
monitor stamps, and scan start logs one warning per affected digital row or target. On an analog row that monitor
and its carrier are exactly what the squelch is for, so an analog row draws no such warning. Frontends show
the value in force first and, while a row overrides it, the configured default beside it
(`SQL: -60.0 dB (row; default -80.0 dB)`, `SQL: auto +6 dB (floor -81.0 dB; row; default -60.0 dB)`); the Qt/Android
channel-map review and target preview list each row's squelch, or `inherit`. The squelch controls and Config->Save work
on the configured default, never the row's value; a squelch edit made while a row overrides it says so.

While a scan runs, a row's `--squelch-db`, its channel width and its tone policy (and a trunk-scan target's `rtl_gain`)
can be changed for the rest of the session from the frontends' "this channel" editors, or made to follow the configured
default whatever the row says; the file is never written, and Config->Save never saves such an edit. See [Live
per-channel edits](trunk-scan.md#runtime-behavior).

### Receive filters and service names

The `options` cell accepts the receive switches in [CLI receive filters](cli.md#receive-filters-and-service-names).
`--slot-*` and slot names apply to `dmr` and `p25` rows (P25 FDMA remains unaffected); `--dcc-*` and DCC names
to `dmr`; `--ran-*` and RAN names to `nxdn48`/`nxdn96`; `--nac-*` and NAC names to `p25`; tone names to `nfm`.
The corresponding conventional and trunked target types use the same compatibility checks. An incompatible
switch is refused with its option name and an explanation. `--no-service-names` explicitly clears a table.

Allow and block may coexist for one kind. The first switch for that kind replaces its complete inherited
filter. A naming option replaces the complete inherited naming table, with subsequent naming options adding
rules. Unmentioned filters and names inherit defaults, which return when the row is left. Use `/`, never a
comma, inside a list. Quotes group an option's argument; they do not permit commas in service names. A receive list
cut by a comma is refused when its rest lies past the header's last column, or is a `/` run (`7/9`) or a value followed
by another row option (`7 --slot-block 2`); a lone number in the next column is that column's own (an `rtl_gain` of
`7` after `--dcc-allow 4`).

```csv
Channel,Frequency,Name,Mode,Options
1,461000000,Shared repeater,dmr,--dcc-allow 4/7 --dcc-block 4 --dcc-name '7=Hospital'
2,851375000,P25 channel,p25,--nac-allow 293/A12 --slot-block 2 --nac-name '293=Public works'
3,154430000,County repeater,nfm,--tone-name '141.3=20R Traveler'
```

A spreadsheet that saves an `options` cell holding a double quote wraps the cell in double quotes and doubles each
quote inside it: `"--dcc-name ""7=St Mary's"""`. Channel maps and trunk-scan targets read such a cell as the spreadsheet
meant it, `--dcc-name "7=St Mary's"`, and a backup or bundle import that rewrites a companion path in it keeps that
quoting. A cell is read this way only when every quote inside it is doubled and it does not already parse as written,
so a cell that loaded before keeps its meaning.

Import previews summarize the row's filters and naming-rule count. Live **This channel** edits are session-only;
**Use default** inherits the configured value and **List value** restores the imported row. These edits never
rewrite the imported CSV or change a permanent target ID.

### Simplex digital rows and keys

The key switches follow each mode's key matrix (issue #890), on `-Y` rows and trunk-scan targets alike:

- `ysf`, `dstar` and `tetra-dmo` rows (and `ysf-conventional`, `dstar-conventional`, `tetra-dmo-conventional`
  targets) take no key setting at all: these modes are not decrypted.
- `m17` rows (and `m17-conventional` targets) take no key setting of their own: the session's keys apply.
- `dpmr` rows (and `dpmr-conventional` targets) take only `-R` (a scrambler key, 0 to 32767), `-4`, `--no-force-key`,
  `--key-profile-ref` and `--no-decryption-keys`.

Every other key or forcing switch, and every legacy key column (`keys_hex_csv`, `keys_dec_csv`, `single_key_hex`,
`single_key_dec`), is refused on those rows, the switch named with why (`-R: a tetra-dmo row or target takes no key
setting: it decrypts nothing`), a key column without echoing the cell.

### Analog rows

`nfm` and `am` channel-map rows and `nfm-conventional` and `am-conventional` trunk-scan targets accept only the options
that mean something for an analog channel: `--scan-max-visit-ms`, `--squelch-db` or `--squelch` (an auto squelch
included), the width option of their own kind, `--nfm-bandwidth-hz` on NFM and `--am-bandwidth-hz` on AM,
`--no-service-names`, and on NFM the tone policy (`--tone-allow`, `--tone-block`, `--no-tone-filter`) and tone names
(`--tone-name`, CTCSS or DCS). Key switches (`-b`, `-H`, `-1`, `-R`, `-k`, `-K`, `--dmr-tg-key-csv`,
`--dmr-tg-key-clear`, `--no-decryption-keys`, `--key-profile-ref`), forcing (`-4`, `-0`, `--dmr-force-algid`,
`--no-force-key`), CRC policy (`-F`, `--strict-crc`), `-^`, `-G`, data- and encrypted-call policy (`-e`,
`--no-data-calls`, `--enc-*`) and the voice-gate switches describe digital frames an analog channel never carries, and
are rejected with `not supported for this mode/target`.

`--nfm-bandwidth-hz` and `--am-bandwidth-hz` are the full RF channel width the analog channel filter protects while the
row is on air (the same contracts as the receiver's NFM and AM widths); a row without one uses the configured width of
its kind (NFM 16 kHz, AM 6 kHz by default; on audio input with a rigctl peer an unset NFM width asks for `-B`, below).
The width is applied when the row is tuned and restored when the scanner moves on, and Config->Save never writes it (nor
the row's analog class) as a default. The Qt/Android channel-map review and target preview list it
(`NFM bandwidth: 12.5 kHz`, `AM bandwidth: 8.333 kHz`), or `inherit` on an analog row without one. The status line shows
it with the configured width it overrides, `Analog: NFM 12.5 kHz (row; default 16 kHz)` or `Analog: AM 8.333 kHz (row;
default 6 kHz)`, and the width controls of that kind (the terminal rows, the Radio sheet, and on audio input with a
rigctl peer the Passband sheet) keep editing the configured width: while the row is on air the edit waits for it to
leave, and the message says the channel overrides it. An edit of the other kind's width is not shadowed: an AM width
edit under an `nfm` row, or an NFM width edit under an `am` row, is the configured width's at once. A width the running
DSP rate cannot filter (the channel filter needs `width / 2 + 600 Hz` within 0.45 of the DSP rate: at a 24 kHz DSP
bandwidth the widest is 20.4 kHz, at 16 kHz 13.2 kHz) is named with the fix (the DSP bandwidths that fit) in
the log and on the status line when the scan starts, against the rate the running stream publishes, and again whenever
that rate changes. A channel map imported while DSD-neo runs (the terminal menu, Qt, Android) is held to the DSP rate
known then: the running stream's, or on a radio input (RTL-SDR, rtl_tcp, SoapySDR or Airspy) with no stream running
the one its DSP bandwidth sets. The map still loads, since the DSP bandwidth that fits it can be set afterwards, and the
import message names the first row that rate cannot run and how many more there are. An I/Q replay's rate is known only
once its stream runs, so its rows are held to it at scan start; the Qt/Android review before an import, like a
trunk-scan list's preview, checks the width's range only. A row the rate cannot filter is skipped at every visit rather
than received without its filter, and so is every row with a width of its own while `DSD_NEO_CHANNEL_LPF=0` turns off
the channel filter each explicit width needs. A row without a width of its own is held to the rate with the configured
width of its kind it runs, and is named again whenever that configured width changes; the AM default always runs its
channel filter, so an `am` row on it is held like an explicit width. While the scan has such a row, the configured width
of its kind is in use on any session, as under `-fA` or `-fM`: a width edit or a loaded config that sets a width the DSP
rate cannot filter, and a DSP bandwidth or an input switch that would open a radio at a rate that cannot filter the
configured width, is refused, whichever row is on air. While a row with its own width is on air, a DSP bandwidth that
cannot filter the width is refused rather than reopening the stream on it, from the DSP bandwidth control, Input >
Switch source and a loaded config alike.

On audio input (rigctl tuning a PCM, UDP or TCP source) the rigctl peer demodulates, so each row's tune asks it for the
row's demodulator and passband before the frequency: an `am` row sends `M AM <width>` with the AM width it runs (its
own, else the configured one), and an `nfm` row sends `M NFM <width>` (`M FM <width>` to a peer that refuses the `NFM`
token) with its own width, else, as a row without a mode of its own does under `-fA`, with the configured NFM width when
one is set (issue #621). A peer that refuses either skips the row, as any row it cannot tune. SDR++ and GQRX take a
passband of `0` as "leave it unchanged", and SDR++ keeps each passband it is sent, even across restarts, so before a row
first changes the peer's AM or FM passband DSD-neo asks the peer what it runs (`m`; a peer on the other demodulator is
first switched to this one at passband `0`, which keeps its own, and asked again). Every other row asks for `-B` (a
digital row, or under `-fA` a row without a width, where `-B` stands in for the unset NFM width): on audio input that
too is a passband DSD-neo sets on the peer, the one the row is heard through, so the peer's own is read first and kept
for the later return (issue #621). Without `-B`, where an earlier row changed the peer, such a row asks for FM at the
passband it read, which returns the peer to FM at its own passband; that request is best-effort, except that a peer
still on an `am` row's AM that
refuses it skips the row, since the row would be heard through AM, as does one that may be on AM because the reply to a
request for AM was lost. A row's tune that fails after the peer took the row's demodulator or passband (its frequency
refused, say) asks the peer for what it ran before, or for the passband it read where DSD-neo had set none, so the row
still on air is not heard through the other demodulator or the failed row's passband. Leaving `-Y` (the scanner toggled
off, a map imported or cleared, shutdown) puts back the AM passband an `am` row changed, then asks the peer once more
for what the session runs (under `-fA` its configured NFM width, else `-B`, a passband DSD-neo sets, so the reading of
the peer's own passband stays for the session's later return to it), so it is left on neither an am row's demodulator
nor a row's passband. An untyped list's step asks for that same passband of the session, and a peer that refuses the
configured NFM width there abandons the step, as a refused `-B` always did; where the session runs the peer's own
passband (`-B` 0, or `-fA` with neither a width nor `-B`), the step asks for FM at it, best-effort, which undoes a
passband DSD-neo set and sends nothing to a peer it never changed. A peer that cannot answer `m` is sent passband `0`
instead, which only a peer that takes it as its normal passband (Hamlib's meaning) returns to it. Audio input without a
rigctl peer applies no width, and scan start says so; nothing demodulates an `am` row's AM there, so scan start names
each `am` row as skipped at every visit, whatever its width. On an RTL-family input DSD-neo demodulates the I/Q itself
and a rigctl peer beside it only follows the frequency: it is asked for `-B`, best-effort, whatever the row runs and
whatever demodulator the peer is on. On audio input, a rigctl reconnect during the scan (the `9` key, or the menu's host
and port) to the same host and port keeps what the scan needs to put the peer back; one to another host or port, while
the old peer may be on an `am` row's AM, asks the new peer for FM at the next FM or digital row, a refusal skipping that
row, and leaves the old peer as the scan last set it. A reconnect that fails keeps the connection in use.

An analog row holds while its carrier is open: the squelch is open over the monitor audio (above the input's level
floor, through a 200 ms hangover, at any input rate), whether or not audio is played, so `-o null` or a muted frontend
no longer lets the scanner leave an active channel. A retune that has not landed, or one that failed and left the
receiver on another channel, holds nothing. A `-Y` row holds for `-t` after the last carrier; an `nfm-conventional` or
`am-conventional` target holds for its `activity_hold_ms` after the last carrier and rotates after its `dwell_ms` of
silence. The per-visit cap and the hold, advance and avoid controls apply as for any row, and the voice gate never
applies to an analog row, so a global `--scan-voice-only` does not block one. That includes the rows of an untyped
list scanned under `-fA` or `-fM` (AM), which hold on their carrier under `-t` as well. Scan start warns once about an
analog row whose squelch is off or at -100 dB or below: noise then keeps its carrier open, re-arming the hold with every
block, so only the visit cap or a manual advance or avoid moves on. The auto and noise squelches (`--squelch auto`,
`--squelch noise`, the row's own or inherited) close on noise on a radio input, so a row running one draws no warning.
On audio input the noise squelch closes an `nfm` row on noise too (it learns its reference from the input; see "Noise
squelch on audio input" in `docs/cli.md`); the auto squelch, and a noise squelch an `am` row inherits, are off there and
the row is warned about as an open one.

On an `nfm` row or `nfm-conventional` target the tone policy (issue #527) is the configured receive policy
(`--tone-allow`, `--tone-block`, `[analog] tone_filter` and `tone_list`; see "Tone filter" in `docs/cli.md`) for this
row alone: a row without one runs the configured policy, `--no-tone-filter` turns it off on this row, and the list is
written as on the command line, `/` between entries. A comma ends the `options` cell (the splitter has no quoting), so a
list written with commas is refused rather than imported short: when the cell ends with the list and the field after the
comma lies past the header's last column, or is one of the file's own columns whose whole field is a run of
`/`-separated entries with no space, starting with a supported tone or code (`67.0`, `67.0/D023N`), alone or followed by
another row option the same comma cut off (`67.0 --squelch-db -60`), the row is refused with
`--tone-allow: use / between entries, not commas`, and the text after the comma is not repeated. Any other name with a
space in it (`100 Main St`, `D023 Repeater`) is its column's own, but a one-word name that is itself a supported tone or
code (`100`, or `150` now that 150.0 Hz is a supported tone) reads as the list's rest. A code matches by its signal:
`D023I` passes traffic received as
`DCS D047N / D023I`. The polarity is part of the signal, so on a source whose audio is inverted a `D023N` transmitter
arrives as that same `DCS D047N / D023I` and a listed `D023N` does not match it: fix the audio's polarity or list the
spelling the monitor shows (see [Received code (DCS)](cli.md#received-code-dcs-on-the-analog-monitor)). The row's policy
applies when the row is tuned and the configured one is restored when the scanner moves on, and Config->Save never
writes it. The Qt/Android channel-map review and target preview list it (`Tone filter: allow 100.0 Hz/D023N`,
`Tone filter: off`), or `Tone filter: inherit` on an nfm row without one. An `am` row or `am-conventional` target has
none: the AM monitor hears no CTCSS or DCS, so the options are refused there, and while it is on air the configured
policy judges nothing and mutes nothing; its carrier holds it as `Carrier`. The policy is a setting, and frontends show
it apart from the tone or code received: the `Tone filter:` line (terminal) and `TONE FILTER` row (Qt/Android) read
`allow 100.0 Hz/D023N (row; default off)` while the row's own policy is on air over a configured policy that is off,
beside the `Rx tone:` line or `RECEIVED TONE` row that only ever shows what was received. Under a list policy each
transmission starts muted while it is checked (800 ms, to 1,600 ms while the list holds a DCS code and a received code
is still being confirmed); the row holds while its carrier lasts, with the stay reason `Tone check` and no countdown
meanwhile: a `-Y` pass keeps it then even when `-t` has run out, and so does the trunk-scan tick. The check is not
activity: it restarts no `-t` or `activity_hold_ms` and leaves a target's idle dwell running, so one that ends before a
verdict leaves no tail, and repeated short bursts the policy never passes (kerchunks, noise) cannot park the scanner on
a muted row. Traffic the policy allows is activity like any carrier and leaves the ordinary tail. Traffic the policy
rejects is muted and holds nothing: a `-Y` row moves on at the next no-carrier pass and an `nfm-conventional` target at
the next tick, without waiting out `-t` or its `activity_hold_ms`, and traffic that was passing and turns out to carry a
blocked (or, under allow, an unlisted) tone or code is released the same way, as is traffic rejected and ended before
that pass or tick came (the rejection outlives its carrier for the scanner until the next carrier opens or the row
changes). An operator hold keeps the row, muted. A `-Y` row on the same frequency is somewhere to take rejected traffic
only when it would judge it otherwise: a row of another class (a `dmr` row for a mixed-mode repeater's DMR traffic), or
an `nfm` row whose own or configured policy passes the traffic's tone or code (a repeater listed once per user group,
each row with its own `--tone-allow`). A row that would reject it too is not, and with nowhere else to go the row keeps
the traffic, muted, under `Carrier` with no countdown, until it ends and the ordinary tail runs. Example:

```csv
channel,frequency_hz,name,mode,options
1,154430000,County fire,nfm,--squelch-db -60 --tone-allow 156.7/D023N
2,155475000,Public works,nfm,--tone-block 100.0
3,155520000,Shared repeater,nfm,--no-tone-filter
```

A list may mix analog and digital rows: each row switches the receiver between the FM monitor, the AM monitor and the
digital decoder at its own width when it is tuned, without reopening the device, and opens the audio output the row
plays through. The monitor stays silent while a retune is in flight, and after one that failed once the scanner had
moved on, until a later retune lands or the scan ends, since the receiver may then still be on another row's channel.

Omitted settings inherit the outer CLI/configuration, including forcing. Use `--no-force-key` on a normal mixed
clear/BP channel when forcing is configured globally. `-b 1` with normal signalling processes clear and BP calls;
`-4` deliberately applies loaded privacy keys even to frames marked clear and can corrupt those clear calls.
There is no automatic choice between forced Motorola and Hytera privacy.

The existing `single_key_dec` and `single_key_hex` columns load the `-b` and `-H` key values, respectively.
They do not claim an encrypted-audio mute override by themselves. Direct switches in `options` (`-b`, `-H`,
`-1`, `-R`) arm decryption for every accepted value, including zero: DMR encrypted-audio mute flags clear,
and undecodable P25 audio stays muted, matching standalone and live direct-key entry. Material-only columns
and key CSV files preserve the inherited mute policy. Use `options=-R 1` for a direct NXDN scrambler and
`options=-1 0123456789` for direct RC4. Loading a key does not itself enable forcing. A
direct source replaces the row's complete key set; unspecified families and keyring entries are cleared.
Explicit zero is a supplied value. Direct and file-backed key sources cannot be mixed, including across
columns and options. Compatible direct families may be combined, but duplicate definitions reject the import.

Within a row, repeated settings reject the import, even with identical values or different switch spellings:
`-4 -4`, `-b 1 -b 2`, and `-F --strict-crc` are errors. Conflicting force settings also reject the import. The
only accepted redundancy is one `-0` paired with one `--dmr-force-algid 21`, in either order, because both
request the same fallback. ALGIDs are hexadecimal, with or without `0x`: `0x00` disables fallback; `0x01` and
`0x16` are rejected because they are reserved non-algorithm markers internally. Received DMR algorithm/key
identifiers retain precedence over algorithm fallback.

Separate switches with whitespace; quote an argument with single or double quotes to retain spaces.
Backslashes are literal, so `-G "C:\Radio Lists\groups.csv"` works without shell escaping. Hex keys may
include an optional `0x` prefix and whitespace inside a quoted argument. Long switches that take an argument
also accept `--name=value`; argument-free switches reject it (for example, `--scan-voice-only=yes`). An
argument must not start with `-`; use `./-name.csv` for a filename that starts with a dash. The one exception is
`--squelch-db` (and `--squelch`), whose value is negative: a following token that reads as a negative number, a minus
sign and a digit followed only by digits, `.`, `e`, `E`, `+` or `-` (`--squelch-db -60`), is its value, while anything
else starting with `-` (`--squelch-db --strict-crc`) is still refused as a missing value. A malformed number such as
`--squelch-db -5.5` is therefore reported as an out-of-range value, the same as `--squelch-db=-5.5`. The digit
switches `-0`, `-1` and `-4` read as numbers there too: `--squelch-db -4` sets -4 dB and is never the `-4` switch.
`--squelch-db=-60` also works. CSV commas remain field separators, including inside quotes. Unknown switches,
positional text, malformed quotes and duplicate settings are errors. Diagnostics name the row and option without
repeating raw option text or key values.

File paths resolve relative to the containing CSV. Key-file paths (`-K`, `-k` and the legacy columns) are
limited to 2047 bytes for channel maps and 1023 bytes for trunk targets, after resolution and excluding the
terminating NUL. A `-G` path is limited to 1023 bytes, the same as the global group file it replaces.
Companion paths in a nonempty `options` cell are resolved and loaded even when the row's channel number is
invalid and takes no scan slot. Keys and group policies are loaded before scanning starts; switching rows
never reads these files. A group file row the importer cannot store is skipped with a warning, exactly as for
a global `-G` import. `-G` replaces the active group policy while parked. Labels and session policy edits
remain with that row's policy; unconfigured rows use the global policy. Global group imports and scoped
setting changes from the frontend (forcing, CRC policy, mutes, voice gate) update the saved baseline beneath
the active row. Changes to inherited settings take effect immediately; explicit row overrides continue to
apply, and temporary suspension preserves active-call priority bookkeeping. Direct-key menu commands keep editing the live keys while their unmute decision updates the saved
defaults; an explicit row mute still takes precedence. The Relaxed CRC checks menu toggle is the same one
setting as `-F`/`--strict-crc` (every relaxed CRC gate, DMR's included); under a row's own `-F` or
`--strict-crc` it edits the baseline and its notice says the row overrides it. Leaving or replacing the
scan restores that baseline. Frontend configuration saves preserve configured defaults, not temporary row
overrides.

The Qt/Android picker supports embedded values, and it copies the companion files named by `-G`, `-k` or `-K` along
with the imported list, as it does the key-file columns.

Declared modes use these symbol profiles:

| Mode | Symbols per second | Levels |
| --- | ---: | ---: |
| P25 (both phases) | 4800 and 6000 | 4 |
| DMR, NXDN96, YSF, M17 | 4800 | 4 |
| NXDN48, dPMR | 2400 | 4 |
| D-STAR | 4800 | 2 |

An analog (`nfm` or `am`) row has no symbol profile: it runs the analog monitor at its channel width.

## Trunk Scan Target CSV (`--trunk-scan <file>` / `[trunk_scan] targets_csv`)

Purpose: Rotate one tuner across explicit P25 trunk, DMR trunk, NXDN trunk, and one-frequency P25, DMR, NXDN96,
NXDN48, simplex digital (YSF, D-STAR, dPMR, M17, TETRA DMO), analog NFM and analog AM conventional targets. Qt/Android
can import this format as a playable scan list with a read-only preview and privately stored companion files. See
`docs/trunk-scan.md` for the full setup workflow and troubleshooting guide.

The header must start with this exact prefix:

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes
```

- Optional columns are allowed after `notes`; recognized optional columns are matched by header name.
- A UTF-8 byte order mark before the header (a spreadsheet's "CSV UTF-8" export) is accepted.
- The header and each data row are read up to 4096 bytes, including the line ending (and any byte order mark) and the
  terminating NUL; a longer line, the header included, rejects the file (`row N is too long`).
- Every data row must contain the first seven fields, even when optional values are empty. Missing trailing optional
  fields are treated as empty.
- Blank data rows are skipped.

Columns:

| Column | Required | Behavior |
|--------|----------|----------|
| `id` | Yes | Short name, unique within the file (the same id in another list of the session names the same target; see [Several lists](trunk-scan.md#several-lists)), shown in the terminal status row and Call Info, as the `[id]` prefix on event-history rows and `-J` log lines (a [service name](cli.md#receive-filters-and-service-names) takes its place on the traffic it names), as the rdio `talkgroup_tag` fallback when no service or talkgroup name exists (an analog call's label itself, ahead of its frequency; see [Analog calls in rdio-scanner](cli.md#analog-calls-in-rdio-scanner)), and in log messages. Empty or too-long IDs are rejected, and so is an ID that is not valid UTF-8 (save the file as UTF-8): the avoid list puts a target back by its exact ID. |
| `type` | Yes | One of `p25-trunk`, `p25-conventional`, `dmr-trunk`, `dmr-conventional`, `nxdn-trunk` (NXDN96, 12.5 kHz), `nxdn48-trunk` (NXDN48, 6.25 kHz), `nxdn-conventional` (NXDN96, 12.5 kHz), `nxdn48-conventional` (NXDN48, 6.25 kHz), the simplex digital types `ysf-conventional`, `dstar-conventional`, `dpmr-conventional`, `m17-conventional` and `tetra-dmo-conventional` (conventional only; see [Simplex digital targets](trunk-scan.md#simplex-digital-targets) and [Simplex digital rows and keys](#simplex-digital-rows-and-keys)), `nfm-conventional` (one analog NFM channel) or `am-conventional` (one analog AM channel); see [Analog rows](#analog-rows). Exact case. |
| `frequency_hz` | Yes | Decimal Hz only. Builds with a 64-bit `long` (Linux, macOS, Android) accept `1..4294967295`; Windows builds, whose `long` is 32-bit, and other 32-bit targets reject values above `LONG_MAX` (2147483647). Do not use `K`/`M`/`G` suffixes in CSV. |
| `chan_csv` | No | Optional channel-map path for trunk targets (`p25-trunk`, `dmr-trunk`, `nxdn-trunk`, `nxdn48-trunk`). Paths are resolved relative to this CSV. Leave empty for conventional DMR, P25, both conventional NXDN types, the simplex digital types and the analog types. |
| `dwell_ms` | No | Per-target idle dwell (`250..600000`). Empty uses `--trunk-scan-dwell-ms` or `[trunk_scan] idle_dwell_ms`. |
| `activity_hold_ms` | No | Per-target conventional DMR/P25/NXDN (NXDN96 and NXDN48) and simplex digital activity hold (`250..600000`), and an analog target's hold after its carrier drops. Empty uses `--trunk-scan-activity-hold-ms` or `[trunk_scan] activity_hold_ms`. P25 holds from allowed voice starts, not PDU data; `-e` has no effect on P25 conventional holds. |
| `notes` | No | Ignored. Use for local notes. |
| `modulation` | No | Per-target demod hint. Empty preserves global/default handling. `auto` uses target defaults and overrides global `-m` locks for that target. Both P25 types accept `auto`, `c4fm`, `cqpsk`; DMR and both NXDN rates accept `auto`, `gfsk`. A simplex digital target takes only `auto` (its class's own modulation). An analog (`nfm-conventional`, `am-conventional`) target takes none. |
| `rtl_gain` | No | Per-target RTL-family tuner gain. Empty uses the configured gain, including one set live during the scan. `0` or `auto` requests device automatic gain. `1..49` requests manual dB gain. Ignored for non-RTL retuning paths. |
| `keys_hex_csv` | No | Per-target hex key file (`-K` format), resolved relative to this CSV. A row may fill both key columns; they load into one per-target key set. Empty uses the global keys. |
| `keys_dec_csv` | No | Per-target decimal key file (`-k` format), resolved relative to this CSV. Empty uses the global keys. |
| `single_key_dec` | No | Embedded `-b` Motorola Basic Privacy key number (`0..255`). Explicit `0` is present and overrides the global key. May be combined with `single_key_hex`, but not either key-file column. |
| `single_key_hex` | No | Embedded `-H` key: optional `0x`, whitespace ignored, exactly 10, 32, or 64 hex digits. May be combined with `single_key_dec`, but not either key-file column. |
| `options` | No | Scoped switches described above; target `type` determines which protocol options apply. |
| `label` | No | The name the Qt and Android app show for this target while it is parked: in the monitor's scan header and the key sheet's target line. Empty shows the `id`. Everywhere else (the terminal, Call Info, the event-history and `-J` prefix, the rdio `talkgroup_tag` fallback, call history and recordings) the target keeps its `id`, so two targets that share a label stay apart. Free text, never an error: a cell wrapped in double quotes with every quote inside doubled (a spreadsheet's `"Tower ""A"""`) reads each doubled quote as one, control characters become spaces, the ends are trimmed, and it is cut to 63 bytes on a character boundary. |
| `p25_bandplan_csv` | No | Per-target [P25 band plan CSV](#p25-band-plan-csv---p25-bandplan-file--trunking-p25_bandplan_csv) for a `p25-trunk` target, resolved relative to this CSV. Leave empty for conventional targets, including `p25-conventional`. The rows are parked in the trunk target's snapshot, so one exported multi-system file can be named on every `p25-trunk` row: each target seeds only the rows that carry its own WACN/SYS (and rows that carry none). |

A frequency typed by hand that is exactly a target's `frequency_hz` takes that target, with its `type`, `options`, keys,
`modulation` and `rtl_gain`, and holds the scan there; a trunked target parks on its control channel, which may not be
the frequency typed (see [Typing a target's frequency](trunk-scan.md#runtime-behavior)). `--trunk-scan-hold <id>` starts
the scan held on the target with that `id`.

Validation notes:

- No fixed target-count limit. Each parked target reserves a snapshot of decoder state (~80 KB), and the list is
  capped by a 256 MB budget for those snapshots - a few thousand targets. A CSV past the cap is rejected while
  parsing, with an error naming the budget.
- Within one file, duplicate IDs and duplicate `(type, frequency_hz)` rows are rejected. `nxdn-trunk`/`nxdn48-trunk`
  and `nxdn-conventional`/`nxdn48-conventional` are distinct types, so one frequency may appear once as each. Across
  the lists of one session an id may repeat: a row whose id an earlier list loaded is that same target and must have
  the same settings, or the start is refused naming both files and rows and the first column that differs (see
  [Several lists](trunk-scan.md#several-lists)). The same channel under another id in another list is another target.
- Optional column names match ASCII case-insensitively in this format. Duplicate direct-key headers, malformed direct values, and
  rows that mix a direct value with a key-file path are rejected without echoing the key value.
- `chan_csv` and `p25_bandplan_csv` on conventional
  (`p25-conventional`/`dmr-conventional`/`nxdn-conventional`/`nxdn48-conventional`, the simplex digital types,
  `nfm-conventional`/`am-conventional`) rows are rejected; a duplicated `p25_bandplan_csv` header is rejected, and a
  band plan that fails to load fails the whole import.
- An `nfm-conventional` or `am-conventional` row also rejects a `modulation` value and every key column
  (`keys_hex_csv`, `keys_dec_csv`, `single_key_dec`, `single_key_hex`), without echoing a key. `nfm-trunk` and
  `am-trunk` are rejected with `analog targets are conventional only` (use `nfm-conventional`/`am-conventional`),
  `am` with the hint to use `am-conventional`, and the analog FM spellings (`nfm`, `fm-conventional`, ...) with the
  hint to use `nfm-conventional`; any other unknown type, including a miscased one, lists the accepted ones.
- Global `-C`/`[trunking] chan_csv` and `--p25-bandplan`/`[trunking] p25_bandplan_csv` are rejected in trunk scan
  mode so channel maps and band plans do not leak across systems.
- One tuner can only monitor the active target; traffic on other targets can be missed.
- This parser can handle a quoted `chan_csv` field containing a comma, but it is not a full RFC 4180 parser and does not
  support escaped quotes.

Example:

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation,rtl_gain
county-p25,p25-trunk,851012500,,3000,,primary P25 control channel,cqpsk,18
field-p25,p25-conventional,851500000,,1500,1200,one-frequency P25,c4fm,
city-dmr,dmr-trunk,452012500,dmr_channels.csv,3000,,DMR Tier III control channel,auto,
plant,dmr-conventional,461112500,,1500,1200,one-frequency DMR,gfsk,auto
site-nxdn,nxdn-trunk,461037500,,3000,,NXDN Type-C control channel,auto,
site-nxdn48,nxdn48-trunk,461556250,nxdn_chan_map.csv,3000,,NXDN48 Type-C control channel (6.25 kHz),gfsk,
field-nxdn,nxdn-conventional,461550000,,1500,1200,one-frequency NXDN96 channel,gfsk,
field-nxdn48,nxdn48-conventional,461556250,,1500,1200,one-frequency NXDN48 (6.25 kHz) channel,gfsk,
```

A list mixing analog AM and NFM channels with digital ones (the `options` column carries each analog target's width,
spelled for its kind, and squelch):

```csv
id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options
tower,am-conventional,118300000,,2000,3000,airband tower (8.33 kHz spacing),--am-bandwidth-hz 8333 --squelch-db -55
fire-dispatch,nfm-conventional,154430000,,2000,3000,county fire dispatch,--nfm-bandwidth-hz 12500 --squelch-db -60
city-dmr,dmr-conventional,461112500,,1500,1200,one-frequency DMR,
guard,am-conventional,121500000,,2000,3000,airband guard (default 6 kHz AM width),--squelch-db -60
public-works,nfm-conventional,155475000,,2000,3000,wideband 25 kHz channel,--nfm-bandwidth-hz 16000 --squelch-db -55
county-p25,p25-conventional,851500000,,1500,1200,one-frequency P25,
```

## P25 Band Plan CSV (`--p25-bandplan <file>` / `[trunking] p25_bandplan_csv`)

Purpose: Give the decoder a P25 site's band plan (its `IDEN_UP` identifier table) when the site never broadcasts
one, so grants can be turned into frequencies without a per-channel map. The same file is what **Export learned
P25 band plan...** and `--p25-bandplan-export` write, so a plan learned on one run (or one site of a system)
can be loaded on the next.

Required columns (positional):

1. `iden` (`0..15`) - the band-plan identifier, the top hex digit of a P25 channel number
2. `base_hz` (integer Hz, a multiple of 5 in the range `5..2147483645`)
3. `spacing_hz` (integer Hz, a multiple of 125, at most 127875)

Optional columns (matched by header name; the first three keep their positional meaning when unnamed):

4. `type` - the P25 channel type as `IDEN_UP` carries it: `1` FDMA, `3` two-slot TDMA, `4` four-slot TDMA;
   types `0..2` are treated as FDMA, anything else as TDMA. Empty: FDMA unless the site names that identifier TDMA.
   Empty types retain that fallback meaning when exported and reimported
5. `tx_offset_hz` (signed integer Hz, default `0`) - the mobile transmit offset; a multiple of `spacing_hz` on a row
   that gives a `bandwidth_hz` or has a TDMA `type` (the `IDEN_UP_VU`/`IDEN_UP_TDMA` encoding), a multiple of 250000
   on a standard FDMA row (the `IDEN_UP` encoding, at most ±255 steps). If a standard FDMA offset cannot fit that
   encoding, a multiple of `spacing_hz` within ±8191 steps is accepted instead. VU/TDMA offsets must fit ±8191
   spacing steps. Export and import preserve Hz and class; the raw encoding may differ. Informational: the decoder
   tunes the repeater output
6. `bandwidth_hz` - `6250` or `12500` for a VHF/UHF (`IDEN_UP_VU`) identifier, empty or `0` for the standard form
7. `wacn` / `sysid` (hex, no prefix, as the UI prints them: `W:BEE00 S:3A1`) - both or neither. A row that names a
   system applies only while the receiver is on that WACN/SYS; a row without applies everywhere

Notes:

- Rows seed the identifier table at trust `prov` (unconfirmed). A real `IDEN_UP` from the site replaces the row the
  moment it arrives, and the table is re-seeded from the file whenever the receiver moves to another system (rows
  for the new system and rows without a system). When a file has both a row that names the current system and a
  row without one for the same identifier, the system's row wins, whether or not either row gives a `type`, and a
  row without a system never displaces it. On that system the row without one does not apply at all, even while the
  system's row waits for a TDMA definition (an empty `type` beside a TDMA identifier). A typed row can replace an untyped fallback, including one learned
  from an LCW; a typed OTA entry is never displaced by a seed. Untyped
  rows remain stored while TDMA applies, so they can still supply the fallback on another system.
- Filling an empty identifier slot from a band plan or a peer preserves `-C` channel-map entries. Replacing a
  populated definition or dropping an untyped/foreign entry clears that identifier's map range, including user
  entries, just as an OTA identifier update does. Computed and user map entries share the same storage.
- Export prefers typed definitions over untyped definitions of the same identifier, class and WACN/SYS, and omits
  untyped FDMA when TDMA of that exact scope is present. Global and system-scoped rows remain separate. If the
  64-row limit prevents additional entries being written, it warns
  `WARNING: P25 band plan export: 64-row limit reached; N more entries not written`. Each omitted entry seen on
  another parked target counts again; stronger replacements and suppressed fallbacks do not count.
- A row with a bad value is skipped with a warning naming the row; a duplicate identifier (same `iden`, FDMA/TDMA
  class and system) replaces the earlier row; a file with no usable row is refused and leaves the previous plan in
  place. At most 64 rows are kept.
- `--p25-bandplan` and `[trunking] p25_bandplan_csv` are refused with `--trunk-scan`; use the target list's
  `p25_bandplan_csv` column instead (see above).
- Under trunk scan, targets that turn out to be sites of the same system (same WACN/SYS) also share what one of
  them learned over the air: an identifier the parked target is missing is copied from another target's table at
  trust `prov` when the WACN/SYS match, and never otherwise.
- Terminal: **Trunking -> Channels & groups -> Import P25 band plan CSV...** loads one into the running decoder and
  **Export learned P25 band plan...** writes the current tables (every target's, under trunk scan) with their
  WACN/SYS. `--p25-bandplan-export <file>` writes the same file once at clean shutdown, which suits a headless run.
- Android: the imports library takes the file as the **P25 band plan** kind, and a saved system can name one; it is
  passed to the session as `--p25-bandplan`.
- Uniden Sentinel's custom band plan (base, spacing, offset, bandwidth per identifier) maps onto columns 1-6;
  SDRTrunk's identifier table (type/slots, base, spacing, bandwidth, transmit offset) onto the same columns.

Example (`examples/p25_bandplan.csv`):

```csv
iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid
0,851006250,6250,1,-45000000,12500,,
1,762006250,6250,1,-30000000,12500,,
2,762006250,6250,3,-30000000,,BEE00,3A1
```

## Group List CSV (`-G <file>` / `[trunking] group_csv`)

Purpose: Provide labels and allow/block behavior for talkgroups.

Required columns:

1. `id` (decimal integer; talkgroup ID or radio ID depending on protocol context): an exact ID, a range or a
   [digit pattern](#digit-patterns). For radio ID names and per-radio policy, use the
   [Source ID List CSV](#source-id-list-csv---src-csv-file--trunking-src_csv) below.
2. `mode` (string)
3. `name` (string)

Notes:

- The first line is treated as header text and is required.
- Basic/default behavior uses the first 3 columns. A fourth header field named `tag`, `tags`, or `category`
  (case-insensitive, surrounding whitespace ignored) retains that column as a category; other extra columns,
  including `metadata`, are ignored, except a learned alias's `scope=` cell (see the learned aliases note below).
  Categories are trimmed and capped at 49 bytes, like names.
- `mode` is matched literally by features that consult it:
  - `A` usually means allow/normal.
  - `B` and `DE` are treated as locked out.
- Names are not CSV-escaped; avoid commas and line breaks in fields.
- Exact IDs are decimal `uint32_t` values (`0..4294967295`). Runtime policy lookups import all valid exact
  rows that fit memory.

Extended policy columns are supported only when the header opts into this exact ordered prefix starting at column 4:

1. `priority` (0..100, default `0`)
2. `preempt` (`true`/`false`, default `false`)
3. `audio` (`on`/`off`, default from `mode`)
4. `record` (`on`/`off`, default from `mode`)
5. `stream` (`on`/`off`, default from `mode`)
6. `tags` (free text category retained for frontend filtering and round-tripping; never a policy condition)

Important behavior:

- The header must contain `priority` in column 4 and continue in that order for the available policy columns.
- If the header is basic/unknown (for example `id,mode,name,metadata`), optional policy parsing is disabled and extra
  columns remain metadata-only values.
- `id` supports exact IDs (`1201`), ranges (`1200-1299`) and digit patterns (`12xx`, see
  [Digit patterns](#digit-patterns)).
  - Exact rows populate the runtime policy table used for labels and decisions.
  - Range rows are policy entries that match IDs within the configured range.
  - Pattern rows match the talkgroup IDs whose decimal digits fit the pattern. A talkgroup is decided by its exact
    row, else the narrowest range, else the most specific pattern, so `*` is a catch-all for every talkgroup no
    other row matches. A played ProVoice or YSF recording that names no talkgroup is decided by `*` alone, not by a
    row for `0`.
  - A talkgroup is labelled by the row that decides it: its exact row, else the narrowest range, else the most
    specific pattern, with that row's `name` and `mode` (`TName:`/`Mode:` in history, the terminal and the frontends).
    A deciding row with an empty `name` labels nothing; no wider row lends it a name. A private call's target is a
    radio and is labelled as one (the source ID list, then this list's exact row, as for `SName:`), never by a range
    or pattern. Data calls and voice calls of unknown kind keep the exact-row label. A label without a mode prints
    no `Mode:`.
- `preempt`, `audio`, `record`, and `stream` accept `true`/`false`, `yes`/`no`, `on`/`off`, or `1`/`0`.
- Exact duplicates preserve first-match behavior.
- `audio=off` forces `record=off` and `stream=off`.
- `mode=B`/`DE` forces media fields off regardless of optional values.
- `record` covers every recording: the per-call WAV (`-P`), the static WAV (`-w`) and MBE capture (`-d`).
- `--record-unknown-only` (INI `[recording] unknown_talkgroups_only`) records only talkgroups the list does not know:
  a call that an exact, range or digit-pattern row matches records as if that row said `record=off`, and a private
  call does when either radio has an exact row. The `*` catch-all pattern row stands for every other talkgroup, so
  it does not make a talkgroup known. Learned radio-ID aliases, mode `D` rows and radio ID list rows do not make a
  call known. A matching Hold
  still records, as it does past `record=off`; tuning and playback are unchanged.
- `stream` decides whether a call's per-call WAV is exported to rdio-scanner (`--rdio-mode`: the DirWatch JSON sidecar
  and the API upload). With `stream=off` the call still plays and is still recorded; its recording stays local. Local
  audio and network audio output (`-o udp`, `-o -`) follow `audio`: there is no separate streaming output. A call is
  judged as its audio and recording are (a patched P25 call on its member talkgroup, with the supergroup's blocks:
  [Patched P25 talkgroups](#patched-p25-talkgroups-supergroups)) and
  on its radios (radio ID list below). A Hold exports a held talkgroup's calls as it records them, including a `B`/`DE`
  or `audio=off` row (whose `stream` is off only because its audio is), but never one whose row sets `stream=off` with
  its audio on, nor one whose radio row has `stream=off`. A recording already exported is not recalled when the flag
  changes.
- Rows, `-W` and the Hold match numeric talkgroup IDs. M17 addresses calls by callsign, so M17 traffic is not
  matched by them; use the M17 CAN filter to select M17 traffic.
- NXDN Type-D (IDAS) names a group or radio by an 11-bit ID under a 5-bit home repeater (prefix). Rows, holds,
  lockouts, skips and keys match the 11-bit ID, so a Type-D row applies to that ID under every prefix: row `5`
  decides group 5 under prefix 3 and under prefix 7 alike. Write the plain ID (`5`), not the 16-bit packed value;
  `03-0005` in this column is the range 3 to 5, as anywhere else. History, the call display and the frontends show the
  prefix as `pp-iiii` (`03-0005`), so two prefixes are still two calls there.
- A private (radio-to-radio) call is judged by the exact rows of its two radio IDs; ranges and patterns are
  talkgroup rows and never decide or name a private call. A radio ID of `0` is unknown and matches no row of this
  list, even when its source is checked as `0` on a conventional P25 call. The
  [Source ID List CSV](#source-id-list-csv---src-csv-file--trunking-src_csv) can add restrictions by radio for
  group and private calls alike, and its exact `0` row is the one that can restrict such a call.
- NXDN Type-C: a group call to a talkgroup that no row matches also looks at the exact row of the radio calling (never a
  radio alias, mode `D`). A `B`/`DE` row there keeps the call from being followed, and any other such row gives it its
  `priority` and `preempt`. The radio's row does nothing else: it satisfies no `-W` allow list, a Hold on the radio's
  number does not match its group calls (its private calls do match), and ranges and patterns are talkgroup rows, so
  they never apply to the radio. NXDN numbers talkgroups and radios separately, so the two can share a number and a row
  does not say which it means: a `B` row for talkgroup `1001` also refuses radio 1001's calls to unlisted talkgroups. To
  block or restrict radios alone, use the [Source ID List CSV](#source-id-list-csv---src-csv-file--trunking-src_csv).
- A talkgroup Hold overrides this list's restrictions on what is heard and recorded for the held talkgroup, not the
  source ID list's. It does not make a trunked receiver follow a call the list refuses: a `B`/`DE` row, or no row under
  `-W`, still keeps the held talkgroup from being tuned.
- Android: **Talkgroups** in the live monitor's session menu (⋯) lists configured talkgroups/ranges/patterns plus voice
  talkgroups heard this session that no listed row covers. A pattern row shows its pattern as its ID, after the
  numeric rows in list order; a heard talkgroup it matches is covered, except by the `*` catch-all, beside which every
  heard talkgroup keeps its own card, showing whether the `*` row tunes and records it. Searching for a number also finds the patterns that match it. Tap a card to choose **Listening** (`A`) or **Not tuned** (`B`); the screen
  waits for the decoder snapshot before showing the change. Search matches names or IDs; category chips use the
  retained tags (RadioReference imports supply their category names).
- **Listen all** and **Do not tune all** edit listed rows in the selected category, or every listed row under
  **All**. Search text does not narrow bulk edits. Learned radio-ID alias rows and mode `D` rows are excluded.
  In allow-list mode, heard-but-unlisted talkgroups remain blocked until individually allowed.
- A listening edit preserves a row's name, category, priority and preemption setting, but resets its media flags
  from the selected mode. The monitor's **Lock out** uses the same name-preserving block path. **Skip** leaves the
  call without editing the list.
- A row's **Record** setting is its `record` column. A row that is not tuned (`B`) records nothing and the file cannot
  say otherwise, so turning **Listening** off and on again sets `record=on`: set Record again in the same edit if the
  row should stay off. An edit that changes both applies Listening first, then Record.
- Pattern rows are edited like ranges (listening, record, name, category, priority, preemption, remove) in
  Qt/Android and the control API, and like ranges they are added only through the file. Learned radio aliases are
  always exact rows.
- When a group file is configured, edits atomically rewrite that file in table order, preserving ranges, patterns
  (in their normalized form) and modeled fields. Existing extended policy headers remain extended; otherwise the
  output is `id,mode,name,tags` when categories exist, or `id,mode,name`. Unmodeled metadata/note columns are
  discarded; a learned alias's `scope` cell is kept, in a last `scope` column. Android rewrites its app-private
  imported copy, not the original document.
- A basic group-file header is promoted to the extended policy header when any canonical row has
  `priority != 0`, `preempt` enabled, or audio/record/stream flags that differ from the mode defaults,
  so those settings survive saving and reloading even to a new file.
- The decoder's talkgroup-list export writes the canonical table, including aliases, all modes, ranges and
  patterns, to the requested path. After a successful write, subsequent edits persist there. Export refuses
  scan-row contexts and stale context/generation pairs, as do row edits after the policy changes.
  App-control retains the export result separately from toasts: `dsd_app_tg_export_result_get` copies its
  sequence, success/failure, request context/generation, and destination path. A frontend keeps one export
  outstanding and waits for a newer matching successful result before registering the file; unrelated
  commands, toast updates, or session stops cannot erase that result.
- Without a group file, edits last only for the session. A scan row's own effective list is also edited only
  in memory, never written into the global group file. If saving fails, the decoder keeps the live edit and
  reports that it is session-only; the previous file remains intact.
- A data row that does not parse (fewer than three fields, or an ID that is not a number, range or pattern) is
  skipped with a warning naming its row, and the other rows load. A file with no data rows at all (a header only, or
  no bytes) is a list emptied on purpose: it loads as an empty list, and later changes save to it.
- A live import or reload (terminal **Import group list CSV...** and **Reload group list**, Qt/Android, the control
  API) changes nothing when the file is not found, cannot be read to the end, has a row dsd-neo could not store (out
  of memory), or has data rows none of which load, most often a CSV saved with `;` separators. The list in use, its
  file, temporary avoids and call skips all stay, and the toast says why: `Failed: Group list reload -> no usable
  rows (12 skipped); list unchanged`. A load that works says what it read: `Applied: Group list reloaded -> 42 rows,
  1 skipped`, or `-> empty list`. The log names the file and each skipped row.
- A reload reads the session's group file again, so edits made in another program take effect: terminal **Reload
  group list**, Qt/Android **Update from file** or **Refresh from RadioReference** of that file while a session runs,
  and the control API's `reload_group_list`. The decoder decides which file that is when it applies the reload: the
  global group file, even while a `-Y` row or trunk-scan target with its own `-G` list is on air (that list is not
  reloaded). A frontend that names a file reloads it only when it is the file in use, compared exactly as the path
  was given: on Windows the same file spelled with other letter case or slashes counts as another file, so nothing
  reloads, and the next save is refused as described below until the list is reloaded.
- A startup `-G` file that cannot be read to the end, has rows dsd-neo could not store, or has data rows none of which
  load (the `;` case) is still used for decoding with the rows that did load, but dsd-neo never writes it back: edits
  and lockouts last for the session (`Talkgroup change kept for this session only; group list incomplete, reload
  it`), an export is refused, and learned radio aliases are not appended. The log says so once. Fix the file and
  reload it, or import another; a load that works ends this.
- Before a save rewrites the group file, dsd-neo reads the file and compares its rows with the rows it last read from
  or wrote to it. If they differ (the file was edited in a text editor or spreadsheet and not reloaded, or a frontend
  replaced it and its reload has not run yet), nothing is written: the change lasts for the session and the toast
  says `Talkgroup change kept for this session only; group list changed on disk, reload it`. An export over that
  file is refused the same way; an export to another file is written. Reload the list, which drops the change that
  was not saved, then make the change again. What dsd-neo does not read is not compared (line endings, blank lines,
  note columns, malformed rows), and a file that was deleted is written again. Appending a learned alias row needs
  no check, since it loses nothing, and the comparison takes the appended row into account. A group file that was
  deleted since is not begun again with the learned names alone: they last for the session, which is said once
  (`Learned names kept for this session only; group list changed on disk, reload it`), and a save of the list that
  learned them writes the whole of it. A name learned meanwhile on a scan row with a `-G` of its own is known on that
  row alone. A file that was never there is made for the first learned name. Limits: a save made
  outside dsd-neo in the few milliseconds between the check and the write is lost, and an outside edit that changes
  only columns dsd-neo does not read, or rows it skips, is not seen (a rewrite drops those anyway, see above).
- `--tg-lockout-session` (or `[trunking] persist_tg_lockouts = false`) makes terminal `!`/`@` temporary avoids
  and changes Qt/Android **Lock out** to **Avoid TG**. They block tuning and all media without editing policy rows or the file. Later
  list edits, exports and configuration saves cannot serialize these avoids. `--tg-lockout-persist` restores
  the default behavior for subsequent lockouts; switching modes never converts existing entries.
- Qt/Android **Settings → Listening → Save avoided talkgroups** and the terminal **Save user TG lockouts**
  menu setting take effect immediately. Explicit **Listening**, **Not tuned**, and bulk list edits still
  modify the canonical list, and temporary avoids continue to override it, including when a talkgroup Hold
  matches. The talkgroup list shows temporary counts separately from its saved listening controls. **Skip** is unaffected
  by the setting: its expiring blocks never change policy rows or appear in saves or exports. See
  [Skip lifetimes](cli.md#trunking--scanning).
- Temporary avoids also mark the terminal's active-channel lockout indicator. The preference controls quick
  user lockouts only; existing over-the-air radio-alias learning can still append alias rows to the groups file.
- Qt/Android **Clear temporary avoids and call skips — current list** (terminal **Clear temporary TG avoids - current
  list**) clears only the active list's temporary avoids and call skips. It leaves saved blocks, encryption lockouts,
  and channel/target avoids intact. Retunes and scan visits preserve avoids and unexpired call skips; a reload,
  import or clear of a list that works resets both in that scope (one that is refused keeps them). Stopping the
  decoder clears the session; reopening the Android Activity while its service runs does not.

Example:

```csv
DEC,Mode(A=Allow; B=Block; DE=Enc),Name,Tag
1449,A,Fire Dispatch,Fire
22033,DE,Law Dispatch,Law
```

Extended policy example:

```csv
id,mode,name,priority,preempt,audio,record,stream,tags
1201,A,Dispatch 1,80,true,on,on,on,primary
1202,A,Dispatch 2,40,false,on,off,on,secondary
1300-1399,A,Ops Range,10,false,on,on,on,wide
```

Pattern example (`examples/group_patterns.csv`): talkgroup 1201 is decided by its exact row, 1250 by the range,
1340 by `13xx`, 9001 by `9*` and everything else by `*`, which plays and records it but keeps it out of the
rdio-scanner export:

```csv
id,mode,name,priority,preempt,audio,record,stream,tags
1201,A,Fire Dispatch,80,true,on,on,on,Fire
1200-1299,A,Fire Ops,20,false,on,on,on,Fire
13xx,A,Law Tac,10,false,on,off,on,Law
9*,B,Test talkgroups
*,A,Other,0,false,on,on,off,Other
```

### Digit patterns

The group list and the source ID list accept a digit pattern wherever they accept an `id`. A pattern contains `x`
(exactly one digit) or `*` (any run of digits, including none), and otherwise only decimal digits. It matches an
ID written in decimal without leading zeros:

| Pattern | Matches |
| --- | --- |
| `1xxx` | 1000-1999 |
| `xxx` | 100-999 (not 0-99: IDs have no leading zeros) |
| `12*` | 12 and every ID starting with 12 |
| `*05` | every ID ending in 05 (105, 2005, ...) |
| `*12*` | every ID containing 12 |
| `2xx*` | every ID of three or more digits starting with 2 |
| `*` | every ID |

- `X` is read as `x` and repeated `*` as one. The result must be at most 15 characters; it is the form stored,
  matched, exported and shown (`1XX**` is kept as `1xx*`).
- A pattern is skipped as an invalid ID (warned, like any invalid row) when it holds any other character, is
  longer than 15 characters, starts with `0` (`05x`, `0*`: an ID has no leading zero; write ID 0 as `0`), or matches
  no ID in `0..4294967295` (`5xxxxxxxxx`, `xxxxxxxxxxx`, `4294967296*`).
- Precedence, the same for decisions and names in both lists: an exact row (the first row wins duplicates), else
  the narrowest range (the last row wins equal widths), else the most specific pattern: the one with more literal
  digits, then one without `*` over one with it, then the last row. `*` therefore decides only the IDs no other
  row matches, and a named `*` row names every call no other row decides (an `Other` name becomes the headline of
  every unlisted call; leave the name empty to keep the ID).
- `x`, `*` and every pattern that matches `0` also match a group call whose talkgroup has not decoded yet, which
  carries ID 0 (TETRA speech before its set-up, DMR or P25 voice before its link control): a `*,B` row blocks those
  as `-W` does. A private call's unknown party (0) never matches a row.
- A list with no pattern rows costs nothing extra to look up.

### Priority and preemption

`priority` (0..100) and `preempt` decide which call the receiver follows when calls compete for it:

- **Simultaneous announcements.** When the system announces several calls at once (a P25 multi-grant update, a
  Cap+ or XPT channel status), the held talkgroup goes first, then the highest priority, then the order the system
  listed them. With every priority at the default `0` this is the system's own order.
- **Preemption.** A call of a talkgroup with `preempt` set takes the receiver from the call it is following when its
  priority is strictly higher than that call's, the followed call has been followed for at least 750 ms, and no
  preemption happened in the last second (`DSD_NEO_TG_PREEMPT_MIN_DWELL_MS` and `DSD_NEO_TG_PREEMPT_COOLDOWN_MS`,
  see [cli.md](cli.md)). `preempt` is set on the talkgroup that interrupts; a call's own `priority` is what protects
  it. Priority 100 cannot be preempted.
- The followed conversation counts as held in the gaps between its transmissions (hangtime), and its dwell runs from
  when it was first followed. On TDMA carriers the candidate must outrank every followed slot it would displace.
- A row in mode `B` or `DE` (Not tuned) is never followed, so its priority and preemption do nothing.
- Learned over-the-air radio aliases (mode `D`) name radios, not talkgroups: they never decide or label a talkgroup
  (its mode, name, priority, preemption or allow-list membership), even when a radio's ID equals a talkgroup number.
  They still name that radio as a source or as a private call's target. Lists exported by
  older versions may hold an encrypted radio's alias as a `DE` row, which reads as a talkgroup lockout: delete it if
  that number is a talkgroup you want.
- Learned aliases are kept with the system they were heard on. Two systems can give the same radio ID to different
  radios, so a learned alias names its radio only on the system the receiver was decoding when it heard the alias: the
  P25 WACN and System ID (on a conventional P25 channel, which sends no network status, its NAC), the DMR Tier III or
  Connect Plus network (Capacity Plus, which sends no network number: its site number and colour code), the NXDN system
  code, the TETRA MCC and MNC. Two conventional channels on the same NAC, or two Capacity Plus systems with the same
  site number and colour code, share their learned aliases. That system comes from what the receiver decoded on the
  channel, never from the alias message itself (a Tait alias carries only a NAC).
- A first-learned alias is appended with a `scope` cell after its metadata cell, for example
  `1234567,D,Engine 7,FQS:BEE00.123.12D687(1234567) Moto,scope=p25:BEE00:123`. A file the append creates gets the
  header `id,mode,name,metadata,scope`. The cell is `scope=<kind>:<a>:<b>`, with a and b in hexadecimal:

  | Kind | a | b |
  | --- | --- | --- |
  | `p25` | WACN | System ID |
  | `p25nac` | NAC (conventional P25) | `0` |
  | `dmr` Tier III | `10x` (`x` = model 0-3) | network number |
  | `dmr` Capacity Plus | `2xx` (`xx` = colour code) | site number |
  | `dmr` Connect Plus | `300` | network number |
  | `nxdn` Type-C | `10x` (`x` = category 0-2) | system code |
  | `nxdn` Type-D | `200` | 19-bit system ID |
  | `tetra` | MCC | MNC |

- On the next start such a row loads as a learned alias of that system: it names the radio only there, and a later alias
  of that system renames it for the session. A rewrite of the file keeps the cell after the modelled columns (the header
  then ends in `scope`). The cell is read wherever it sits past the columns the header models, and only on an exact row
  in mode `D`. A cell that does not parse, or one on a row of another mode (a talkgroup row, or a `B`/`DE` lockout), is
  reported and the row loads without it.
- A mode `D` row without a `scope` cell (one you typed, or one an older version appended) names the radio on every
  system and wins over learned aliases, as before; so does a talkgroup row for the same number. Delete such a row, or
  give it a `scope` cell, if the number is another radio on another system.
- An alias heard before the receiver decoded the system or an access code keeps the behaviour from before: it names the
  radio on every system (after a system's own learned alias), and it is appended as a plain row without a `scope` cell,
  which the next start loads as an imported row.

Preemption needs the system to announce the other call **on the channel being received**. What each protocol
provides:

| Protocol | Announcement the receiver acts on while following a call |
| --- | --- |
| P25 Phase 1 | Link control in the voice frames: group voice channel update (`0x42`), explicit update (`0x44`, also without `-j`), Motorola regroup update |
| P25 Phase 2 | Grant and grant-update MAC messages on the voice channel's FACCH/SACCH |
| TETRA | D-SETUP on the control timeslot of the main carrier |
| DMR Tier III / Connect Plus | Channel grants decoded on the payload carrier (composite or repeated grants) |
| Capacity Plus / Hytera XPT | Channel status messages on the followed carrier |
| NXDN Type-C / Type-D | Assignments on the traffic channel (rare on Type-C); Type-D busy messages naming another repeater |
| EDACS / ProVoice, dPMR, analog | None: the working channel carries nothing about other calls |

A site that sends nothing about other calls on its voice channels (some Harris P25 sites announce only the call in
progress) cannot be preempted from: the priority call is followed when the current call ends and the receiver is back
on the control channel. A call whose talkgroup is not yet known (a Cap+ private channel, an XPT private entry, a late
entry before its link control) can be taken over only by a Hold. Preemption also fires on a repeat of the
announcement: one heard during the dwell is retried on the next.

### Patched P25 talkgroups (supergroups)

A Motorola P25 system can patch talkgroups together. The call then goes out on one supergroup number, and the control
channel lists the talkgroups in the patch (its members). dsd-neo judges a patched call on the supergroup and on every
member it knows is in the patch now, so you hear the patch when you listen to the supergroup or to any member. The
monitor still shows the supergroup.

- One listened member is enough: a member with **Listening** on (`A`), a member listed in allow-list mode (`-W`), or a
  Hold on a member. The patch is then followed, played and recorded even when the supergroup has no row, is not
  listed under `-W`, or is covered only by a `*` row with listening off (`*,B`). A `*` row stands for "every other
  talkgroup", so it never blocks a patch whose member you listen to.
- When more than one talkgroup in the patch could carry the call, dsd-neo picks the held one first, then one whose
  audio is on, then the highest `priority`, then one with `preempt` set, and the supergroup itself on a full tie. The
  call takes that talkgroup's priority, audio, recording and rdio-scanner export settings. When the patch changes
  during a call, or you change a row or the Hold, the call moves to another member you listen to without a break, and
  it goes quiet only when nothing left in the patch may play.
- A row for the supergroup's own number (an exact ID, a range, or a pattern other than `*`) with mode `B` or `DE`
  blocks the whole patch: it is not followed, even when you listen to a member. If dsd-neo hears such a call anyway
  (for example with trunking off), only a Hold on the supergroup or on a member that is in the patch plays it, the
  same way a Hold plays any blocked talkgroup.
- **Skip** and a temporary avoid (**Avoid TG**) of the supergroup block the whole patch, and a Hold on a member does
  not undo them. An encryption lockout of the supergroup also stops the patch being followed (see
  [cli.md](cli.md)).
- A member stays in the patch for 20 seconds of listening to the system's control channel after the last message that
  added a member. Time on a voice channel, between calls, hunting or on another scan target does not count, so a long
  call keeps its patch. A member the system removes leaves at once, and the patch ends when its last member goes or
  the system cancels it. If dsd-neo hears only voice channels and never the control channel, patches do not time
  out; they end only when the system removes or cancels them.
- Patches belong to one system. A manual tune (other than back to the same system's control channel), a new source
  or input, a scan step, or a recorded retune in an I/Q replay with trunking off starts with no patches, and the next
  patch message from the system fills them in again. Trunk scan keeps each target's patches apart.

## Source ID List CSV (`--src-csv <file>` / `[trunking] src_csv`)

Purpose: Provide names for source radio IDs (unit IDs), shown as `SName:` in event history and in the terminal
call display: after `SRC:` on the NXDN target/source line, and on the slot's `D XTRA` line beside the talkgroup
label for DMR and P25 Phase 2. A private call's destination radio is named from this list too. A plain list supplies
labels only. A list with policy columns (below) can also block, mute, stop recording or stop exporting calls by
radio, using the modes and media flags documented for the [group list](#group-list-csv--g-file--trunking-group_csv).

Required columns:

1. `id` (decimal `uint32_t`, `0..4294967295`): an exact ID `1234567`, an inclusive range `2000000-2000999`, or a
   [digit pattern](#digit-patterns) (`12345xx`, `9*`), with the group list's grammar.
2. `name` (free text, trimmed and truncated to **49 bytes**; truncation may cut a multi-byte UTF-8 tail)

Optional column:

3. `tags` (free text; accepted and ignored). Further columns are ignored.

Policy columns, only when the header's third column is `mode` (case-insensitive, surrounding whitespace ignored),
in this exact order from column 3:

3. `mode`: `A` or empty means no restriction; `B` and `DE` block the radio
4. `audio` (`on`/`off`, default from `mode`)
5. `record` (`on`/`off`, default from `mode`)
6. `stream` (`on`/`off`, default from `mode`)
7. `tags` (free text; accepted and ignored)

The header may stop early (`id,name,mode` is a complete policy header). A header column that breaks this order
ends the policy columns there: that column and every later one are ignored. `audio`, `record` and `stream` accept
`true`/`false`, `yes`/`no`, `on`/`off` or `1`/`0`; an invalid value is warned and the default kept. `audio=off`
forces `record` and `stream` off, and `B`/`DE` forces all three off. Without `mode` in column 3 the file is a plain
list, read exactly as before.

Notes:

- The first physical line is always consumed as a header. Blank lines are skipped.
- A row with fewer than two fields, an unparsable ID, reversed range or invalid pattern, or an empty name is warned
  and skipped. In a file with policy columns a row may leave `name` empty: it then decides policy for the IDs it
  covers and names none of them.
- A physical line with more than **998 bytes of content** (excluding its LF or CRLF terminator), or one that contains
  a NUL byte, is warned, its remainder discarded, and counted as one skipped row. Continuation fragments are never parsed as extra rows,
  and the following line is not consumed. An overlong header is still consumed as the header and is excluded
  from the validator's accepted/skipped/total counts, as are all headers and blank lines. It does not emit a
  skipped-row warning.
- Exact matches beat ranges, and ranges beat patterns; the **first row wins** for duplicate exact IDs. Among
  ranges, the narrowest range wins, with the **last row winning** equal-width ties. Among patterns, the one with
  more literal digits wins, then one without `*` over one with it, with the **last row winning** remaining ties
  ([Digit patterns](#digit-patterns)).
- Policy comes from the row that wins for the radio ID, named or not. The name comes from the row that wins among
  the rows with a non-empty name, so `2*,Fire,A` with `2001234,,B` names radio 2001234 `Fire` and blocks it.
- How policy rows act on calls:
  - Radio rows only restrict, and the most restrictive answer wins. A row in mode `A` admits nothing: it satisfies
    no `-W` allow list and lifts no talkgroup block. `B`/`DE` refuses the call (block reason `radio blocked`);
    `audio=off` mutes it, `record=off` stops recording it and `stream=off` keeps its calls' recordings out of the
    rdio-scanner export (as for the group list).
  - A group call is judged on its source. A private call is judged on both parties: the group list's exact rows
    keep their role there, and radio rows add restrictions for either party.
  - A talkgroup Hold overrides the talkgroup part only. A held call whose radio is blocked is not tuned and stays
    muted, one whose radio has `record=off` plays but is not recorded, and one whose radio has `stream=off` is not
    exported.
  - Radio rules act once the radio is known; a source or destination ID of `0` is unknown and never matches a row
    (of this list, or of the group list for a private call). A group call's target of `0` (an EDACS all-call) still
    matches a group-list `0` row.
  - On P25 a special address in a source field (`16777212` to `16777215`: FNE use, System Default, Registration
    Default, all units; TIA-102.AABC-D Table 2.3.30-1) names no radio. The call's source is unknown (`0`), for grants,
    conventional and trunked voice, the activity rows of calls (grants) and SDRTrunk JSON playback alike, so no row
    matches it, a row covering those numbers and the exact `0` row included: such a call is judged on its talkgroup
    (and a private call on its destination) only. Signalling rows (call alerts, status and message updates,
    acknowledgements) still name such a sender, the network. Within a radio's call a frame naming one does not split
    the call: the call keeps that radio and its row. A telephone interconnect call has no source either: once its own
    voice user is decoded it is never given the talker of a radio's private call to the same address, and the two are
    separate calls (a repeated telephone grant before that voice user can still show the radio).
  - One exception: on a conventional P25 Phase 1 call (trunking off), a source whose link control names it as `0` and
    passed its check is judged by this list's exact `0` row (`0`, `00` or `0-0`), as a known radio is by its row.
    The exception covers the source of a group or private call only; a destination of `0` stays unknown. The link
    control must come from an LDU1 and be one of two forms: a Group Voice Channel User (LCO `$00`) with the Source ID
    Extension flag clear (S=0), or a Unit to Unit Voice Channel User (LCO `$03`); in both the standard format (SF=0)
    with the explicit manufacturer ID `$00`, not protected, decoded cleanly (not by an error-and-erasure retry), and
    naming a nonzero talkgroup or destination. Other link controls (other manufacturer IDs, a Source ID Extension, a
    telephone interconnect, a terminator's link control) never set it. Ranges and patterns that cover `0` (`0-100`,
    `*`, `x`) still never match a source of `0`, checked or not. A checked `0` is a talker of its own whether or not
    the list has an exact `0` row, though: after another radio on the same call it starts a new call, which a `*` or
    range row does not match. With only `*,All,B` loaded, that new call plays and is recorded. Limits:
    - The setting that counts is trunking off, not the system type: parked on a trunked system's voice channel with
      trunking off, the same rule applies. With trunking on, and on P25 Phase 2, a source of `0` stays unknown: there
      it is the form a roaming radio is sent with, and after a fresh grant to the same talkgroup or radio, for the
      same kind of call, the call keeps that grant's talker. Phase 2 never sets the restriction, but Phase 2 frames
      that are still read as part of a Phase 1 call already restricted this way are judged with it: under an exact
      `0,Zero,B` row they are muted, frames already waiting to play included. Phase 2 frames already waiting to play
      when a marked call ends before the next playout keep the verdict they were queued with and can still play, at
      most one burst.
    - DMR, NXDN, dPMR, TETRA, M17 and EDACS never match: a source of `0` is a null or reserved value there, or the
      decoder's own "not read". A DMR call for which no accepted signalling gave an identity shows `0`/`0` because
      nothing was read, and stays unknown: for example one whose voice link control fails its check (Hytera Over the
      Air Encryption ciphers it) with no voice grant followed to it. A followed voice grant can name both IDs even
      when every later voice link control fails its check; the call keeps them, and its source's row still applies.
    - It applies from the first such link control on, as for a radio learned mid-call: the start of the call plays and
      is recorded as unknown, and that part of the recording is kept. That start is the nine voice frames of the first
      eligible LDU1 (about 180 ms), longer when that LDU1's link control is missed.
      From then on it belongs to the call as a known radio does: it lasts until the call ends, and its row still
      decides the call's export when the recording closes. While the talkgroup or destination and the kind of call
      stay the same, a link control naming another radio is another talker and starts a new call, one naming no
      source (a source not read, or a special address) continues the call, a telephone interconnect link control,
      which has no source field, starts a new call, and after a missed end of transmission (no terminator, no loss of sync) the next
      transmission continues the call and keeps the restriction, as for a known radio. A link control naming another
      talkgroup or destination, or another kind of call, starts a new call whatever its source.
    - Nothing about the display changes: the call still shows source `0` with no `SName:`, and the history, the
      rdio-scanner `srcList`, unit activity, aliases and positions still treat it as no radio. The Qt/Android history
      may show such a call merged with another radio's call on the same talkgroup a few seconds apart, as it does
      for any call whose source was not read; its recording and export are still judged on its own.
    A grant that names a blocked radio is not tuned. A grant without a source is tuned on the talkgroup decision,
    and when the source decodes mid-call the audio and recording gates apply its row. A call already followed is
    never released for a radio rule: it stays tuned, and a blocked radio's audio stays muted. On P25 a followed call
    whose party is named mid-call (Phase 1 link control, Phase 2 MAC_PTT or MAC_ACTIVE) is judged again as a whole
    with that party, as the state machine judges a followed call (an allow list's unlisted private call is not
    refused there, unlike at the grant): a refusal for anything but a radio row, such as a group-list block on that
    party, a Hold neither party matches, an avoid or a skip, releases the call.
- Names are not CSV-escaped; avoid commas and line breaks in fields.
- Source labels prefer this list, then fall back to the active group list's **exact-row** label. A CSV alias
  therefore wins over an OTA talker alias learned for the same RID as the `SName:` label; the OTA alias text itself
  is kept unchanged. Source `Mode:` shows the winning row's mode when that row has policy columns and a non-empty
  `mode`; otherwise it comes from a group-list exact row, as for a plain list. A radio that neither list names has
  no source label, so neither `SName:` nor its `Mode:` is shown, even when an unnamed row decides its policy.
- Import replaces the current list. A missing or unreadable file, a read error, or an allocation failure fails
  the import and keeps the current list. All entry points accept zero usable rows as a loaded empty list.
  At engine startup a source-list load failure logs a warning and decoding continues without imported aliases.
- Qt/Android call views show the resolved source label alongside its radio ID or callsign; history preserves
  that label across sessions and includes it in text searches. Talkgroup names remain separate.
- The list is global, loads even when trunking is disabled, and is allowed with `--trunk-scan`. It survives scan
  target changes; its group-list fallback follows whichever policy table is active.
- Terminal: **Trunking → Channels & groups → Import source ID list CSV...** imports the list. There is no terminal
  clear row. Qt/Android uses the **Radio IDs** kind (`src`) and can clear the list by selecting **None**.

Example (`examples/src.csv`):

```csv
id,name,tags
1234567,Engine 21,Fire
1234568,Ladder 4,Fire
2000000-2000999,Dispatch consoles,Ops
```

Policy example (`examples/src_policy.csv`):

```csv
id,name,mode,audio,record,stream,tags
1234567,Engine 21,A,on,on,on,Fire
12345xx,Fire units,A,on,off,on,Fire
1234599,,B
9*,Test radios,B
```

## Decimal Key List CSV (`-k <file>`)

Purpose: Import decimal key IDs and values for basic privacy/scrambler helpers.

Required columns:

1. `key_id` (decimal integer)
2. `value` (decimal integer)

Notes:

- The value is stored as a 40-bit quantity (higher bits are discarded).
- If `key_id` exceeds 16 bits, it is truncated to 24 bits and hashed down to 16 bits for storage.
- Columns are read by position and each cell is trimmed. A row whose `key_id` or `value` is empty or not a decimal
  number is skipped and changes no key (`5,,70` is skipped; it does not load `70` as key 5). The import names the
  row and column (`Key file '<path>' row 3: column 2 is empty; row skipped.`), never the value.
- Extra columns after `value` are ignored (notes).
- A file with data rows none of which loads is refused whole (`Key file '<path>' has no usable row; no key was
  changed.`): `-k` stops the start, a live import or a scan row's key file fails, and the keys already loaded stay.
  A file with only its header loads nothing and is not an error. A file with some good rows loads those.
- A DMR call with no ALG ID (Basic Privacy, Hytera) takes the key its talkgroup's row names, for that call only: a
  call whose talkgroup has no row takes no other talkgroup's key, on either slot; it keys from a `-b` key if one is set
  and still loaded, else it is muted.
- A channel-map row (`keys_dec_csv`) or trunk-scan target (`keys_dec_csv`) can name a file in this format to
  override the global keyring on that row or target; see the Channel Map and Trunk Scan Target sections above.

Example:

```csv
key id or tg id (dec),key number or value (dec)
2,70
12,48713912656
```

## Hex Key List CSV (`-K <file>`)

Purpose: Import hex key IDs and values.

Required columns:

1. `key_id` (hex integer)
2. `value0` (hex integer)

Optional columns (for longer multi-part keys):

3. `value1` (hex integer)
4. `value2` (hex integer)
5. `value3` (hex integer)

Notes:

- Each `valueN` is parsed as a hex integer. For long keys, DSD-neo stores the additional parts at internal offsets.
- Columns are read by position and each cell is trimmed. `value1` to `value3` are optional but come in order: an empty
  value cell before a given one is a hole, and the row is skipped (`1A,AA,,BB`; `1A,,1111222233334444` does not load
  the second value as `value0`). Empty cells after the last value are unused (`1A,AA,,,` and `1A,AA,,,,note` load
  `value0`). A row is also skipped when its `key_id` is empty or not hex, a given value is not hex, or the key ID has
  no room in the keyring for its values. A skipped row changes no key; the import names the row and column, never the
  value.
- Extra columns beyond these (the sixth on) are ignored (notes).
- As with `-k`, a file with data rows none of which loads is refused whole and changes no key; a header-only file
  loads nothing and is not an error.
- A channel-map row (`keys_hex_csv`) or trunk-scan target (`keys_hex_csv`) can name a file in this format to
  override the global keyring on that row or target; see the Channel Map and Trunk Scan Target sections above.

Example:

```csv
keyid(hex),value0,value1,value2,value3
C197,A753BC945DE5E0F1,EC1970F8565154E6,D9DF2FAC6278FA93,B531D2CC046E93A2
```

## Vertex Key->Keystream Map CSV (`--dmr-vertex-ks-csv <file>`)

Purpose: Interim decrypt support for Vertex DMR ALG `0x07` by mapping an entered key value to a known AMBE keystream.

Required columns:

1. `key_hex` (hex key value; same representation as `-1`, optional `0x` prefix)
2. `keystream_spec` in `bits:hex[:offset[:step]]` format

Notes:

- Header row is ignored (required by importer convention).
- `keystream_spec` format matches the `-S` option exactly, read by the same parser after the cell is trimmed:
  - `bits` is decimal and must be `1..882`
  - `hex` is packed keystream bytes
  - Optional `offset` and `step` are decimal bit positions for frame-aligned application
  - A `:` field that is there must hold something (`8::AA:3` and `8:AA:` are refused), and the trimmed cell may be at
    most 511 characters
- Columns are read by position: an empty cell is a cell (`1,,8:AA` has an empty keystream cell). A row with an empty
  or malformed cell refuses the whole file, and the previous map stays.
- Duplicate keys are allowed; the last occurrence replaces earlier rows.
- Maximum rows: `64`.

Example:

```csv
key_hex,keystream_spec,notes
1234567891,49:ED0AED4AED4AED4A,Vertex sample key
0xA1B2C3D4E5,168:0123456789ABCDEF0123456789ABCDEF0123456789:0:49,frame aligned
```

## DMR Talkgroup->Key ID Map CSV (`--dmr-tg-key-csv <file>`)

Purpose: Select the decryption key by talkgroup instead of the OTA-signaled key ID. A row here is an
explicit per-talkgroup override: the mapped key ID is used in place of the signaled one for the whole
call, and unmapped talkgroups keep normal signaled-key-ID behavior. Keys themselves still come from
`-K`/`-k`; this file only picks which key ID a talkgroup uses.

Required columns:

1. `tg` (decimal talkgroup ID, `1..16777215`)
2. `keyid` (hex key ID, `00..FF`; indexes the `-K`/`-k` keyring)

Notes:

- Header row is ignored (required by importer convention).
- DMR only, and it needs the CSV keyring (`-K`/`-k`) loaded plus a known ALG ID (signaled, or via
  `--dmr-force-algid` on systems that don't signal one). Loading the map without `-K`/`-k` warns and
  does nothing. With `--dmr-force-algid`, the row is already consulted at the call's first voice LC —
  before the forced ALG ID has been written to the slot — so a mapped talkgroup is never classified
  or locked out against the key the slot happened to carry from the previous call.
- Applies everywhere a DMR call's effective key ID is resolved: voice, encrypted data bursts (PDUs),
  crypto classification, the `--enc-lockout` release decision, and sdrtrunk JSON replay input.
- Group voice calls only. Private (unit-to-unit) calls put the destination radio ID where the
  talkgroup would be, and DMR radio IDs share the talkgroup's 24-bit address space, so an individually
  addressed call or data PDU is never matched against this file. For data, the header's group/individual
  bit is recorded alongside the target so the PDU can still be classified after the header itself is
  gone.
- The OTA key ID is never rewritten: logs, event history, and the UI keep showing the signaled key ID,
  and the printed data-PDU header leads with it too, appending the override only when one applied.
- A row applies only when the mapped key ID holds the kind of key material the call's algorithm
  actually consumes: a scalar for RC4/DES/Hytera Enhanced, the AES segments for AES-128/AES-256 (P25
  TDEA needs three), or a complete, non-zero quartet for Kirisun (`0x36`/`0x37`). A key ID that holds
  material of some other kind — an AES quartet mapped to an RC4 talkgroup, a scalar mapped to an
  AES-128 one — does not apply, for the same reason an unimported key ID doesn't.
- A mapped key ID with no imported key material, or with material of the wrong kind for the call's
  algorithm, always falls back to the signaled key ID instead of blocking the talkgroup outright, so a
  typo in the key ID column — or a row that names a real but mismatched key — never silently kills
  decryption for that talkgroup.
- Console visibility of this differs by consumer: voice announces both an applied override and a
  fallback, once per call, except for algorithms that consume no keyring material, where the row is
  inert and silent (e.g. Vertex); data PDUs show an applied override in the PDU header line but stay
  silent on a fallback; crypto classification, the `--enc-lockout` decision, and sdrtrunk replay apply
  the map with no console notice either way.
- In sdrtrunk JSON replay, a map row wins over the older implicit "key indexed by talkgroup"
  convention; with no matching row, that older behavior is unchanged. This holds regardless of the
  order in which fields appear in the JSON record.
- Columns are read by position: an empty cell is a cell (`123,,7B` has an empty key ID cell). A row with an empty or
  malformed cell refuses the whole file, and the previous map stays.
- Duplicate talkgroups are allowed; the last occurrence replaces earlier rows.
- Maximum rows: `256`.
- CLI-only: there's no TUI or Android import path to load this map, only `--dmr-tg-key-csv` at startup.
  Clearing keys from the TUI clears the map along with them, with no runtime path to reload it.

Example (the key IDs are the ones in `examples/multi_key_hex.csv`; a mapped key ID with no imported
key material falls back to the signaled key ID instead of blocking the talkgroup):

```csv
tg (dec),keyid (hex)
123,02
4567,0C
```

## DMR Tier III LCN Calculator Input (`--calc-lcn <file>`)

The `--calc-lcn` one-shot tool is more flexible than the CSV imports above:

- It scans each line for the first numeric field and treats it as a frequency.
- Frequencies may be in **Hz** (e.g., `451237500`) or **MHz** (e.g., `451.2375`), always with a `.` as the decimal
  point, whatever the system's locale.
- The output is printed to stdout as `lcn,freq` CSV.
- At most 4096 frequency rows, each at most 1023 bytes counting its line ending; the limits and the grid checks are in
  [Environment Variables](cli.md#environment-variables-advanced-tuning).

### Frontend-generated scan lists

Qt/Android scan lists generate the trunk-scan target format described in
[trunk-scan.md](trunk-scan.md#qt-and-android-scan-lists). Per-system group lists use
scoped `-G`, and direct keys use scoped `-b`/`-H`/`-1`/`-R` so their activation and
mute/force semantics match standalone sessions. Key CSVs use `keys_hex_csv` or
`keys_dec_csv`; frontend generation never uses `single_key_*`.

Each generated row carries a squelch its row type takes (issue #899). A saved system's own squelch goes to its row
as the row runs it: noise on an `am` row as `auto` with the same margin, a dynamic squelch on a digital row as
`off`, and a level as whole dB from `-120` to `-1` (a level that is not a whole dB is rounded, and the list says
so). A row with no squelch of its own carries none and inherits the session's. The app starts the scan with its
Settings default as `--squelch-analog-default` (`noise+10` unless changed there), which the decoder runs on such an
`nfm` or `am` row (an `am` row runs noise as auto) while no squelch is set; the app's Advanced arguments can set the
session's squelch (`--squelch`), which those rows then run. An imported target CSV (a list whose targets come from a
file) runs the same way: its analog rows with no `--squelch` of their own get the default too
([cli.md](cli.md#analog-default-squelch---squelch-analog-default)).

The generator refuses comma, double quote and line breaks in file paths. Spaces
are supported: an options cell contains `-G "absolute path/group list.csv"`
directly, without CSV-doubling those quotes. The engine target parser strips outer
CSV quotes but does not perform RFC-style doubled-quote unescaping. Generated
files containing keys are private internal inputs and are not shared exports.

### Scoped decryption maps and companion files

The `options` column of supported conventional channel maps and trunk-scan targets
accepts `--dmr-tg-key-csv <file>` or `--dmr-tg-key-clear` for DMR rows. Map files are
resolved relative to the containing CSV, validated before installation, and restored
with the target's key/force scope on exit. An explicit clear differs from inheritance.
`--no-decryption-keys` selects an empty key set and rejects simultaneous key material.
`--key-profile-ref <opaque-id>` carries an optional nonsecret profile revision: 1 to 63 letters, digits, `_` or `-`,
not starting with `-`, written `--key-profile-ref id` or `--key-profile-ref=id`. Any other value refuses the row
(`--key-profile-ref: expects 1 to 63 letters, digits, '_' or '-', not starting with '-'`), and the trunk-scan target
check and the imports refuse it too; the value is never shown. A Qt or Android channel-map import checks every
`options` cell with the loader's option reader before it looks for any companion file, in the columns the loader
reads and with the white space the loader trims (ASCII only): a cell that reader refuses (an unknown option, a
missing value, a reference that is no reference) refuses the import, naming the row and the option
(`Channel map file 'map.csv' row 2: --key-profile-ref: expects ...`). A map the loader refuses for other row reasons
(an option its mode does not take, a duplicate option, key material from two sources) may first ask for its companion
files, and is then refused by the import's final check of the whole map.

Qt and Android channel-map imports copy referenced `keys_hex_csv`, `keys_dec_csv` and
`-k`/`-K`/`-G`/`--dmr-tg-key-csv` option files into a private bundle and rewrite their
paths. The import reads the cells the loader reads: an option file is one the loader reads as that option's value
(text inside another option's value, such as a service name holding `-K=`, is none), a key cell is its text with the
white space around it trimmed and never unquoted (`"keys.csv"` names a file with quotes in its name), and a row with
no channel slot and no options names no key file, so none is asked for. Only the file names are replaced: every other
byte of the map, the white space around a name and the line ends included, stays exactly as written. A map with an
options cell or a key cell that is not UTF-8 text cannot be imported into the app (`Channel map file 'map.csv' row 2:
-K: the file name is not UTF-8 text`, `... row 2: options: the cell is not UTF-8 text`, `... row 2: keys_hex_csv: the
file name is not UTF-8 text`); neither can a target list with such a file name (`Target list 'targets.csv' row 2:
chan_csv: the file name is not UTF-8 text`). The decoder still reads them from the command line.

A companion is found by path only when the file is certainly the one the decoder reads; otherwise the sheet asks for
it. The decoder expands `$NAME` and a `~` path component in the name and again in the path it joins from the map's
folder ([#1113](https://github.com/arancormonk/dsd-neo/issues/1113)), so a name or a folder path holding a `$`, or a
`~` that is a whole path component (`~/keys.csv`, a folder named `~`), is asked for; a `~` inside a name, as in
`keys~1.csv` or `RUNNER~1`, is part of the name. A target list and the channel maps it names are read for their
references with the names resolved first, as the decoder resolves them, so there a name whose expansion is empty or
cannot be resolved (`-K $KEYS` with `KEYS` unset, a resolved path too long) refuses the import instead of being asked
for; a channel map imported on its own asks for it. The joined path must fit the decoder's field (1023 bytes for `-G`
and for a target row's `chan_csv`, `p25_bandplan_csv`, key files and `-K`/`-k`; 2047 for the rest), name a regular file
that is not a link (the decoder opens no link at a file's own name), and read back unchanged when the copy opens it.
Only a name with no file at all beside the CSV is looked for elsewhere (in a bundle that an update replaces); a link or
any other file that is refused there is asked for. A file a target list names under two spellings (`map.csv` and
`./map.csv`) is copied once for each, each spelling's own names checked from it, and counts twice toward the bundle's
64 MiB limit. Target CSV imports also copy channel maps (including their nested
companions)
and P25 band plans. On the desktop a reference is read beside the picked file (or
wherever its path points); an Android document has no folder to look in, so the
sheet below asks for it. A CSV picked in DSD-neo's own file browser on Android
(#830) is a file in a folder, so its companions are found beside it too, under one
rule: only by a relative name, as a regular file whose real path stays in the CSV's
folder or a folder below it (for a nested channel map, the target list's folder).
An absolute path, a `../` that leaves that folder, or a link that points out of it
is not followed, and the sheet asks for that file instead; a file chosen on the
sheet is used wherever it is. Updating a stored bundle finds the bundle's own
companions by the same rule, inside the bundle's private folder.
Every copy is made in the background, outside the library, and checked there before
anything in the library changes.

When a companion cannot be resolved, the Qt import sheet offers stored library files
of the required kind, with name and row count, and **Choose a file…**. Decimal and hex
keys are separate kinds. Basename matches rank first but never silently link a file:
only a sole candidate with a matching basename is visibly preselected, and the user
can change it before confirming. Multiple candidates require an explicit choice;
same-name files of the wrong kind are explained in the sheet. Nested references and
roles have separate selection identities even when their names match. Each slot
names its expected kind alongside the reference path, so two roles using the same
path remain distinguishable. Library choices announce their plain name and checked
state to accessibility services.

If a desktop file pick identifies a stored library entry of the wrong kind, that
slot shows the expected and found kinds and becomes unresolved. The sheet stays
open with the other selections intact, allowing another pick. Android SAF
`content://` selections have no canonical local path and cannot reach this library
metadata check; document copying and bundle validation still use the host importer.

Selecting a library entry passes its private stored path to the existing bundle
stager. At each host-copy boundary, the stager converts absolute local paths to
`file://` URLs for Android compatibility; existing `file://` and SAF `content://`
references and the opaque selection identities remain unchanged.
The stager copies the file into the new bundle revision, rewriting nested paths;
it neither adopts nor moves the library entry. These independent copies let either
library entry be removed without breaking the other. The complete bundle is validated
before registration or replacing an existing map; a rejected update retains the prior
files. A map or target list and the companion files it copies may total 64 MiB, each
file at most 32 MiB. An older revision of a bundle's companions that the stored file no
longer names is removed after a replace and when the app starts, but never while the
decoder runs. Removing the bundle removes its owned copies. Target replacement and removal
remain unavailable during an active or transitioning decoder session.

`CsvImportFlow.pick()` (primary picker) and `begin()` (already selected document)
start an import, each with the host's context (the field it fills, the stored path of
a row it updates, which opening of the screen it belongs to). The file is copied and
checked in the background, so the flow's sheet shows at once with "Copying <name>…"
and **Cancel**, and nothing behind it takes input meanwhile. `finished(result,
context)` fires exactly once when the import succeeds, fails, or is cancelled, and
hands the context back: a screen closed or opened again since ignores it, and closing
the wizard, Imported files or a scan list cancels a copy still running. Cancel,
Back/Escape, scrim dismissal, and closing the primary picker without choosing a file
all cancel. Cancel answers at once, `{ok:false, error:"cancelled"}`, even when the
copy has not stopped yet (a provider can hold a copy past its cancel): "Cancelling…"
shows only until that answer comes on the next turn, and the copy stores nothing when
it does return. Imports copy one at a time, so a provider that never lets go of a
cancelled copy delays every later import (and replay copy) until it returns; that is a
known limit. A new pick is refused while a copy runs. "Import complete bundle" reads
"Importing…" while its copy runs, and the companion choices cannot change until it
answers. Each failure has its own message
(`Util.importMessage()`): too large (32 MiB for a CSV, 64 MiB for a CSV and its
companions together; a file over 32 MiB names itself and that limit even inside a
bundle), could not be read, could not be saved on this device (and, when storage is
full, to free some), not valid for its kind (with the parser's reason when it gives
one, such as `Channel map file 'county.csv' row 2: invalid mode; expected p25, dmr,
…`), changed while being replaced, the decoder still running, or the library not
saved. Rejecting a companion picker clears only that slot and returns to the
still-active sheet: it does **not** finish the import. The user can choose again or
cancel the sheet. Abandoning the flow leaves the library unchanged. The Home scan-list
shortcut changes the draft to CSV mode only after successful import, so cancellation
preserves the editor's prior draft and clean/dirty state. Cancelling the Home shortcut
leaves its new editor in entries mode with its initial clean fingerprint; closing it
does not ask to discard changes.

The file library also accepts **DMR key mappings** and **Vertex keystreams** as
separate kinds. Vertex files are used by standalone vendor profiles, not by the
standard scoped key set. See [decryption profiles](decryption-profiles.md).

## Files dsd-neo writes (not read back)

The Signal search screen in the Qt and Android app saves two CSV files with **Export detections…** and **Export
avoids…** (see [Signal search](signal-search.md#exporting-detections-and-avoids)). The History screen saves a third
with **Export…** (see [History file](#history-file)). They are for spreadsheets and scripts. DSD-neo does not import
them, and the rules in the sections above do not apply to them.

All three files:

- are UTF-8 and start with a byte order mark (BOM). Excel needs it to read non-English text correctly;
- have one header line, then one record per row, with a comma between fields and a CRLF line ending after every
  record, including the last. A quoted field can hold line breaks, so a record can span more than one line;
- write numbers with a period as the decimal point, whatever the device language is;
- put a field in double quotes when it holds a comma, a double quote or a line break, and double any quote inside it.
  Spaces and line breaks inside a field are kept as they are;
- leave a field empty when it has no value.

### Detections file

Header: `started_utc,ended_utc,ended,frequency_hz,frequency_mhz,listen_mode,identification,protocol,access,tone,site,slot,target,source,encryption,power_dbfs,noise_dbfs,range,bandwidth_hz,saved_names`

One row per detection in the history, newest first.

| Column | Value |
| --- | --- |
| `started_utc`, `ended_utc` | UTC time with milliseconds, such as `2026-11-07T14:03:22.418Z`. `ended_utc` is empty when no end was recorded (for example the app stopped abruptly). |
| `ended` | `1` when the detection has ended, `0` while it was still going. |
| `frequency_hz`, `frequency_mhz` | The frequency in hertz, and in megahertz with six decimals. |
| `listen_mode` | `am` or `nfm`: how the range listens, for digital detections too. |
| `identification` | `confirmed` (checked digital signalling), `unresolved` (a digital range that was not confirmed), or `rf-only` (an analog range, detected by power only). |
| `protocol`, `access`, `tone`, `site`, `encryption` | The detection's last values, as the screen shows them. Empty when it never had one. A TETRA site's `Main carrier` is the conventional-access main carrier the cell advertises, not a check of the detection's own frequency (see [TETRA identification](signal-search.md#tetra-identification)). |
| `slot` | `1` or `2`, empty when there is none. |
| `target`, `source` | The call's talkgroup and source, as text when DSD-neo received a name, else the number. |
| `power_dbfs`, `noise_dbfs` | Levels in dBFS with one decimal. Empty when not measured. |
| `range` | The name of the search range that found it. |
| `bandwidth_hz` | The range's bandwidth in hertz. |
| `saved_names` | The saved systems whose frequencies match, joined with ` / `, worked out when you export. |

### Avoids file

Header: `frequency_hz,frequency_mhz,list`

`list` is `permanent` or `session`. Permanent avoids come first, in their saved order, then the session avoids of the
search on screen.

### History file

Header: `started_local,utc_offset,started_utc,duration_s,type,name,talkgroup,radio_id,radio_name,system,channel,frequency_hz,access_code,tone,site,analog_mode,encrypted,emergency,message,recordings,call_kind`

One row per entry the History list shows, newest first. The search box and the filters apply, so the file holds what
you see. An empty cell means there is no value.

| Column | Value |
| --- | --- |
| `started_local` | The start in the phone's current time zone, at that moment, as `2026-11-07 09:03:22` (no `T`, no zone). Empty when the entry has no start time. |
| `utc_offset` | That moment's offset from UTC, such as `UTC+05:30`, `UTC-05:00` or `UTC+00:00`. It is worked out for each row, so a daylight saving change is right. Empty when `started_local` is. |
| `started_utc` | The start in UTC to the second, such as `2026-11-07T14:03:22Z`. Use this one in scripts. Empty when the entry has no start time. |
| `duration_s` | The length in whole seconds. Empty when it is not known: a message, a span over an hour, or a call with no known end. |
| `type` | `call` (a digital or analog voice call) or `message` (SMS, GPS, data and control notices; History's Messages). |
| `name` | The row's title as History shows it, such as the talkgroup name or service; a call that nothing names has its protocol there (`DMR call`) or `Private call`. A notice keeps its `[CRC ERR] ` or `[RAS] ` marker. |
| `talkgroup`, `radio_id` | The number in decimal. Empty when there is none. `talkgroup` is the call's target: for a private call it is the radio the call was to (see `call_kind`). |
| `radio_name` | The name of the source radio, when DSD-neo has one. |
| `system` | The saved system the session ran on (`Exploring` when you held the tuner on a frequency). |
| `channel` | The name of the scan channel. |
| `frequency_hz` | The frequency in whole hertz. Empty when not known. |
| `access_code` | Short text with a letter first: `CC 1`, `NAC 293` (the NAC is in hex), `RAN 5` or `CAN 0`. |
| `tone` | The received tone or code, such as `CTCSS 100.0 Hz` or `DCS D023N / D047I`. |
| `site` | The site line, such as `DMR · Con+ · Net 3 · Site 5`. |
| `analog_mode` | `NFM` or `AM` for an analog call, `analog` when the mode is not known (audio input), and empty for digital. |
| `encrypted`, `emergency` | `1` or `0`. |
| `message` | The row's text message and GPS text, joined with ` · ` when it has both: an SMS or GPS notice's, other notice detail, or what a call carried during it. Line breaks inside it are kept in the quoted field. |
| `recordings` | The row's call recordings, oldest first, each as the entry name that **Export as zip** gives it on Call recordings (`<folder name>/<file>`; when two recordings share a name the zip calls the second `… (2)`, and the CSV keeps the stored name), joined with ` | ` (space, pipe, space). Inside a name, each backslash is written as two backslashes and each pipe as a backslash and a pipe, so the list splits without a doubt: split on a pipe that has a space on both sides and is not preceded by a backslash, then undo the escapes. Empty when there is none. |
| `call_kind` | Who the `talkgroup` column's target is: `talkgroup`, `radio` (a private call to that radio), or `unknown` when the decoder did not say. Empty when there is no target. Added last, so files and scripts that read the columns before it are unchanged. |

Limits:

- There is no protocol column. History does not record one, but the `site` text starts with the protocol when a site is
  known.
- Voice rows carry no CRC state.
- Values are never cut. A value longer than a spreadsheet's cell limit (Excel's is 32,767 characters) is up to the
  spreadsheet to handle.
- `started_local` uses the phone's time zone at the moment you export. After the phone moves to a new time zone, old
  calls show in the new zone; `utc_offset` says which offset each row has, and `started_utc` does not change.

### Opening them in a spreadsheet

- Excel: on a computer that uses a decimal comma (much of Europe), a double-click can open the file in one column or
  misread the numbers. Use **Data > From Text/CSV**, set File Origin to 65001: Unicode (UTF-8) and Delimiter to Comma,
  then choose **Transform Data** and change the number columns' type with **Using Locale…** set to English (United
  States), so `451.250000` stays a number.
- LibreOffice Calc: open the file, and in the Text Import dialog set the separator to Comma and the **Language** to
  English (USA).
- History `started_local` is written as `yyyy-MM-dd HH:mm:ss` so that Excel, Google Sheets and Numbers can read it as a
  date and time (the evidence for Sheets and Numbers is weaker than for Excel). LibreOffice Calc keeps it as text unless
  you tick **Detect special numbers** in the Text Import dialog or set the column type to **Date (YMD)**.
- Excel, History file: to keep a message with line breaks in one cell, use **Data > From Text/CSV**, choose
  **Transform Data**, open the Source step's settings and set **Line breaks** to **Ignore quoted line breaks**.
  **File > Open** and Excel's older Text Import Wizard can split such a message across rows. A narrow column can show
  `frequency_hz` as `8.51E+08` until you widen it; the value in the cell is exact.
- Python: open the file with `encoding="utf-8-sig"`, so the BOM does not become part of the first column name.
  pandas' `read_csv` already handles it.

The Signal search times are written as `2026-11-07T14:03:22.418Z` text, which spreadsheets may keep as text rather than
a date. In the History file, `utc_offset` and `started_utc` are for scripts; `started_local` is the one for reading in a
spreadsheet.

### Spreadsheet formulas

A spreadsheet runs a cell that starts with `=`, `+`, `-` or `@` as a formula, and the text columns hold what a radio
sent, so a hostile transmission could try that. To lessen the risk, DSD-neo puts a leading `'` in front of a text value
that starts with `=`, `+`, `-`, `@`, a tab, a line break, or the full-width forms of the four symbols. Numeric columns
are never changed: a plain number such as `-47.2` is read as a number, not a formula, and the other non-text columns
hold only fixed words or digits.

This is a mitigation, not a guarantee:

- The `'` can show in the cell in some spreadsheets (it does in LibreOffice and probably in current Excel).
- A value that starts with a space before a formula character is not changed.
- Saving the file again from a spreadsheet, and opening that copy, can turn such a cell back into a formula.

Treat an export from a busy band as untrusted data, as you would any file you did not write.
