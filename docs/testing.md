# Testing Policy

DSD-neo uses automated tests, static analysis, sanitizers, and fuzz smoke tests
to reduce regression and security risk.

## Test Suites

Signal search's detector, tuning lifecycle, provenance, native journal and Qt tests
are described in [Signal search verification](signal-search.md#verification-and-measured-limits).
Its manual hardware benchmark is deliberately outside CTest: automatic tests never
claim an attached SDR. Report acquisition, measurement/identification, UI and transport
latency separately; desktop synthetic tests do not establish Android screen-off performance.

`ENGINE_SIGNAL_SEARCH` controls the real-time millisecond clock independently of the decode clock. Its capture
timestamp advances during a read to reproduce the producer/consumer ordering that must not declare fresh input
stalled; it also covers a timestamp ahead of now and the ten-second stall boundary without sleeps.

`UI_MENU_SERVICES` models all three gain-coordinator results: no scan, a target overriding the configured gain, and
an inherited gain applied immediately. It checks the saved default, the effective gain and whether a receiver
restart is needed; the shared scan stub uses the fixture's published scan fields to select each result.

The CTest suite includes focused tests for:

- runtime configuration, CLI parsing, rings, hooks, shutdown, and telemetry
- platform audio concealment, atomics, files, and timing primitives
- DSP filters, demodulators, CQPSK timing/carrier recovery, resamplers, SIMD helpers, and symbol paths
- IO capture/replay metadata, UDP/TCP metrics, RTL/Soapy controls, and retune
  behavior
- protocol behavior for DMR, M17, NXDN, P25 Phase 1/2, and trunking state
  machines
- FEC block-code helpers
- crypto helpers such as AES OFB
- core audio, CSV import, key handling gates, frame logs, and state init
- terminal UI menus, hotkeys, prompts, history, and meters

Cost counters count calls through the linker's `--wrap` (calls, lookups and reads a healthy path must not make). They
run as count-only CTest entries of their own, the same executables with `--cost`: `ENGINE_SCAN_TIMING_COST` (the
healthy `-Y` pass and its timing tick) and `APP_COMMAND_QUEUE_COST` (the idle drain's resolves, default-policy runs and
session lookups). `ENGINE_SCAN_TIMING` and `APP_COMMAND_QUEUE` run the same cases for their behaviour alone. The
gate-word load count in `IO_RTL_RETUNE_PREPARE` is taken by the test build's own counting type, not through a wrap, so
it is checked whenever that test runs; on GNU/Clang Linux builds the test also wraps `dsd_sleep_ms`, so a build that
may use LTO (below) disables it with the rest.

### Two programs in one test

`tests/test_support/second_process.h` starts a test again as a second real process on every system (its executable on
Windows, `fork()` with the close-on-exec descriptors closed on POSIX) and lets the two take turns through marks (empty
files) instead of sleeps; it can also kill the second one and, on POSIX, stop it. `PLATFORM_FILE_LOCK_*` is the example.
`fork()` copies what the first process has in memory, so a second one that is to share managed files is started before the
first calls `dsd_managed_share()`. `tests/test_support/managed_folder.h` makes a config folder with managed files and reads
the leases in it; `managed_host.h` adds a program that runs whole sessions on them (`ENGINE_MANAGED_*`).
Those cases, `CORE_MANAGED_SHARE_*`, `ENGINE_MANAGED_*`, `APP_CONTROL_IMPORT_CHANGE_*`, `PLATFORM_PRIVATE_DIR_*` and
`PLATFORM_FILE_REPLACE_*` run one per CTest entry: what the file system or the user cannot show (no locks, no modes,
root) is printed as "NOT CHECKED" and reported as skipped, never as passed, and
`tests/test_support/file_system_probe.h` asks the system itself for that, so a fault in the code is no skip. Under Wine
the list cases of `PLATFORM_PRIVATE_DIR_*` are skipped, since Wine keeps no protected lists; only a real Windows runs
them. `APP_CONTROL_IMPORT_CHANGE_TIMES` prints how long 20 imports take, and with `DSD_NEO_TEST_TIMES` set 200.

### `--wrap` tests in a build that may use LTO

`--wrap` redirects only the calls the linker resolves itself. With link-time optimization the library objects reach the
link as compiler IR, and a call inlined or resolved inside the optimized program never meets the wrap: the test runs the
real function where it meant its double, and a cost counter reads 0 whatever the code does. In a Release test build
with `DSD_ENABLE_LTO` on, 41 of the 85 `--wrap` tests failed (`YSF_DCH_DECODE` crashed reading through a dibit buffer
its double never needed), and the rest passed only where nothing was inlined across a wrapped call. So in a test build
that may use LTO every test that runs a target linked with `--wrap` is disabled: CTest lists it as not run (Disabled)
and does not fail, and configure prints how many. `tests/CMakeLists.txt` decides that build fail-safe:
`DSD_ENABLE_LTO`, `CMAKE_INTERPROCEDURAL_OPTIMIZATION` or any `CMAKE_INTERPROCEDURAL_OPTIMIZATION_<CONFIG>` on, or
`-flto`/`-flto=...` as an argument (split with `separate_arguments`, so tabs count) in `CMAKE_C_FLAGS`,
`CMAKE_CXX_FLAGS`, `CMAKE_EXE_LINKER_FLAGS` or any configuration's variant of them, sets it for every configuration.
There, and only there, `tests/CMakeLists.txt` includes `cmake/TestLtoWrap.cmake`, which replaces `add_test()` with one
that passes each argument to the built-in as it was given and records the targets the test runs: its first `COMMAND`
word when that is a plain target name (an interpreter or tool path is not), and every `$<TARGET_FILE:...>` in its
arguments, which is how a driver script names its executable. `dsd_neo_test_lto_wrap_apply()`, last in the file,
disables each test that runs a target whose own `LINK_OPTIONS` or `LINK_LIBRARIES` carry the `--wrap` option
outside a generator expression: an item that starts as a linker option (`--wrap...`, `-Wl,...` or `LINKER:...`) with
`--wrap` among its comma-separated arguments. A library path starts as no option, so one that merely holds the text
(`.../lib--wrapper/`, `.../rtl:--wrap=x/`) does not count. `TEST_LTO_WRAP_PLAN` runs in every build: it configures a probe
project with and without the module and checks that the registered commands match (an empty argument, `;`, a quote, an
unpaired `[`, the words `CACHE` and `PARENT_SCOPE`, and a tool path holding `=`, `[` and `]==]` included) and that
ctest's own listing (`--show-only=json-v1`) holds exactly the tests running a wrapped target, directly or through a
driver, disabled. A target whose `--wrap` options are a generator expression (`dsd_neo_test_wrap_condition()`,
`RUNTIME_RDIO_EXPORT` and `RUNTIME_CONFIG_USER`) drops them in an LTO configuration itself and keeps running its other
cases. Over-disabling is accepted: no preset or CI job builds the tests with LTO; a distribution package built with
`-flto` in its flags and a test step is the build this covers.

Run the default test suite with:

```sh
cmake --preset dev-debug
cmake --build --preset dev-debug -j
ctest --preset dev-debug --output-on-failure
```

### Data-event CRC integrity

`DMR_MASS_REGISTRATION` sends C_BCAST MassReg PDUs through the real decoder and checks the printed 24-bit target,
including zero, both byte boundaries, mixed high bytes, and the full-width gateway identifier. The field follows
[ETSI TS 102 361-4 V1.11.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/10236104/01.11.01_60/ts_10236104v011101p.pdf),
Table 7.76. CRC-failed and uncorrectable PDUs print no target, including with relaxed CRC enabled.

`DMR_EVENT_CRC` exercises real header, assembler, application decoder, history and event-file paths:
strict rejection, marked relaxed recovery, header-chain failures, encrypted notices, UDT text detail
lines, slot isolation and clean subsequent packets. Its RAS cases build BPTC-encoded bursts with the RAS
reserved bits (a data header, UDT, a DPF 15 chain, confirmed rate-1/2 blocks, an MBC grant whose header and
continuation both go through the real burst handler, so its channel-learning notice carries the MBC's
provenance, and a voice LC header) and pin the exact provenance bits: `[RAS]` at ordinary severity for RAS
alone, `[CRC ERR]` once any check fails, and no RAS at all under the separate relaxed-CRC configuration,
which never accepts RAS. Its unchanged MNIS LRRP vector comes from
[DSD-FME issue 283](https://github.com/lwvmobile/dsd-fme/issues/283).
The 46 received octets end in CRC `0FE81D14`; the two extra zero octets in that issue's dump are buffer
fill. The former CRC span computes `FF38D9C7`, while the corrected span matches the transmitted value.
A one-bit payload mutation must not publish in strict mode. With `-F` and `-L`, the clean captured MNIS
packet must append exactly one location row, while the CRC32-failed packet must append none.
The same vector behind a RAS-accepted standard header, extension or both must append one row with source
`00000000` and an anonymous notice (discussion #980); the cases that change any one condition of that
exception (header sequence, another burst on the slot between the packet's bursts or one the decoder missed,
opcode, an RC4-decrypted packet, outer scope, document layout or length) must append none. The confirmed,
Basic Privacy encrypted packet the RAS system in discussion #980 sends (standard header, BP encryption header and
MNIS header all RAS-accepted, rate-3/4 blocks encoded through the trellis and sent through the burst handler) is
admitted the same way, at the document's own point, as are its rate-1/2, rate-1 and unconfirmed forms, lane 1 and air
slot 2 on the single-slot lane (the fix names air slot 2); each case names the one notice it gives and its CRC flags,
and checked and failed headers go through the burst handler too. A block accepted as RAS or failed (behind checked headers too), a DBSN out of
position, a retry, a fragment, a failed standard, encryption or MNIS header, RC4 behind RAS headers (its clean control credited), an encryption header that is
not BP or follows the MNIS one, no key and every other BP key keep it without a position. A separate check walks the
BP key table through the decoder's own type classifier: no pair of keys turns an LRRP report or response type into
another under the MNIS service octet. Each case that
reaches payload dispatch must still complete its packet and give its notice with the position withheld, so it fails on
the condition it names: a ciphertext that decrypts to the report gives a position with clean headers. Blocks that look
like an MNIS packet behind another MFID's extension give none, behind a RAS header or clean: only an admitted MNIS
header selects Motorola's CRC32 span, so their CRC32 fails. The cases the packet assembly refuses before dispatch (a
second extension, a block before the announced extension, an encryption header after the extension, another burst on
the slot or one the decoder missed, a new symbol timeline or carrier) drop the packet and must give no notice; an armed
SACK that announced no extension is dropped by it and gives only the response header's notice.

`DMR_BLOCK_ECB_COVERAGE` sends zero-MI AES-128 and AES-256 (ECB) MNIS LRRP packets behind a Motorola encryption
header through the burst handler, in strict mode and with `-F`, and checks the history row, the position feed, the
slot string and the `-L` file. A packet whose last ECB block read holds the octet Motorola's CRC32 leaves out and a
CRC32 octet, and one whose document runs into a block never received whole (one rate-3/4 block), give the
encrypted-packet notice and no position; a document that ends with a block inside the CRC32 span, and the straddling
block in a confirmed packet whose every CRC-9 passed, decode and publish; the confirmed packet with one failed or
RAS-accepted CRC-9 gives nothing in strict mode and the encrypted-packet notice with `-F`. BP and RC4 on the same
shapes decode as before. Defined short data whose header declares 32 bits of padding after one encrypted block of text
pins the decided limit: the read range is the checked length, which reaches into a block never received whole, so it
gives the encrypted-packet notice in both modes. `DMR_BLOCK_CRYPTO` pins the rule at the decrypter: whole covered
blocks only, the CRC32 span and the CRC-9 octets together, an empty cover or read range decrypting nothing and
leaving the payload as received.

`DMR_RAS_SIGNATURE` pins the RAS signature (`dmr_ras_signature()`) per burst layout (eligible types, any nonzero
reserved value, the distance gate of 4, a failed standard check, the Hytera 0x68 exclusion only where byte 1 is a
FID or MFID, PI with FID 0x10 only) and runs BPTC-encoded bursts with chosen deinterleaved bit errors through the
real burst handler. A clean non-RAS CSBK whose errors the ordinary extractor turns into reserved value 4 with a
failed CRC (bits 1/12/31/42, whose codeword lies at distance 5, and 1/12/136/162, which decodes to none) is a
failure under `-F` and not dispatched; the 1/2/16/17 miscorrection likewise. A RAS CSBK is accepted clean and at
distance 1 to 4, dispatching the codeword's payload where the extractor's is wrong (bits 29/74/75/90), and not at
distance 5 or without `-F`. A RAS voice LC header carrying another LC's RS(12,9) parity, one symbol away, is never
RS-corrected into that LC: a failure without `-F`, the original LC as RAS under `-F`, and no TDMA proof either way.
Bits 1/12/102/151 make the extractor read reserved value 4 and a wrong octet while the nearest codeword is the
original R = 0 one at distance 4: a non-RAS CSBK is then dispatched without `-F`, unmarked, and proves TDMA; a voice
LC with one RS symbol error goes through ordinary RS correction and publishes its call; a CSBK whose CRC fails is a
plain failure under `-F`, never RAS.
The error patterns behave the same on any codeword (both decoders are syndrome decoders of linear codes).
Its keyed cases cover the RAS keyed check under the default access key in the burst handler: a Capacity Max C_ALOHA
as received is a checked CSBK in strict mode, under `-F` and with the relaxed default alone (unmarked, TDMA proof, the
site noted in the received identity record, still one RAS signature), and with one check bit changed it takes the old
RAS path in each; channel errors to distance 4 still verify, while a payload bit changed before encoding, distance 5
and R = 0 never do. Every excluded layout is sent with the check the default key would give it (a non-Motorola PI, a
Hytera CSBK and voice LC, a CSBK and voice LC of FID 0x08, a terminator of FID 0x10 or 0x08 or under the voice header's
mask, MBC headers, data headers of a reserved (4, 12) or the proprietary (15) format, USBD) and stays unverified;
so does a keyed C_ALOHA under an outer failed scope, which decodes but notes no site. A keyed confirmed data header and
data terminator (TD_LC) are checked in both modes, and a FID 0x00 voice terminator ends its call with the final reason
and proves the group the open call names, no other (issue #1139). Made-up PI
and voice LC headers with keyed checks (computed by an independent reference implementation of the check) give a
trusted PI and a published, unmarked call whose encrypted form drives the encryption lockout. `DMR_RAS_MAC` unit-tests
the check itself: the permutation derived again from the key, the eight distinct CSBKs of a Capacity Max control
channel (all fail the standard CRC and match), every single-bit change, and the made-up vectors.
`DMR_EVENT_CRC` follows a made-up keyed TV_GRANT without `-F` with no RAS mark on the call, and one keyed with another
key only under `-F`, marked RAS.
`DMR_RAS_DETECT` sends the same bursts for carrier-level detection: two signatures confirm RAS with or without `-F`
(the notice once, only without it), bursts that are no signature or of no carrier never count, and the reset and a
BS colour relock forget the evidence; each other reset point is pinned beside the received identity test of its
module (see the received identity record in `docs/code_map.md`). `DECODE_IQ_DMR_T3_RAS_CC_DETECT` replays the RAS
control channel without `-F`: every CSBK verifies under the default access key, so it requires decoded C_ALOHAs, no
notice and no RAS acceptance, and `DECODE_IQ_DMR_T3_RAS_CC_DETECT_IDENTITY` replays it in process with the received
identity's two RAS notes wrapped at link time, requiring the carrier confirmed RAS with `DSD_RXID_DMR_RAS` set and
`DSD_RXID_DMR_RAS_UNVERIFIED` never noted (the notice's transitions, a verified-only carrier, a later miss, either order, an
excluded layout, a miss of no carrier, the reset and a strict row, are pinned in `DMR_RAS_DETECT`); `DECODE_IQ_DMR_T3_CC` and
`DECODE_IQ_DMR_POLARITY_AUTO` are its controls and must never print it. `DECODE_IQ_DMR_T3_RAS_CC_STRICT` replays it
without `-F` too: its base station's signatures come before its first short LC, so each of the 15 complete C_SYS_PARMS
short LCs it holds recognises the network as Capacity Max and reads network 1, site 1 as sent, none the standard
numbering's 2 and 2, and no RAS acceptance is printed. Its CSBKs verify under the default access key, so
`DECODE_IQ_DMR_T3_RAS_CC_KEYED` requires, still without `-F`, 32 checked Motorola C_ALOHAs naming Capacity Max and no
`-RAS` or CRC error.

`CORE_EVENTS_STAGED_PAYLOAD` checks that data-notice staging is independent of active-call enrichment.
`CORE_GPS_LRRP_CRC_GATING` checks that the real GPS decoders keep a CRC-failed fix out of both their position
text and the location file (issue #800), with slot isolation and both file date formats; the LIP vectors follow
TS 102 361-4 Table 6.79 and TS 100 392-18-1 Table 6.1. `DMR_USBD_LIP_LRRP_CRC` runs
BPTC-encoded USBD LIP bursts through the real burst handler in strict and relaxed/RAS modes, checking
decoded coordinates, file rows, CRC-flag restoration, and that strict mode decodes no CRC-failed USBD and
leaves an active call unmarked. `DMR_FLCO_MONO_CRC_SCOPE` covers the mono-mode CRC carry for every
provenance value, and `DMR_LIP_CARRIERS` covers UDT and UDP-carried LIP. `DMR_EMBEDDED_LC_CHECKSUM` checks,
under strict CRC, `-F` and the relaxed-CRC configuration, that an embedded talker alias or GPS LC whose 5-bit
checksum failed applies nothing and marks nothing, abandons the alias being assembled (so old text cannot
reappear over a later gap), and that an LC which failed its check refreshes no scan hold.
`DMR_T3_SM_RETURN_TO_CC_MATRIX` carries a RAS grant's provenance to the call it publishes at voice sync, on
either slot, and clears it on release.
`DMR_LRRP_EVENT_CRC_GATING` checks LOCN (including the short-data entry point) and UDP ports 4001/49198
against the event CRC verdict, including the LRRP suppression summary (`CRC ERR` or `RAS`) and clean rows.
`DMR_LRRP_CRC_GATING` remains the token-level counterpart over `dmr_pdu.c`. `FEC_BPTC_RS` and
`DMR_LC_RS_VERDICT` pin RS(12,9) rejection of root-less, multiple-root and residual-syndrome words.

The MNIS coverage follows the independent
[node-dmr-lib assembler](https://github.com/rick51231/node-dmr-lib/blob/2a6579e3d3af8f0fde529028962d8fa0e89d2d1d/src/DMR/Util/DataBlock.js):
omit the first three proprietary-header octets and the octet immediately before CRC32; the stored
header already excludes CRC16. This is proprietary-format evidence, not an ETSI definition of MNIS.
Ordinary DMR CRC32 and the separate UDT header/message CRC16 domains follow
[ETSI TS 102 361-1 V2.6.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/10236101/02.06.01_60/ts_10236101v020601p.pdf),
§§8.2.2 and B.3.8–B.3.9, corroborated by
[node-dmr-lib CRC32](https://github.com/rick51231/node-dmr-lib/blob/master/src/Encoders/CRC32.js)
and [MMDVMHost CRC-CCITT](https://github.com/g4klx/MMDVMHost/blob/master/CRC.cpp).

`P25_P1_MDPU_HELPERS` covers both packet rates, header versus packet failures, and CRC9-only failures
with a passing packet CRC32. Those domains are distinct in
[TIA-102.BAAA-A](https://qsl.net/kb9mwr/projects/dv/apco25/TIA-102-BAAA-A-Project_25-FDMA-Common_Air_Interface.pdf),
§§6.2–6.4, and independently in
[SDRTrunk's confirmed blocks](https://github.com/DSheirer/sdrtrunk/blob/master/src/main/java/io/github/dsheirer/module/decode/p25/phase1/message/pdu/block/ConfirmedDataBlock.java).
`CORE_CALL_ALERT_HISTORY` covers marker placement, warning severity, long notices, detail lines and
delayed/reacquired voice history, plus the `[RAS]` marker and its escalation: a failure on a RAS call
swaps the staged row's marker on re-render and a committed row's in place (also at full row capacity),
a reacquired failure merges into a RAS row as `[CRC ERR]` with a matching `Reacquired:` line, a scan
channel labelled `[RAS]` is never taken for a marker, and late detail appends nothing to `-J`. `API_SERVER`
pins the feed's `crc_invalid`/`crc_ras` flags. Strict suppression is decoder policy, not a specification
requirement for passive-receiver user interfaces. A failed standard CRC can also be intentional:
[Motorola's private-CRC patent](https://patents.google.com/patent/US8914699B2/en) and
[independent RAS documentation](https://cwh050.mywikis.wiki/wiki/Restricted_Access_to_System) explain why
suspected RAS is marked `[RAS]` -- unverified, neither asserted to be corrupted nor authenticated -- rather
than as a failed check. On a RAS system the bursts whose check RAS keys (CSBK, link control and data headers; MBC headers by one other
decoder's reading) fail the standard check, so marking them as failures would leave the marker no signal (discussion #602). A data
packet's own CRC32 behind such headers can still match, as it does in the captured MNIS packet; the decoder recomputes
it for every packet. `DMR_EVENT_CRC` pins the one position taken from a packet whose CRC32 matched, an MNIS LRRP report
admitted anonymous under a strict header sequence and document layout, and every case around it that stays withheld
(discussion #980), in strict mode as well. It also pins issue #1139's IPv4 LRRP report behind a data header and
terminator keyed under the default access key: credited to its radio in both modes, anonymous when the IPv4 source is
another radio, `Position suppressed (RAS)` behind another key's header, withheld on a failed CRC-9 or CRC-32.

### Commands during MBE playback

`APP_COMMAND_QUEUE` (`test_playback_*`, `test_refused_requests_are_answered`) sets `playfiles` 1 and walks every command
id up to 2000: all but the test's own list must be refused with `Not available while files play` and leave the options
and the state as they were, so a new command that playback should take is added to that list as well as to
`k_playback_command_ids`. Each listed command is checked to apply, and each retained result is checked for a refusal
under playback and under Signal search. A test that records what `-r` plays starts the recording before it sets
`playfiles` (`start_recorded_playback()` in `CORE_WAV_JOURNAL`).

### Known-key MBE playback

`CORE_KEY_DIRECT` also checks recovered AMBE plaintext for all-zero RC4, AES-128 and AES-256 keys through CLI,
typed live commands and legacy live commands, in both slots. `UI_KEY_CLEANUP` observes production volatile erasure
while handler and TYT buffers are still alive. `CORE_KEY_DIRECT` also runs the `--tetra-key` grammar (an 80-bit key
naming its algorithm, a TEA1 reduced key with its channel, the 16-key table and what replaces what) and captures the
CLI's output to check that neither a loaded nor a refused key is ever printed.

`UI_QT_ANDROID_HOST` runs Android host lifecycle publication with a desktop transport fixture, the engine-busy decision
a backup restore waits on (every service state but IDLE, or the engine atomic, is busy; asking never refreshes the
host), and the backup's document dispatch: a `content://` reference goes to the platform transport (stubbed), a file URL
or plain path to the base host's copy, a stale destination is removed before the platform copies, and a copy reported
without its file fails. The file browser's dispatch (#830) runs against a `FileBrowser` stub with a record queue: each
request reaches it with its arguments, records settle their live request once in order, and a retired request is
cancelled there once and its record dropped. It links the real recording store (`DSD_NEO_TEST_HOOKS` on, for its pass
hooks), so a share queued behind an export is shown held in the store until its copy is made. GPS roaming's host API
(#786) runs there too: the `LocationStream` record polled only while the feed is started, reported once per change with
`fixAtMs` on the host's clock and malformed records refused; the stop generation and foreground epoch read at each call,
never on a poll; each start status's own failure text (`platformStartDecoder()` returns the status); a start with an
expectation refused superseded at once, by the service's record or, unrecorded, at its grace, never as a failure; a
negative expectation refused as a start error; `retireRoamAttempt()` before and after the commit and never on a stale
attempt; the stream update emitted after the tick's session record; and `stopForSwitch()`. The `ANDROID_*_JVM`
tests run production Android Kotlin on the plain JVM, without an Android build or emulator, one suite of
`tests/android/run_jvm_tests.py` each (`--suite <name>`, repeatable; all suites by
default): `ANDROID_LOCATION_JVM` runs the location broker and geocoder queue with deterministic platform stubs,
`ANDROID_DECODER_STATUS_JVM` runs `DecoderStatus.kt`, the notification status record's reader, with no stubs, and
`ANDROID_SCREEN_POLICY_JVM` (the `screen` suite) runs the screen modes' policy and pure adapters (`ScreenPolicy.kt`,
`ScreenController.kt`, `ScreenWake.kt`, `StatusFeed.kt`, `ActivitySlot.kt`, with `DecoderStatus.kt`, and the #782
screen trace `ScreenTrace.kt` with `HostRecordText.kt` and `ActivityTrace.kt`) with no stubs at
all, so an `android.*` import in any of them fails the compile, then `ScreenLocks.kt` (with `ScreenWake.kt`) on its own
against a `PowerManager` stub that models reference counting and the screen's interactive state.
`ANDROID_DOCUMENT_TRANSFER_JVM` (the `document_transfer` suite) runs `DocumentTransfer.kt`, the backup's bounded
document copy, with no stubs (a source exactly at the cap and one byte over it around the chunk boundaries, an empty
stream, read and write errors, and the sticky teardown abort), then `DocumentCopies.kt`, the Android glue around it,
against a `ContentResolver` stub that plays the document providers: the declared size refused before the open and the
counted cap when the size is unknown, wrong or its lookup fails, `wt` then `w`, the trim after every save (a provider
that ignores the `t` included) and the sync before close, a pipe neither trimmed nor synced, a failure once open
closing the document with an error (a pipe's write failure included) and deleting it, never before, and the abort
cancelling a held size lookup, a held read open and a held write open (with no `w` retry), skipping the delete, and
refusing later transfers without a provider call. A failure on the device's side of a copy (a missing destination
directory, a rename that cannot land, a write through `LocalOutput`) reads `LOCAL_FAILED`, and the suite first checks
that `DecoderHost::DocumentCopy` and `DocumentTransfer`'s codes agree. The import copies (issue #832) run against the
same stubs: one name-and-size lookup published before the open (a failed or null lookup still copies), the caps, a
cancel before the start, in a held lookup or open and between chunks (`CANCELLED`, nothing left), a cancelled request
refusing its later copies until it is forgotten while another request runs on, progress, a full disk (`ENOSPC` as an
errno or a message) reported apart, and the abort answering `FAILED`.
Call recordings (issue #708) have three suites. `ANDROID_RECORDING_PLAYER_JVM` (`recording_player`) runs
`RecordingPlayer.kt`, the player's state machine, with no stubs against a fake player, opener, focus, clock and
scheduler: an invalid request refused leaving the play running untouched (R63; R70: every rule the host checks, an
empty path, two SINGLE items, PARTS of two calls, a hole in the calls, calls going back, the path-only play;
`run_jvm_tests.py` checks that both of RecordingPlayback's play() entries call validRequest() before begin(), and that
its pauseFor, resumeFor and stopGeneration go through PlayPauseTaps.scoped(), R73), a pause or the background while
preparing, focus denied or lost, completion, seeks before the player is ready, a replaced player's late callbacks, and
for the History playlist (issue #909) the order across calls and parts, the gap and its frozen reading, Next and
Previous (3,000/3,001 ms, a later part, the first call, the gap, while paused with the deadline unchanged, and a Resume
while the next call opens whose focus is refused ending 10 minutes from the
pause, and one pressed 0.2 s before the deadline whose part prepares after it: granted, it plays; refused, it ends
then), skips of gone, changed and damaged recordings first, middle and last, per recording and in both directions (A
good, B all failed, C good), all failed, a player-wide error, the queue let go at the end (finished, stopped, timed
out, unplayable, the host's own stop) with the terminal record unchanged after a later publish, a start played only from
its acknowledgement (held: not playing, the position still; a held start reading starting (5), with Pause and seek, for
a first start and for a part opened paused; a resume just before the deadline then a focus loss keeping the old
stretch; Stop, Next or a sheet play before it leaving the start unmade and its late acknowledgement ignored; a failed
start a player failure; the 3,000 ms rule from the acknowledgement; during a held start the reading starting (5) with
Pause and seek, the session buffering, a Pause taking it back unmade, and a headset tap in the phases suite pausing it;
a held start failing as the player's at 10 s with the focus given back, one acknowledged at 9.9 s playing, a late
acknowledgement ignored, a Pause before the expiry taking it back; a held seek leaving the confirmed position and its
clock until its completion, publishing nothing until then, a superseded seek's completion landing nothing, and
Previous reading the confirmed position; a seek taking a pending start back and asking again,
the old acknowledgement stale and the new one playing from the target; the next part's start posted only once the
outgoing player's held silence comes, the watchdog ending a play whose silence never comes, five Next with the silence
late starting only the last candidate once, a player never started asked for none, a sheet play replacing a sounding
playlist starting on its silence or failing at 10 s without it, a silence outliving a finished end and a Stop so the
next play waits for it, Stop, the host's stop, a lasting focus loss and a player failure each pausing a sounding
player and asking for its silence, an ended owner thread taken as silent, and a wait failed at its watchdog not
waited for again), each move
making only the candidates it tries (N calls or N parts played make N, Previous from the last call one;
`candidatesMade`), a candidate that prepared and failed
before it played continuing its move (Previous from C with B failing: A plays; Next from A: C opens with no gap), a part
opened after one that failed while it played reading 0 and unknown (Previous then going to the call before, and the gap
naming the part that played), the skip notice on the call a part played on after the skips (A skipped, B plays, C opens:
none; a call's own parts adding up; never the gap after the call the skip happened on), queued items with a negative
size refused and only SINGLE opening unchecked, by its mode, the refusal count moving on each refused focus request, the
recheck list across Stop and replacement, the state/action table row by row (a command a state forbids is dropped),
interruption with a system Play and with the app's Pause, noisy in each state, the 10-minute deadline with a clock jump,
a late task and deep sleep (the screen turning on ends it, `onAwake()`), play tokens (Pause and Resume for the item in a
gap with no player after its last part failed, no seek there), task ids and focus epochs against late callbacks after
Next, Previous, Stop and replace, promotion before and after the play, refused, timed out and late, PARTS's failure rule
and duration 0, a throwing player factory, a prepare that never answers (skipped at 10 s in a playlist and in PARTS,
where part 2 then plays, Failed alone, none at 9.9 s or after a move, its late prepare ignored, and a Resume pressed in
time waiting on across a hung part or a fast error to a part prepared after the deadline, which plays, ending finished
when every remaining part fails, "timeout" when refused), each player's own thread (a fake setup held, run late, failed
or refused: a setup stuck in a read failing its part at 10 s with Stop working meanwhile and the late results released,
every part stuck ending "unplayable", a result after a move released, a prepare answering before the result, an error
before it, SINGLE and PARTS on the same path, and a player that cannot be made on its thread, a thread that cannot start
and a refused hand-off ending the play), a stuck setup holding only its own thread, at its timeout or when Stop or Next
leaves it (the next item and a later sheet play set up at once, never failing; a hung prepare is not counted as stuck),
at most two threads let go still running at once, counted until they end (a third open waits with no player made: it
goes on when one ends, and times out and is skipped one at a time when both are stuck; a stalled prepare dropped by its
timeout whose release is held stays counted, two of them make the next open wait until one release returns, and a thread
dropped during its setup then released counts once; a completed part counted before the next part opens, so a Stop with
releases out leaves two, never three; a setup done but not delivered counts until it lands; Stop drops the wait; five
Next then five Previous fail nothing, with every setup in flight, with releases ending at once, or with every release
held until after the burst and returning one by one, the waiting open going on at the first), a prepare timeout past a
paused deadline ending "timeout" at once, a setup's gone file rechecked when its result comes after Stop or Next,
Previous while a part opens opening it again (deleted meanwhile: skipped), no player ever reused (a completion around a
Previous, in either order, never reaching the new pass; Previous in the gap opening the call again, and staying paused
in a paused gap; an error from a part completed or left reaching nothing; the next part handed off before the completed
one is released; Previous on a recording deleted while it played skipping it for the call before, also from the last
call; the last played part named at the end after a gap and the skips that followed it, R81), a resume from the paused
gap or the focus back while the next part opens keeping the paused stretch until a part plays (paused again 600.05 s
from the first pause: "timeout"), and `FocusRequests` (only a granted focus request kept; a refused one given back at
once, every time). A second build of the same suite runs `PlaybackServicePhases.kt`, the playlist service's order, with
`PlaybackServicePhasesTest.kt`: a PROMOTE for a current, a settled and a foreign-token request, at most one start
outstanding (join, hand-over), a stale PROMOTE while another playlist owns, stale transport before and after the end,
the retire check after every delivery, `onDestroy` fenced to its generation (a late destroy leaving the next
instance's key handoff and notification), the notification paced (a burst ending on its latest status, a trailing
post shown only for the owner and dropped by a start's notification that covers it), `release()` with a promoted
service and with a start issued but not delivered, a media session command acting only on the playlist it was queued
for (`SessionTarget`, one per playlist: another playlist's commands dropped, a seek on the item current when it runs,
and Next, Next, Stop queued on one callback all acting), and the headset's taps
(`PlayPauseTaps`: a tap kept across a part change and toggling at its timeout, a double tap as Next, a long press or
another key settling it, another playlist, the end and the teardown dropping it with its timeout), and the transport
keys (`SessionKeys`: paused, a tap, then a dedicated Pause within the wait: the tap plays, then the Pause pauses; ups
and repeats ignored; each key its command on the player's state). A third build runs
`MediaKeys.kt` with `MediaKeysTest.kt`: the media keys the Activity hands past Qt to the playlist's own media session
while it is open, the same keys left with Qt while none is, every other key (Back, volume, typing, the
microphone mute) left with Qt either way, and `ActiveSession` (not before the owner's session is rendered active, nor
for another playlist, nor after its end, an inactive render or the release). A fourth build runs
`PlayerOwnerState.kt` with `PlayerOwnerStateTest.kt` against a fake platform player: one platform seek in flight, two
seeks before the first completes each landing under its own serial, five quick seeks reaching the platform as the
first and the newest, and a seek that throws holding nothing (R59); a seek given up at its 2 s bound not landing then,
the held seek matched to the next completion, and a lone slow seek landing on its late completion (M1, m1); a start
behind a held seek reaching the platform after it, and a pause dropping it (M2); a completed player never started again
by a queued or held start, a seek after it dropped, its silence at once, one waiting for the release answered at
completion (R66); a completion while paused held, the part current at its end until Resume moves on to the next part
or the gap, Previous reading the end (a 5 s part restarts, a 2 s part moves back, a part of unknown length how far it
played), a late seek landing moving nothing, the held player let go and counted until its thread ends with its later
failure and completion reaching nothing, the held token current to the sheet's Resume and Pause (a SINGLE finished, a
PARTS play's next part opened, a seek still dropped), an interrupted part held until the focus returns at a part and a
call joint, a sheet's SINGLE and PARTS held too, the deadline counting on; silence at once with nothing started or
after a pause that returned, after a pause that threw only once the release has returned, never for a release that threw
(its ended thread counts as silent instead, M3), and none unasked (R62).
`ANDROID_RECORDING_EXPORT_JVM` (`recording_export`) runs
`RecordingExport.kt` with `RecordingDescriptor.kt` (the checked open the playlist shares) and `DocumentCopies.kt`
against the provider stubs: a ZIP into a regular file and into a pipe, a short write, a failed close, a cancel and the
export after it, recordings gone, a single save, more than 65,535 entries (ZIP64), the teardown abort;
`ANDROID_RECORDING_SHARE_JVM` (`recording_share`) runs
`RecordingShare.kt` against stubs of the context and `FileProvider`: the roots, the path checks, the share copy that
outlives its original, the copies' clean and the share intent.
Each first checks what crosses JNI or the manifest (the playback states and transfer results against `DecoderHost`'s
enums, the status record's reason codes and field count against `playback_status_record.h`'s, the provider serving only
the two "Call recordings" folders and the share copies' cache folder, with a read grant). They skip the FIFO and
symbolic-link cases where the host cannot make them.
The History playlist's C++ and QML (issue #909) run in `UI_QT_CALL_HISTORY_PLAYLIST`, the builder over the real
`historyView` filter (two proxies with different filters, order, the start uid, a uid gone after a search flush, parts
and withdrawn fragments, notices, interleaved timestamps, 1,000 rows with multi-part rows in one store read, and every
result code); `UI_QT_RECORDING_STORE` (`recordingsForFragmentLists()` per-row order in one reader lock, the map's
identity tuple taken from the indexed identity and not `bytes` after a limit pass, a checked delete refused when the
identity under its id changed, and one for an id no longer indexed answering gone); `UI_QT_CALL_HISTORY_MODEL`
(`playlistRows()`); `UI_QT_ANDROID_HOST` (the JNI arrays, the 23-field status record and malformed ones ignored (a
reason not among its own field's codes included), the terminal record after a platform stop (its items let go, the
reading unchanged), the recheck paths on a serial change, on a foreground return (Inactive included, an end between
polls read at once on Active) and with the next play, a PARTS or PLAYLIST item without its identity (no size, a negative
one, no mtime or one that is no number, nanoseconds outside 0 to 999,999,999, an integer past 32 bits as a number or
text, a fraction, or text with junk, R80) or a part outside its count refused with the play open left playing while a
single item needs none and is sent as part 1 of 1 of call 0 (R63), keys holding no value read as absent by the check and
the request alike (M4), a legacy single play reading part 1 of 1 (M5), token commands (a stale token's dropped, and no
position shown for any seek: only the player's record moves it), the replacement point, the legacy `playRecording()`
missing-file reading, a sheet's own play whose file goes right after its one check (`decoder_host_test_hooks.h`)
stopping nothing, and no status reads while idle or on position-only ticks); and `UI_QT_QML_CALL_LISTS`
(`tst_history_playlist.qml`, `tst_main_history_playlist.qml`, `tst_playlist_row_marker.qml` and the playlist cases in
`tst_call_recording_player.qml`, a call opening paused read as paused with Resume on all three, a press acting only on
the target it began on (the bar's ✕, Previous and Next held across a new playlist, Show in list held while the playlist
moves on, an ended result's ✕, the sheet's Play across a reread of the same path with another size, a part chip held
across a reread that put another recording at its place or across storage turning its select into a play, and a keyboard
activation during a held press, each followed by a fresh press that acts), a sheet's Play all parts waiting for its
first token, a pending delete ended with its sheet (and with History hidden), History's header keeping a 48 px control
row with its top row's controls whole at 360×240 and 2x text and the list its 40% share with no bar (260×145 at 2x text:
58 px), a row placed by Show in list or Back from the map staying in view when the press flushed a search whose filter
change queued the list's return to its top, a refused resume the sheet that follows the play read out heard by the bar
(one a sheet on another call did not read waiting for the bar) and one the bar read out shown by a sheet opened after it
without being read again, one shown under the sheet's Delete confirmation read on the sheet once the confirmation is
cancelled (once, the bar then silent; still pending while the app is inactive and read once it is active, and still
pending if the line is covered again before the sheet's turn, and read once it is reachable again) or by the bar once
both close, the keyboard decided by the host first (Android's -1 hidden whatever Qt's input method says, Qt's fallback
only with a keyboard of some height), the bar hidden for a keyboard whose top is at or below the screen's bottom (a
window resized above it), the row marker paused while a call opens interrupted, a sheet's own play kept its own after it
refused a gone part, and Play all parts playing on when its row's last listed part is deleted, against the fake host's
queue model in `qml_test_context.h` (which, as the real host does, publishes no change for a reading published again as
it stands), with `playbackSupported` set by each case) and `UI_QT_QML_A11Y_CHURN` (`tst_a11y_now_playing.qml`, the bar's
reach, names and gating). What only Android decides (the service's promotion, the media session and notification, the
media keys and the session's own handling of a headset's taps (`onMediaButtonEvent`), the noisy and screen-on receivers,
the lock screen, the 10-minute pause with the real clock and the release APK's R8 keeps) is checked on emulators;
`ANDROID_R8` checks the keep rules against the native upcalls, and `tools/check_android_r8.py` the release APK.
`ANDROID_DOCUMENT_PICKER_JVM` (the `document_picker` suite, issue #829) runs `DocumentPicker.kt` against stubs of the
activity, intents, package manager and resolver. Its request core runs against a fake activity: OPEN_DOCUMENT first,
then the GET_CONTENT fallback straight to the one app that takes documents or through a chooser without the media-only
pickers (none: `noPicker`); the late RESULT_CANCELED for a launch that found no app dropped while the fallback (a
chooser, or a held Download-folder insert) goes on; results for other codes, for no request and for a replaced one;
ClipData-only, empty, `file:` and custom-code results; the 2 s name deadline with a provider that never answers, a
retired lookup leaving the queue, a save's answer named by its requested title with no lookup, the 10 s insert deadline
and a late or abandoned row discarded; cancel and supersede, which close the retired request's launch when one is out
and nothing otherwise. Then the Intents each launch becomes, the handler query on API 29 and 33, and the public entry
points end to end, and a save with no save picker through the real `DownloadsSave` (no row before the host hands it the
resolver). It first checks that `DsdNeoActivity.onActivityResult` hands every result to the picker before Qt, and that
the manifest's `<queries>` names the GET_CONTENT intent the handler query needs.
`ANDROID_DOWNLOADS_SAVE_JVM` (the `downloads_save` suite, issue #829) runs `DownloadsSave.kt` with the backup's
`DocumentCopies.kt` and `RecordingExport.kt` against a resolver stub that plays MediaStore's Download collection: the
inserted values (the API 29 expiry through `Build.VERSION.SDK_INT`), the row published or deleted at every exit of
both write entries, an update that changes no row or a name that cannot be read back failing the write, one row
published or discarded but never both, a discard that comes before the write began failing that write (the last 16
remembered), a cancel during the copy (deleted, Cancelled), before the publication (deleted, Cancelled) and after it
began (saved), an interrupt after it began (saved, interrupt kept), the teardown abort while an update is held
(returns without it; the publication still completes), the 16-name bound and the release of persisted grants. The
abort case runs last but one: it is sticky for the process. Last, with the worker shut down, an insert answers empty
and a settle deletes the row it claimed.
`ANDROID_INCOMING_DOCUMENT_JVM` (the `incoming_document` suite, issue #831) runs the Open with / Share intake gate
`IncomingDocumentIntake.kt` and `LaunchDelivery.kt`, the Recents replay rule, with no stubs, then `IncomingDocuments.kt`
and its mailbox against stubs of the delivered intent, its extras, the package manager, the grant check and
`IntentCompat`; `ANDROID_INTENT_EXTRAS_JVM` (`intent_extras`) runs `IntentExtras.kt` against the same stubs, whose
extras unparcel as API 29-32's do, so a bundle with an unknown Parcelable throws on every read until the guard drops
it. `DsdNeoActivity` never compiles here, so both first read the manifest's filters and the activity's guard and
report order from the sources ("Launch policy" in `docs/code_map.md` lists the cases).
`ANDROID_FILE_BROWSER_JVM` (the `file_browser` suite, issue #830) runs `FileListing.kt`, the in-app file browser's
folder reads, with no stubs, against temporary folders and a `GatedFs` that fails an open, fails an iteration part way,
makes up a folder of 50,000 files and holds reads until the test lets them go. Containment is checked on real paths:
the root itself, a sibling whose name starts with the root's, `..`, a link to a folder outside, and a root given
through a link (as `/sdcard` is) that still owns its folders. Links, FIFOs and Unix sockets are never listed; a folder
with mode 000, a refused open and a failed iteration read `unreadable`, never empty; a deleted root reads `gone`. Then
dot names and the CSV, backup and replay filters (the symbol-capture rule on the whole path, case-sensitive) before the
page, folders first in case-insensitive natural order, pages of 500, `tooMany` at 50,001 entries, snapshots expiring
when idle, superseded or closed (a stray page of an old snapshot leaves the current one alone), the bounded set of
closed sessions, the entry shape (a modified time of 0 kept), the hand-off's `file:` reference (encoded once, the
name never; a name that is not valid UTF-8 keeps its bytes), cancel during a blocked read, and saturation: three
blocked reads make the fourth request `busy` at once, end `timedOut` at the watchdog, and give their places back only
when they return. It skips the link, FIFO, socket, mode-000 and non-UTF-8 cases where the host cannot make them.
A second build runs `FileBrowser.kt` on it against a fake `BrowserPlatform` (volumes, grant, declared permission, API
level, `/proc/self/status` text, a MediaStore resolver that applies the selection to its rows) and stubs of the
activity, storage volumes, Settings and JSON: the roots by API level and grant, the root state precedence from volume
state, grant and gid 1077 alone, with no filesystem call (an invisible `/mnt/media_rw` USB volume is `needsRestart`
after a grant without gid 1077 and `ready` with it, its listing then `unreadable` while the process cannot read it;
`removed` once unmounted, removed, bad-removed or ejecting; `unavailable` while checking, unmountable or without a
filesystem; a visible one `ready`), the roots generation (moved by a volume, a state or a grant, read with no filesystem
call), Saved by DSD-neo (projection, the folder and owner selection, seconds to ms, the `_id` re-query for a hand-off, a
stale hand-off answered with every worker place held, and a cancel, a session close, a newer listing and the watchdog
each cancelling the query's `CancellationSignal`), the All files access chain (each step's `ActivityNotFoundException`,
the API 30-32 App info step), the API 29 permission (`granted`, `denied`, `blocked` with App info, `cancelled`, and
Android 10's re-entrant empty answer cancelling the new request once) with its rolling request codes, a late answer to a
cancelled launch claimed but dropped, the refresh flags, the Android platform on API 36 and 29 through `start()`, and
each record's JSON keys. The `file_browser_wiring` source check pins `DsdNeoActivity`'s forwarding of resumes and
permission results; `storage_permissions_policy` pins the manifests (every permission declared, no Qt insertion, READ
up to API 29 with the legacy flag, never MANAGE or WRITE), the sideload overlay (MANAGE, READ up to API 32 with
`tools:replace`, nothing else) and `build.gradle` merging it only when the invocation builds no bundle. android-ci
checks the packaged artifacts: the APK's `aapt2 dump permissions` must list `MANAGE_EXTERNAL_STORAGE`, `INTERNET`,
`ACCESS_NETWORK_STATE` and READ up to API 32, and no `WRITE_EXTERNAL_STORAGE`; the AAB's proto base manifest must name
neither `MANAGE_EXTERNAL_STORAGE` nor `WRITE_EXTERNAL_STORAGE` and must name `ACCESS_NETWORK_STATE`. The legacy flag and
the bundle's READ cap of API 29 are checked only in the source.
`ANDROID_USB_RECEIVER_JVM` (the `usb_receiver` suite) runs `UsbReceiverKind.kt`, the USB id table `UsbSourceManager`
classifies every device with, with no stubs: an Airspy beside a hub and other unrelated devices reads `airspy`, two
RTL dongles `usb`, an RTL dongle and an Airspy `both`, and a bus with no known receiver empty. Which local receiver a
session's input selects (`rtl`/`rtl:…` and `airspy`/`airspy:…`, never rtl_tcp or a network input) is native and
covered by `IO_RTL_RUN_RESULT`.
`ANDROID_USB_BROKER_JVM` (the `usb` suite) runs `UsbRequestState.kt`, the USB broker's request and permission-prompt
bookkeeping, with `UsbAttachmentTracker.kt` and no stubs, on an injected clock: a reply to an older prompt, for another
device or replayed is ignored; the serial search's hop to the next Airspy keeps the request's generation and restarts
its wait; unplugging the requested device retires its prompt, so a re-plug prompts again at once; a prompt unanswered
for 60 s expires on the clock alone and never prompts again; nothing is requested before the first request; an attach
of another kind, an unreadable or wrong serial, or any attach over a live connection leaves the diagnostic alone; a
switch while running is refused as `refused`; a plain Connect asks for the request's own target, then the connected
kind, then the first receiver on the bus; and an attachment is taken as `<kind>:<device>`. The suite then runs
`UsbSourceManager.kt` itself (`UsbSourceManagerTest.kt`) against stubs of the USB service, its prompts, the clock and
the engine, each case in a class loader of its own so the manager object starts fresh: a prompt's request code and
extra are its generation and a reply naming another generation is ignored; the 60 s expiry is published by the poll
with no new prompt; unplugging the requested device says so and lets a re-plug prompt at once; the serial search hops
to the next Airspy under the same request code; an attach replaces the diagnostic (and clears its kind) only for the
awaited receiver, never over a live connection, while the attachment is still recorded with its kind; a plain Connect
keeps the request's kind and serial; a switch while running reads `refused` and the next ready request rewrites
"Ready: <device>"; and a detach of the connection stops the engine only for a session that uses the receiver or holds
its descriptor, releasing the connection either way. #782 adds the session's take: a second session reopens the
device without a prompt and publishes the new descriptor; a device gone, permission revoked or a failed reopen fails the
start with its kind and leaves the broker not ready; a start while the previous session holds the receiver is refused;
the Airspy gets the same rule; a serial request keeps its serial; a configured session refuses a switch; the Qt
thread's switches run in order on the main thread; a released connection waits only on its own descriptor; a bus
listing made stale by an attach, a replug or a detach is dropped; and a serial read held up inside an attach blocks
neither the poll nor another broadcast. An RTL-SDR requested by serial (`rtl_serial_*`) is matched whole and exactly
(another case, or its last 16 characters, is "Requested RTL-SDR serial not found"); two readable dongles with that serial
are refused when found, when already connected, at a session's take and when a grant makes the second readable, while
one not readable never counts; a session's take follows the serial its own arguments name, switching the connection at
once while permission holds and otherwise failing the start with a prompt for it (`UsbRequestStateTest.kt` and
`UsbResetObligationsTest.kt` pin the same exact comparison, the Airspy's staying without case, and a legacy record of a
serial's last 16 characters; `UsbReceiverKindTest.kt` reads the serial from the final arguments by the engine's device
field grammar, a scheme in any case included, and `DecoderServiceUsbTest.kt` that the service passes it). The reset obligation (#782) runs first as plain Kotlin
(`UsbResetObligationsTest.kt`: one receiver's obligation never reaches another, a refused reset keeps it, a detach or
another device under the same name drops it, a new process keeps only what is still attached, and what this process
recorded wins over the store), then through the manager (the `reset_owed_*` cases): a stall the engine reports travels
with the next descriptor of that attachment, the swap reads the engine's answer itself, a refused reset is asked again
until a session streams, a detach drops it from storage, a second class-loader "process" sharing the storage resets
what is still attached on its first open, and with a real storage thread the first open waits for the stored record
and no read or write runs on the main thread. The `retired_*` cases (#963) stand the engine's `nativeRetiredUsbFds()`
in with the stub's `retired` slots, which every publish to a slot clears as the engine's binding to the publish does: a
connection the session retired is replaced when the session ends, with the reset it owes, and the next session takes
the replacement as it is; one a session configured from settings alone retired is replaced at the next take; a fresh
connection the stub hands the same descriptor number (`UsbManager.reuseFd`) is taken as it is; nothing is replaced while
the engine still holds the descriptor, nor on an unreadable answer; and an Airspy's retired connection is replaced with
no reset. The `close_records*` cases (#963) read one ordered list of the stubs' diagnostics records, startup-window
arms and connection closes, leaving out other records (the detach's own comes from the main thread and can land
anywhere among the release worker's): the release worker arms the window, writes `usb: closing connection N`, closes,
arms it again and writes `usb: connection N closed` with the number of the connection it was handed after the broker
forgot it; a reopen writes the same pair, each armed for, around the old connection's close, also when the device is
gone or permission was lost; a release that gives up (its bound shortened through `releaseTimeoutMs`) arms the window
and writes that the connection stays open, with its number and the bound, and closes nothing, checked once its worker
(`releaseWorker`) has returned; and a connection an open or a reopen never installed (an unusable descriptor, the USB
stub's `reuseFd = -1`) is closed as `close -1` with no record around it. A source check first reads
`UsbSourceManager.kt` for the same wiring (the generation as every permission `PendingIntent`'s request code, no
`FLAG_UPDATE_CURRENT`, the detach's ownership test, the poll's expiry, the ready rewrite), and checks that every failure
kind the broker writes is one `android/local_device_state.h` maps (`refused` to no device failure).
`ANDROID_ENGINE_STOP_JVM` (the `engine_stop` suite) runs `EngineStop.kt` with no stubs: only `StopCause.USER` hands
`nativeStop` `userRequested = true` (abandoning pending rdio uploads), and a stop intent with a missing or unknown cause
drains. Its source check first pins the cause every production caller passes: each `nativeStop` call goes through
`EngineStop.request`, a USB detach and the Activity and service teardowns drain, and the two `ACTION_STOP` senders name
their cause: the notification's Stop action says `USER`, and the Qt host's one sender passes its entry point's
(`stopDecoder()` `USER`, `stopDecoderForSwitch()` `SWITCH`, #786). A second source check reads `DsdNative.kt` against
`android/*.cpp` (the binding never compiles on the JVM): every `external fun` has its JNI definition, `nativeStop` takes
the cause's wire value and latches it with its stop flag under the lifecycle-status lock, `nativeConfigure` clears that
flag in the same block as the new run record (so a stop it discards leaves no cause), `nativeStop` arms the
diagnostics' startup window once, after its initialised check and before it latches and raises the stop (#963), and
`nativeInit` installs the unplug-owner grace (`dsd_android::install_receiver_policy()`).
The same suite also runs `DecoderService.kt` itself with controlled native-run and intent-delivery boundaries:
cancellation before callbacks, rejected dispatch and missing Activity context, notification cancellation before
notification work, task removal without Activity destruction, a user Stop during a lifecycle drain (each stop passing
its own cause), the lifecycle record carrying its own session's ending and receiver, a refused native
stop remaining retryable, the Stop record written after `nativeStop` ending with the uptime in
`HostRecordText.uptime()`'s form (#963; a refused stop's too, and no other stop record), a delayed stop after a
subsequent start, and ordered cancellation during configure or before start delivery. Worker completion cases hold the
old run's end on the main queue while the next run starts, and finish the old run while an arriving START is promoting
its notification; both check the old id stays attached to the completed run. A platform stub models the shade and
`ActiveServices`: `stopSelf()` for the newest start takes the
foreground notification down at once and `onDestroy()` comes later. The #782 cases replay that with a status tick
already queued for a normal end and a failed open; for failed and refused starts (a configure failure, a one-shot
configuration exit, a `nativeInit` failure, a Stop with nothing running, an unrecognised action), a service destroyed
while running and a replacement instance fronting a draining run, no notification may remain. A duplicate START keeps
the running session's notification and polling. Further cases check the intent receipt log (a stamped delay from the
direct senders, none for an aged notification Stop, a Stop finding IDLE, a Stop during STARTING logged as deferred to
the stop intent, nothing for the idle teardown that follows every session) and that a slow wake-lock acquire blocks
neither `lifecycleStatus()` nor `stopDecoder()`.
`DecoderServiceAttemptTest.kt` (#782) delivers START intents late, after the host retired their attempts: a timeout then
Dismiss runs nothing, a timeout then Retry runs only the retry, a timeout then another source runs that source and
leaves it alone when the old START arrives; a retirement during `nativeConfigure()` or just before the worker would be
published cancels the configured session (no run, one `nativeDiscardConfigured()`, a cancelled record); a retirement
computed from an IDLE record the service has since left finds the run published and leaves it running; a START an
earlier process left undelivered, which carries that process's token, runs nothing and leaves the attempt ids alone, so
the new host's first start runs. The #786 cases send roaming STARTs that expect the user stop generation: a user Stop before
the START is accepted (the service IDLE), during the receiver take, during `nativeConfigure()` and just before the worker
would be published each ends the attempt unrun and `superseded` (a configured one discarded), and the Stop's own queued
intent then finds nothing and is not counted again; a Stop during `nativeConfigure()` or the receiver take followed by
that step failing ends `superseded` with no failure (`roam_superseded_then_setup_fails`), while the same failure with no
Stop is still `RUN_FAILED`; `roam_cancel_matrix` runs every cell of the class: a user Stop, a host retirement and
leaving the foreground (`ForegroundEpoch.advance()`), each as the START is accepted, during the receiver take, during a
`nativeInit()`, receiver take or `nativeConfigure()` that then fails, during a configure that succeeds and just before
the worker would be published: no worker, a cancelled record with no error or failure kind (`superseded` unless
retired; a START retired before it arrived opens no session), and only the user's Stop counted;
`roam_cancelled_while_busy` turns a retired or fenced START away from a busy service with its record untouched;
`configure_failure_waits_for_the_verdict` checks that no poll during a configure that failed reads a failure before the
service decides; `manual_start_ignores_the_fences` checks that a manual start runs after the epoch moves; a retirement during configure ends it retired, not superseded; an
unchanged generation runs; a superseded START that finds the service still STOPPING is turned away with no busy
failure on the running session's record, while an unsuperseded one is refused busy as before. The before-acceptance
case also checks no `nativeInit`, no startup-diagnostics arm and no wake lock. `start_status` throws each refusal from
the context stub (`ForegroundServiceStartNotAllowedException` at API 31, `IllegalStateException`, `SecurityException`,
another `RuntimeException`, no component) and checks the status `startDecoder()` returns; every status is nonzero and
distinct. The suite's `start_status_contract` source check pins every `START_*` to its `android/start_status.h` twin
(`START_NOT_ALLOWED` is `kStartNotAllowed`), no Kotlin status at 0 (a failed JNI call's answer, `kStartCallFailed`),
`platformStartDecoder()` returning the status as it is and the host failing every status but `kStartHandedOver`.
Its `counter_reader_contract` pins `platformUserStopGeneration()` and `platformForegroundEpoch()` to
`read_static_counter()`, which must answer -1 when the class, the method or the call fails (never Qt's
`callStaticMethod<jlong>()`, which answers 0, a valid count).
In `DecoderServiceStopTest.kt`, `switch_drain` checks a switch drains and is no user stop, and a user Stop during its drain
abandons; `stop_generation` checks which requests move the generation (Stop listening while IDLE, RUNNING, STARTING and
with no context, the notification's Stop, Recents) and which do not (deliveries of counted stops, switches, lifecycle and
cause-less stops, the idle teardown).
`DecoderServiceUsbTest.kt` (#782) scripts the USB broker's take (a stub `UsbSourceManager` in `ServiceNative.kt`): an
RTL-SDR or Airspy start takes its receiver while STARTING and before configure, and its record names the connection;
an rtl_tcp start takes none; a failed take ends the start before configure with its kind and text; a retirement before
or during the take configures nothing; and a run's end is reported to the broker once, so it can read what the run
left the receiver owing.
These tests exercise the service path the desktop host fixture replaces; they do not
model vendor scheduling, Binder latency or an attached SDR.
`ScreenPolicyTest.kt` takes the policy through each row of its transition table and through whole histories on an
injected clock: sleeping in front with either callback order, split screen, an own wake whose screen goes off on time or
late, an own wake followed by use in front (after an unlock, or with no lock screen) whose next sleep arms afresh, the
power snooze and the synchronous sample before it (the session's first readable one included, which counts but never
wakes), a stamp delivered late or with age -1, a call heard after the screen went off in front but before the activity
stopped, on either side of the first loss callback and of the screen-off broadcast (woken by the last of the stop and
the broadcast, and never snoozed by an off it followed), Android's verdict asked only for a sample that would wake, and
the `AudioManager` and Do Not Disturb mapping, and a wake asked for over a screen someone else turned on, whose
broadcast then disarms; `ScreenControllerTest.kt` the make-before-break order, lease renewal, wake refusal and which
screen-on is DSD-neo's own wake (none after a refused pulse, nor after a wake that found the screen already on before
its broadcast, while an own pulse's pending screen-on keeps its claim). The issue #574 follow-up regression repeats
three lock-screen wake cycles with broadcast delays from 0 to 10 s, including the old 2 s cutoff; it also checks that
screen-off, unlock, Activity destruction and session changes cancel pending claims, and that screen-off keeps the
claim of a new pulse it triggers for held audio. `ScreenLocksTest.kt` checks that a screen already on
is never pulsed; `StatusFeedTest.kt`
that the verdict is handed on unasked; `ScreenTouchTest.kt` the gesture latch and the TalkBack exception.
`ScreenTraceTest.kt` (#782) checks the screen trace's exact records: a written change followed to its traversal and
draw, no draw within 2 s with and without a traversal, an unwritten change not followed, at most one change record a
second with the latest waiting change replacing the others and its follow record held back until it is written, a
tick held up by a busy main thread letting the next change replace the waiting one, and the policy inputs read from a
real `ScreenController`. `ANDROID_WATCHDOG_JVM` (the `watchdog` suite, #782) runs `LooperWatchdog.kt`,
`ActivityTrace.kt`, `PendingHostRecords.kt` and `HostRecordText.kt` with no stubs, against a fake clock, a fake
watchdog thread whose checks can run late and a fake main looper that can block: one probe outstanding however long
the looper blocks, a stall recorded at 1501 ms and not before, one incident per stall however long it lasts, stalls
within 30 s of an incident counted rather than recorded, a frozen process (checks running late, with the probe
outstanding or run first) never read as a stall, the records split top frame first within 498 bytes each, the
activity generations ignoring an old instance's late callbacks, the 64-record pending bound, delivery in order from
two threads, and delivery that never holds the lock a class initializer (`DsdNative`'s) waits for. The `screen` and
`watchdog` suites first check that their golden records are byte-identical to the ones
`UI_QT_DIAGNOSTICS_LOG` passes through the native redaction (`DIAGNOSTICS_GOLDEN_SCREEN`,
`DIAGNOSTICS_GOLDEN_WATCHDOG`), so a record the native key rule would drop fails a test. Each suite
compiles its own files, each build in a suite its own set, and the CTest entries share a resource lock so two Kotlin
compiles never run at once. `DecoderStatusTest.kt` parses the same golden v4 record literal that
`APP_CONTROL_NOTIFICATION_STATUS` makes the C encoder write; the `decoder_status` suite reads both literals before
compiling (and before looking for the tools) and fails when they differ. The runner uses `kotlinc` or a cached Gradle
Kotlin compiler plus Java; missing tools skip the CTest entries. `tools/android_jvm_tests.sh` runs every suite in up to
four parallel groups, as many as memory allows, and fails without the tools; it reads the suites from the runner
(`--list-suites`). `tests/tools/test_android_jvm_tests.sh` checks it with a stand-in runner, and
`tests/tools/test_android_lint.sh` checks `tools/android_lint.sh` ([android/README.md](../android/README.md)) with a
stand-in Gradle project. Android CI runs
`python3 tests/android/run_jvm_tests.py --require-tools` after its APK build, when the compiler is cached. Qt
persistence tests use disposable directories and do not require a writable home on Linux.

`ANDROID_R8` tests the optimized-artifact checker, including removed/renamed JNI
methods, changed descriptors, lost native bindings and disabled optimization, and the contract scanner's reading of
`read_static_counter()` calls (#786; a form it cannot read is an error).
Android CI also runs `tools/check_android_r8.py` on the real release APK and AAB,
checking the app's C++ JNI contract, Qt entry points and embedded R8 metadata.
It checks the Android resource table for Qt's named loader resources and retains
the APK's mapping reports. This does not replace an optimized build's device smoke
test; see `android/README.md` "Release optimization and JNI".

The P25 Phase 2 voice playout (issue #651) is tested end to end by `P25_P2_VOICE_OUTPUT`: timeslots run through the real
DUID dispatch with seeded DUIDs and `p2_scramble_offset`, and a stand-in `processMbeFrameSoft()` tags every frame (each
short sample holds a per-slot sequence number, which float output writes as f32, the sample / 32768). Each case reads
every block from the UDP blast hook and checks that both slots play every frame once, in order, side by side, and as
each timeslot pair completes. It uses only interfaces the decoder had before the playout, so it also runs against the
earlier mixers, where it fails. A MAC message that has to arrive between two timeslots of a window comes from the
stand-in vocoder's hook. `CORE_P25P2_PLAYOUT` drives the playout's API directly (the fill rule over every 2V position,
epochs, verdicts, routing, the static WAV through a real libsndfile file).

Float output (`-y`, issue #652) is the integer output written as f32, so its end-to-end cases compare the two formats
rather than pin levels: each `DECODE_IQ_FLOAT_OUTPUT_*` case (`tests/iq_float_output_check.cmake`, label `float-output`)
replays a voice fixture twice, without and with `-y`, each to stdout and a static WAV, and the comparator
(`tests/core/float_output_compare.c`) requires every float sample to equal the 16-bit sample / 32768 bit for bit, audio
in the stream, and byte-identical static WAVs; options check a single call in both ears, a call both formats mute, and
`-o null`. Replays decode identically within one build ("Replay determinism"), so the two runs see the same frames.

The audible-audio stamp (`<dsd-neo/core/audio_activity.h>`, issue #574) is tested where each writer emits, and every
writer case asserts both the captured output and the stamp, so audio that plays without stamping, or a stamp with
nothing played, fails. Each writer family also has negative controls for the null output (type 9 with `audio_out` 1,
as an unmuted `-o null` session runs) and a local stream that is not open. `CORE_AUDIO_ACTIVITY` covers the API: an
unarmed note reads no clock and stores nothing, arming, the age and its 60 s expiry, reset, a writer, reader and
resetter racing (run it under the `tsan-debug` preset too), and the shared output rule every writer stamps under.
`CORE_AUDIO2_HELPERS` drives the mixers with stubbed gates, in both output formats, the DMR fresh-media marks included
(a repeated mix with nothing new, muted media beside an idle slot, a discard); `CORE_MBE_TRANSFORM_CONTEXT` the real
vocoder into the real SS3 mix in both output formats (its clear, encrypted, reverse-mute, unmute and forced-clear
matrix, skipped bursts, decoded all-zero
samples, a talkgroup hold, a muted burst over a clear one not yet mixed, and a slot SS3's output policy copies over its
companion, on stereo and mono output); `CORE_AUDIO_GAIN` the legacy short output; `P25_P2_MIXER_GATE` the P25 Phase 2
playout under the real gates in both formats (a slot with frames heard whichever slot a hold or the last burst would
have preferred, the release flush, a slot END flush that only closes the stream) and that the beeper never stamps;
`CORE_P25P2_PLAYOUT` that the vocoder's mute silence never stamps;
`M17_STATE_DISPATCH` Codec2 voice through the mixers on every output type; `EDACS_GRANT_TUNE_MATRIX` the EDACS emitter on each output
type and sample format, and whole analog calls under each squelch; `DSP_SYMBOL_REPLAY` the analog monitor (the tone
policy, the auto squelch's per-sample gate, a retune, the `-8` source monitor, which never stamps, and a block the
sink's converter mutes, at a rate it cannot take or with no memory, which never stamps either);
`DMR_BS_SYNC_TIMES` and `ENGINE_NO_CARRIER_RESET` the discards. The stamp runs on the real-time clock, so
`CORE_AUDIO_ACTIVITY` and `APP_CONTROL_NOTIFICATION_STATUS` hold its time through
`dsd_audio_activity_set_clock_for_test()` (module-private, built only with `DSD_NEO_TEST_HOOKS`) rather than the decode
clock's TEST source. `APP_CONTROL_NOTIFICATION_STATUS` also checks the v4 record's stamp and age fields and that only
`dsd_app_notification_encode()` arms the stamp.

`CORE_MBE_FILE_IO` checks decrypted AMBE payloads, not merely output-file existence. Its NXDN vectors come
from [NXDN TS 1-D v1.3](https://www.qsl.net/kb9mwr/projects/dv/nxdn/NXDN-TS-1-D_v0103.pdf),
§§7.2.1.1–7.2.1.3: every EHR frame decrypts to the published 1031 Hz tone. Scrambler repetitions cover the
16-frame reset; DES/AES cover the 32-frame session. Missing-IV, changed-to-unloaded-key, manual-key versus
stale-CSV, and skipped-SACCH cases defend against stale crypto context and incorrect positioning.

`CORE_MBE_CRYPTO_SCOPE` also drives live NXDN DES/AES beyond that 32-word session: every word that fits matches its
reference keystream; frames past the session mute without reusing the last word; a fresh IV restores decoding. Its P25
Phase 2 AES cases include ciphertext matching DMR's default-silence and zero-tail patterns, on both slots and both AES
key sizes: P25 still decrypts them, while DMR keeps its clear-silence exception. P25 Phase 1 skipped-frame cases
compare the remaining superframe against reference keystream positions; `P25_P1_LDU_HELPERS` checks that both
non-standard C0 and ordinary frames held by the crypto gate consume a position without invoking the vocoder.

The DMR AES-128/256 and RC4 excerpts come from the Baofeng DM-32 recordings in
[known-key-mbe-samples](https://github.com/tylerwatt12/known-key-mbe-samples/tree/2e15b86e305b7a3c71d52873518e2908747f6e09).
The tests compare exact plaintext voice bits independently checked with OpenSSL-backed AES/OFB and an
[RFC 6229](https://www.rfc-editor.org/rfc/rfc6229)-checked RC4 reference, both with serialized MI metadata and
with MI recovered from the preceding superframe's Golay/CRC-protected fragments. A late-arriving AES algorithm
without an IV must not corrupt the keyring or the plaintext of subsequent valid frames. The short vectors
are embedded in the test; running it requires neither a network nor a radio.

For full-capture verification, replay the repository's `encrypted.mbe` and `encrypted_legacy.mbe` files with
their supplied keys using the CLI examples in [cli.md](cli.md). Compare decrypted frame logs as well as audio:
PCM need not be byte-identical across vocoder versions or synthesis histories. These exports validate playback
and crypto, not RF reception or demodulator sensitivity.

### Full-chain modulation decode tests

The `DECODE_IQ_*` cases (CTest label `iq-decode`) are end-to-end regression
tests for every supported modulation. Each replays a short I/Q fixture from
`tests/fixtures/iq` through `--iq-replay`, which drives the complete chain:
decimation, filtering, discriminator/CQPSK timing recovery, symbol slicing,
frame sync, and the protocol layer. Unlike `.bin` symbol-capture replay, which
begins after the demodulator, this covers the DSP front end as well.

```sh
ctest --preset dev-debug -L iq-decode --output-on-failure
```

Each decode case asserts on a decoded payload field (NAC, WACN/SYS, colour code,
RAN, callsign, site ID) rather than a sync count, so a silent framing or protocol
regression fails the test instead of merely moving a counter. A case that needs the field
a minimum number of times counts its matches with `tests/regex_match_count.cmake`
(`REGEX_MATCH_COUNT`), as `iq_float_symbol_replay_check.cmake` and
`audio_stdout_check.cmake` do: a list from `string(REGEX MATCHALL)` runs together matches
holding one square bracket of a pair (`AACH 2/1/9]` from a TETRA payload line) and splits
one holding a semicolon. The
`DECODE_IQ_*_AUTO_HUNT` cases are the documented exception, described below. I/Q
replay defaults to `--iq-replay-rate fast`, so run one after another in
`dev-debug` the 258 digital cases take about 240 seconds and the 147 analog ones (see
[Analog monitor audio checks](#analog-monitor-audio-checks)) about 185. The 18
`iq-determinism` cases (see [Replay determinism](#replay-determinism-issue-572))
add about 100 seconds, two realtime cases of 15.3 seconds among them; under
`ctest -j 16` they run beside the suite's longest tests, and the full suite
takes about 155 seconds.

Covered: P25 Phase 1 C4FM (control and voice), P25 Phase 1 CQPSK/LSM (control and
voice, plus a two-ray simulcast-impaired control channel), P25 Phase 2, DMR
voice, DMR Tier III control (including a CSBK-only RAS control channel replayed
with `-F`, colour code 0 — regression coverage for issue #348), NXDN48, NXDN96,
dPMR, D-STAR, YSF, EDACS, ProVoice, M17, and TETRA (control channel, call control and speech), plus the received
CTCSS tone and DCS code on synthetic
analog NFM under `-fA` (see "Received tone (CTCSS) on the analog monitor" and "Received code
(DCS) on the analog monitor" below). The analog FM
monitor's audio has its own cases, which score the audio rather than a log line; see
[Analog monitor audio checks](#analog-monitor-audio-checks).

`ENGINE_REPLAY_IDENTITY` (label `iq-decode`, radio builds) runs the real engine in-process on two of these
fixtures, one decoder state for both: `p25p1_c4fm_cc` (a trunked system's control channel, WACN BEE00, SYS 14C, NAC
140), then `p25p1_c4fm_vc` under a copy of its sidecar with another centre (a conventional carrier of another system,
NAC 293). The second replay is the carrier boundary a stream on another source is. The received identity record must
name the first system and its control channel frequency after the first run, and after the second the record, the
shared identity text (`dsd_app_site_identity_format()`, which the terminal's `System:` line and the Qt site line print)
and the second carrier's history row must carry its NAC alone. Both carriers are P25, so the protocol change that drops
a record of another family cannot hide a boundary that failed to reset it. The terminal's own Call Info lines are not
rendered there (the run has no frontend); `UI_NCURSES_PRINTER_HELPERS` covers them over a reset record.

The simulcast case (`DECODE_IQ_P25P1_CQPSK_SIMULCAST_CC`) is derived from the
clean CQPSK control-channel capture by summing a delayed (62.5 µs), attenuated
(-4.4 dB), frequency-offset (+1.5 Hz) second ray, so the composite sweeps
through the beat fading and frequency-selective ISI seen on real LSM simulcast
systems. Derived fixtures regenerate offline from the committed sources:
`python3 tools/build_iq_fixtures.py --derived-only` (no network or ffmpeg).

Run `python3 tools/build_iq_fixtures.py --verify` after any change to the generator. It copies `tests/fixtures/iq` (or
the `--out` directory given) to a fresh temporary directory, regenerates every derived fixture there by the
`--derived-only` path, and byte-compares the result with the committed set: it prints each file that differs, is
missing or is new and exits 1, or exits 0 when every derived fixture reproduces byte for byte, and never writes to the
committed set. A generator change that is meant to change fixtures must then change only the intended files: regenerate
into a copy, check that `diff -rq` against the committed set lists exactly those, copy only those in, and run
`--verify` again, which must pass. It is not a CTest case (the bytes are pinned to one numpy version). Without
`--dmr-synth-gen` the copy keeps the committed `dmr_voice_synth` and `dmr_bs_weak`, and without
`--speech-synth-gen` the committed `speech_*_synth` fixtures ("Speech level parity" below); the OK line names the
fixtures it did not verify.

`nxdn48_attenuated` is `nxdn48` replayed 20 dB down, for the per-row squelch cases
(`DECODE_IQ_SCAN_NXDN48_SQUELCH_*`, issue #521). The source is normalized near full scale, so
its channel power leaves no room for a closed threshold inside the `--squelch-db` range; 20 dB
down, the signal-bearing replay block measures -25.8 dB post-filter and the cases pin
thresholds at least 10 dB either side of it. The measurement is recorded beside the test
registration; re-measure it there if the fixture or the channel filter changes. The
`scan_mode_replay` host installs row zero's options and takes a configured squelch default from
`DSD_NEO_SCAN_REPLAY_DEFAULT_SQL_DB`, because I/Q replay has no other way to set one.

`nxdn96_weak` is `nxdn96` with complex Gaussian noise added at 8 dB wideband SNR (signal power over noise across the
whole 48 kHz capture; seed 8007, `DERIVED_AWGN`), 192 kB. It pins NXDN96 acquisition on a weak call
(`DECODE_IQ_NXDN96_WEAK`): acquiring on the FSW right after the preamble left this realization reading one FSW symbol
wrong on every frame and failing every SACCH, so not one RAN decoded, where acquiring on two FSWs a frame apart decodes
36. Over 72 realizations (0-10 dB, six seeds, with and without a two-ray echo) the four-level FSW reading read real
FSWs within two bit errors in 94% of hits at 6-10 dB and 85% at 0-4 dB. Allowing three bit errors gained 0.4 RAN frames
a call on average, mostly at 2 dB, and let receiver noise acquire on LowVHF, faNXDN and faNXDNScan.
`nxdn96_weak_0db` (seed 17, 0 dB, 192 kB) guards the gate itself (`DECODE_IQ_NXDN96_WEAK_0DB`, at least 25 RANs): it
decodes 29 with the two-bit gate and 30 with the matcher before these rules, the same over eight sample shifts, and 10
with the gate held to one bit.

`p25p1_cqpsk_cc_simulcast_noisy` and `p25p2_cc_noisy` (`DERIVED_AWGN`, 192 kB each) pin the tolerant P25 CQPSK sync
(`docs/code_map.md`, DSP "P25 sync anchors" and P25 Phase 2 "Tolerant sync and the window verdict"): where the last
frame ends, or the window after a decoded one starts, a sync word a few bits off is accepted and the frame's own
checks decide. They are the simulcast control channel with noise at 4 dB wideband SNR (seed 4) and `p25p2_cc` at 3 dB
(seed 1). Level and seed come from a sweep of seeds 1-5 at 2-6 dB against e902f9b77, which matched sync words
exactly: at 4 dB the simulcast channel's 52 CRC-passed TSBKs fell to 37-40 there and stayed at 43-52 with the
tolerance, and at 3 dB `p25p2_cc`'s 10 SACCH MAC PDUs fell to 2-6 and stayed at 6-7.

`p25p2_cc_weak` (`DERIVED_AWGN`, 8 dB, seed 8007, 192 kB) is the same channel at a level the FSK discriminator still
decodes, for `DSD_NEO_CQPSK=0` (issue #967). `DECODE_IQ_P25P2_CC_WEAK_DISCRIMINATOR` needs 6 SACCH MAC PDUs that passed
their CRC (10 here): 1 passes when the decoder runs its CQPSK modulation on discriminator samples.
`DECODE_IQ_P25P1_CQPSK_CC_MQ_DISCRIMINATOR` and `DECODE_IQ_P25P2_CC_NOISY_MC_CQPSK` set the variable against a `-m` lock.

- `DECODE_IQ_P25P1_CQPSK_SIMULCAST_NOISY_CC` (`-f1 -mq`) counts CRC-passed TSBKs by their message titles: every
  TSBK that passes its CRC prints its message's title on a line of its own, one space in, and nothing else on this
  capture does (the count equals the TSBK CRC passes a debugger counts at `p25_sm_note_validated_cc()`). It needs at
  least 46: 52 here, 39 on e902f9b77. At least 6 `[tolerant sync, n bit errors]` lines (16 here) show the frames came
  through the tolerance; the console prints one for each frame a tolerant sync opened whose NID then passed the strict
  check.
  A control channel carries no voice, so ` HDU` or ` LDU1`/` LDU2` fails the case.
- `DECODE_IQ_P25P2_CC_NOISY` (`-f2 -X BEE00164161`) gives the scrambling code, so every SACCH whose window is found can
  decode rather than waiting on the code's recovery. It needs at least 5 `P25p2 SACCH  MAC_IDLE` lines (printed only
  for a MAC PDU that passed its CRC): 7 here, 2 on e902f9b77, 10 on both without the noise. At least 4 `+P25p2~` syncs
  (11 here) show the tolerance accepted windows, and `DUID ERR 10` fails it as in `DECODE_IQ_P25P2_CC`.

`p25p1_cqpsk_cc_then_noise` (`DERIVED_THEN_NOISE`, 384 kB) is the clean `p25p1_cqpsk_cc` (2 s), then the first second
of `noise_floor`, then the first second of `dmr_t3_cc`, joined byte for byte with no event between them. Each frame the
CQPSK chain decodes leaves the tolerance scoring where the next frame would start, so the first window after the
carrier ends is scored against the P25 sync word with bit errors allowed. The sidecar starts the capture at second 58,
so the console's `HH:MM:SS` stamps read `:58` and `:59` for the control channel and `:00` and `:01` after it, at any
UTC offset in whole minutes. `DECODE_IQ_P25P1_CQPSK_CC_THEN_NOISE_AUTO_CQPSK` (`-fa -mq`) and `_AUTO` (`-fa`) forbid a
P25 sync stamped `:00`-`:09` (a sync the tolerance accepted prints before its NID is judged, so a dropped one fails the
case too), ` HDU`, ` LDU1`/` LDU2`, ` TDU`, `ALG ID` and ` ENC`, and need at least 36 site identity lines (42). With the
P25 Phase 1 tolerance widened to all 48 bits, `_AUTO_CQPSK` fails on a sync stamped `:00`. Plain `-fa` reads this
capture on the FSK chain, where no sync is tolerated; that case also needs at least 10 DMR CSBKs (14) after the noise,
which the CQPSK chain cannot decode. Both pass on e902f9b77 too: they guard the tolerance, not a fix.

`p25p1_cqpsk_cc_then_long_noise` (`DERIVED_THEN_NOISE`, 288 kB) is the first second of `p25p1_cqpsk_cc`, then two
seconds of `noise_floor` from 0.5 s, stamped from second 58 as above. One second of noise is too short for the Auto hunt
to reach 2400 baud; two are not, and there the ten-symbol NXDN48 and IDAS words open frames on the noise, as they do on
`noise_floor` alone. `DECODE_IQ_P25P1_CQPSK_CC_THEN_LONG_NOISE_AUTO` (`-fa -Z`) needs at least 3 of those syncs (8 here,
`-Z` also printing the ones whose LICH fails; one LICH that passes claims voice) and at least 12 site identity lines
(16) from the control channel before them, and pins that nothing of the noise frames is published: no `RAN`, `Src=`,
`Location Information` or `Alias`, `Total audio errors: 0`, and an event history (`-J`) of its two startup rows only.
Every channel of those frames fails its CRC, and the NXDN confirmation gate (`nxdn_confirm.{c,h}`) holds the RAN, the
call, the voice and the scan hold until one passes; with the voice gate removed, the case fails on its audio errors.
It passes on e902f9b77 too: it pins that gate, not a fix. The noise offset was chosen so the frames open on this
fixture: the hunt's phase moves with timing changes (see above), so if a later change stops them opening the case
fails on its sync count rather than passing on nothing, and a new offset is needed.

`p25p1_c4fm_adjacent_72k` and `p25p1_cqpsk_adjacent_72k` (`DERIVED_ADJACENT`, 288 kB each) are the two P25 control
channels at the 72 kHz RTL-SDR DSP bandwidth, next to an equal-level copy of themselves, reversed in time, 12.5 kHz up
(issue #806). Above about 51.4 kHz every non-TETRA digital channel profile used to run a 63-tap fallback filter cut at
a third of the rate, which passes that neighbour whole, and neither replay decoded anything. With each profile's own
design they decode what the clean captures do: 27 `NAC/CC: 140` lines and 41 `WACN: 92065; SYS: 0D5` lines
(`DECODE_IQ_P25P1_C4FM_ADJACENT_72K` at least 24, `DECODE_IQ_P25P1_CQPSK_ADJACENT_72K` at least 36).
`DSP_ADJACENT_CHANNEL` checks the same rejection on the live chain for every digital profile, at 72 kHz and stepped to
48 kHz from Airspy rates.

`p25p1_{c4fm,cqpsk}_adjacent_{78k,94k}` (`DERIVED_FORCED_ADJACENT`, 312.5 and 375 kB) are the same mix at the rates an
Airspy forces after its half-band passes, 78,125 Hz (2.5 MS/s) and 93,750 Hz (3 MS/s), recorded at the 48 kHz DSP
bandwidth with `source_backend` `airspy` (issue #806). Their replays keep the chain and run the live I/Q rate step to
48 kHz: the 78k C4FM and 94k CQPSK sidecars record the step (`nominal_rate_hz`, `capture_rate_device_forced`,
`dsp_rate_hz`, `iq_step_l`/`iq_step_m`) as a capture since #806 does; the other two do not, so the replay derives
the forced flag from the rates. Each decodes what the 48 kHz capture does, 27 and 41 (`DECODE_IQ_P25P1_*_ADJACENT_78K`
and `_94K`, at least 24 and 36); unstepped, with the channel filter falling back and CQPSK timing a fractional SPS,
they decoded nothing.

Fixture provenance and regeneration live in `tools/build_iq_fixtures.py`; see
`THIRD_PARTY.md` for sample attribution. After regenerating a fixture, re-verify
its decode margin (the original set still passed with ±45 counts of added
noise) and that a mismatched mode flag produces no match, so the assertions
stay robust rather than borderline. Sources that exist only as FM
discriminator audio are integrated back into complex baseband (FM demodulation
is invertible), so those fixtures exercise the same code path but carry none of
the original RF impairments. Where a genuine off-air I/Q recording exists (P25
C4FM/CQPSK, NXDN48/96, dPMR, TETRA) it is used directly. The TETRA SCBS
fixture preserves the Apache-2.0 upstream 50 kHz CS16 capture byte-for-byte and
also commits a deterministic 54 kHz derivative, made when replay kept a capture's
rate and the CQPSK path needed an integer samples-per-symbol rate from the capture
itself. `DECODE_IQ_TETRA_REAL_AIR_SCBS` replays the 54 kHz derivative and asserts
the independently reported MCC 250, MNC 13 and colour code `0x2C`, and
`DECODE_IQ_TETRA_REAL_AIR_SCBS_COUNT` asserts at least the 74 identities the receiver
before the TETRA chain decoded from it (the chain decodes 79). The derivative is a
linear interpolation of a capture whose sample clock runs about 250 ppm slow, and it
starts 2.2 kHz off frequency at 3 samples per symbol, so it tests the chain's timing
recovery and its carrier pull-in more than its filtering; replay now
resamples the 50 kHz original to 72 kHz under the hand-written sidecar
`tetra_scbs_real_air_50k.cs16.json`, which `DECODE_IQ_TETRA_REAL_AIR_SCBS_50K`
checks (see [WAV I/Q replay and replay resampling](#wav-iq-replay-and-replay-resampling-issue-701)).
`DECODE_IQ_TETRA_REAL_AIR_MARGINAL_CC` replays a second unmodified Apache-2.0
CS16 capture recorded during control-channel reacquisition at about 10 dB
in-channel SNR. It requires at least 15 clean MCC 250/MNC 13/colour `0x2C`
BSCH results from the two-second recording; the current run recovered 36 from
36 synchronized bursts. A deterministic complex conjugate of this capture
retains its noise, fading and ISI while reversing all differential phase steps;
`DECODE_IQ_TETRA_REAL_AIR_MARGINAL_CC_INVERTED` also recovers 36 identities and
requires at least 15. `tools/tetra/prepare_real_air_fixture.py` verifies the raw
SCBS, resampled, marginal, and inverted hashes; the adjacent provenance file
records the source commits, transforms, and parameters.

The same upstream repository supplies two short real-air P25 Phase 1 C4FM control channels, Apache-2.0:
`p25p1_c4fm_cc_gt_s9` (1.09 s) and `p25p1_c4fm_cc_gt_city` (1.5 s), two sites of one system (NAC 0x164, WACN BEE00,
SYS 164). Upstream publishes them as 48 kHz float32 I/Q; `tools/build_iq_fixtures.py` (`CF32_CAPTURES`) downloads
them from the pinned commit, checks their SHA-256 and only requantizes them to cu8, so their carrier offsets (about
-51 Hz and -9 Hz) and their asymmetric eye (outer to inner deviation about 3.3 and 2.8 against the nominal 3) stay
as recorded. `tests/fixtures/iq/p25p1_c4fm_cc_gt.PROVENANCE.md` records the source commits, hashes and published
capture parameters, beside the upstream license text `p25p1_c4fm_cc_gt.APACHE-2.0.txt`.
`DECODE_IQ_P25P1_C4FM_CC_GT_S9` and `_CITY` replay them under `-f1`, and the `_AUTO` cases under `-fa`. Each requires
floors on the TSBK messages whose CRC passes (each prints its title on a line of its own, one space in), on
`NAC/CC: 164` and on the site identity `WACN: BEE00; SYS: 164`, and no `HDU` or `LDU` on the control channel. The
floors sit about 10% under what the current build decodes (s9: 41 messages, 14 NACs, 8 identities under both
modes; city: 57, 20 and 18 under `-f1`, 54, 19 and 18 under `-fa`), the same for both modes. With ±45 counts of
added noise (three seeds) every run decodes as much as the clean fixture, and under `-fs`, `-fn` or `-fy` neither
fixture prints the NAC or the identity. They are floors rather than counts: a block or two of these short captures
decodes only just, so a change elsewhere in the chain may move it either way.

Both TETRA captures above are control channels. `tetra_call_real_air_72k` is the real-air traffic: 6.5 seconds of the
Signal Identification Wiki's `TETRA_IQ.zip`, a 48 kHz recording of one downlink carrier of another network (MCC 228, MNC
8889, colour code 1, main carrier 1068 at 426.7 MHz) with a cleartext group call on timeslot 2.
`tools/build_iq_fixtures.py` (`TETRA_EXCERPTS`) cuts it where the floor passes from one talker to the next and resamples
it to 72 kHz, the rate `-fT` runs an RTL-SDR at; the recording's carrier offset, about +343 Hz, is kept for the receiver
to recover. The wiki gives no frequency, so the sidecar is tuned to carrier 1068, where the call's allocation sends the
call: a call's speech is its own only on the carrier its allocation names, and `DECODE_IQ_TETRA_REAL_AIR_CALL_EVENT`
requires the replay to publish the group call, talkgroup 100601 from SSI 100702 on 426.7 MHz, to its event history
(`-J`, through `iq_decode_check.cmake`'s `EVENT_EXPECTED`), and `DECODE_IQ_TETRA_REAL_AIR_CALL_AUDIO` requires the
call's speech to play through mbelib-neo's TETRA decoder: at least 2 seconds of decoded audio (`-w`, `AUDIO_MIN_BYTES`;
the replay writes about 3), not all of it silence. The other `DECODE_IQ_TETRA_REAL_AIR_CALL_*` cases assert at least 200
BSCH identities (`_BSCH`; the replay decodes 232), the main carrier in SYSINFO, the call's channel allocation, its
D-SETUP from SSI 100701, D-TX-CEASED and D-TX-GRANTED to SSI 100702, and at least 40 TCH/S bursts whose class-2 CRC
passes (`_TCH_FS`; the replay decodes 48, all of the speech in the excerpt, and none fails). This fixture's margin is
±20 counts of added noise rather than ±45: the excerpt carries each call-control PDU twice, and at ±30 one copy of some
is lost. `DECODE_IQ_TETRA_REAL_AIR_CALL_AACH` asserts that the speech decodes under its AACH: at least 40 TCH/S bursts
behind `AACH 3/51/51` (all 48), the traffic usage marker 51 the call's MAC-RESOURCE assigned. Between the talkers the
timeslot sends SCH/F blocks of nearly all zero bits under an assigned control AACH (`2/1/9`); once noise breaks their
CRC, all zero bits pass the speech CRC too. `tetra_call_gap_noisy_72k` (`DERIVED_TETRA_GAP`, `--derived-only`) is that
stretch, 3.3 seconds with no speech in it, with complex Gaussian noise of sigma 40 LSB (seed 24013): before the AACH was
read, 3 of its blocks played as speech at sigma 24. The sigma and seed are set for the TETRA receive chain and its
quadrant slicer, whose matched filter reads these blocks through more noise: at 24 LSB it decodes 52 of the stretch's
SCH/F blocks, so none fails the CRC and the gate has nothing to read, and past about 46 LSB the AACH itself stops
reading, so the gate reads less again (21 at 46 LSB, 2 at 52). `DECODE_IQ_TETRA_REAL_AIR_GAP_AACH_GATE` requires at
least 8 bursts read as assigned control that decode nothing. On these bytes the chain reads 14 and decodes 19 SCH/F
blocks; the receiver before the TETRA chain reads 2 and decodes none (it tries 9 blocks as speech behind a traffic or
unread AACH, all failing the speech CRC). The seed was swept with the sigma (36 to 41 LSB, seeds 24004 to 24063): at 40
LSB the 60 seeds give 5 to 21 (median 11.5), and 24013 holds 12 to 17 from 39 to 41 LSB, where the earlier seed 24004 at
38 LSB, which gave 16 before the quadrant slicer, gives 5. Both cases refuse a burst tried as speech behind an AACH
saying control or unallocated; none was tried in any of the sweep's 220 runs, nor in the 66 that re-ran it on the
chain's block-size fix, Gardner gain and narrowed FLL. An AACH that cannot be read (four or more bit errors) says
nothing, and its block is still tried as speech: one false frame in 24 seed and level runs of this stretch got through
that way, so the gate case asserts the AACH's decisions rather than the absence of every false frame.

The TETRA stress set (`TETRA_STRESS`, `build_tetra_stress()`, `--derived-only`) puts the same call under stress. Its
neighbour is an independent synthetic downlink of another network (MCC 460, MNC 4242, colour code 0x11): the spec
pulse, identity bursts followed by nine random-modulated slots, running continuously. Both are built at 144 kHz and
decimated to 72 kHz with the tool's ideal low-pass resampler; the wanted carrier sits at +offset and the neighbour at
neighbour + offset, so a positive offset is a receiver tuned below the call, which the sidecar's centre frequency
records, and the sidecar's notes record the realized neighbour ratio after decimation. Counts below are the receiver
before the TETRA chain against the chain, on the committed bytes. A 60% threshold is 60% of the chain's count when
the case was set, rounded to the nearest whole number:

| Case | Fixture | Before | Chain | Asserted |
|---|---|---|---|---|
| `DECODE_IQ_TETRA_CALL_ADJACENT` | neighbour 25 kHz below at +30 dB (29.99 realized), on frequency | 0 | 232 | at least 139 identities, the SYSINFO and the allocation, never `MCC=460` |
| `DECODE_IQ_TETRA_CALL_AWGN` | AWGN 3 dB SNR over 72 kHz | 3, no speech | 108, 24 TCH/FS (81 and 20 when the case was set, 53 identities before the quadrant slicer) | at least 49 identities (60% of 81) and one accepted TCH/FS |
| `DECODE_IQ_TETRA_CALL_NEIGHBOUR_REJECT` | receiver 10 kHz below, neighbour +20 dB (20.00 realized) at -15 kHz | 36 neighbour identities | none of either | never `MCC=460`; the replay end notice with all 468000 samples |
| `DECODE_IQ_TETRA_CALL_OFFSET_10K` | clean, receiver 10 kHz below | 217 | 228 (224 when the case was set) | at least 207 identities (95% of 217) |

The rejection case accepts silence: the chain must not name the neighbour, and need not decode the call.

Every other TETRA fixture replays at its DSP rate (`base_decimation` 1), but an RTL-SDR runs faster and decimates
through the half-band cascade first, which leaves each block in another buffer: after an odd number of passes the block
sits in the cascade's work buffer, where the TETRA chain's matched filter writes behind the chain's read cursor, and
after an even number it is back in the input buffer, which the mixer rotates in place. `tetra_call_halfband_144k`
(`TETRA_HALFBAND_NAME`, `build_tetra_halfband()`, `--derived-only`) is the call's first 2 seconds taken to 144 kHz with
the tool's ideal low-pass resampler and replayed with `base_decimation` 2, one pass. `DECODE_IQ_TETRA_HALFBAND_BSCH` and
`_TCH_FS` require at least 63 identities and 22 TCH/FS bursts; it decodes 70 and 24, as the 72 kHz call's first 2
seconds do. `DSP_TETRA_CHAIN` covers both pass parities without a fixture (one pass from 144 to 72 kHz, two from 144 to
36 kHz): their symbols must not depend on where the undecimated input is cut into blocks.

`tetra_uplink_bursts_72k` (`TETRA_UPLINK_BURSTS`, `build_tetra_uplink()`) is a trunked mode uplink for
`--tetra-uplink --tetra-net 460,4242,17`: 16 bursts, control uplink bursts (one SCH/HU) and normal uplink bursts (one
SCH/F), carrying the MAC-ACCESS and MAC-DATA vectors of `tests/protocol/tetra/test_tetra_ul.c` from SSIs 2001 to 2016.
Each is a radio of its own, 20 dB above or below the burst before it and 500 Hz away, and most follow noise-only
slots. `DECODE_IQ_TETRA_UPLINK_CONTROL_BURSTS` and `_NORMAL_BURSTS` require each burst's PDU in order, the first after
every gap included. The receiver before the TETRA chain decodes 13 of the 16 (not 2001, 2009 or 2016); the chain
decoded 7. So an uplink session keeps the earlier path and takes only the TETRA channel filter
(`dsd_demod_tetra_channel_runs()`), which decodes 15. The 16th, burst 2009, began 7 symbols before a matchless pass of
1800 symbols ended a `getFrameSync()` call, and the next call used to start with no dibit history: 69 symbols after it
the burst's training ended, short of the 79-symbol control burst window. The frame sync now carries its history across
a no-sync exit when the stream went on unbroken from there (`dsd_frame_sync_history_carry`;
`FRAME_SYNC_HISTORY_CARRY` drives `getFrameSync()` across such an exit), and all 16 decode.

`tetra_uplink_bursts_o1_72k` to `_o7_72k` (`TETRA_UPLINK_PHASE_OFFSETS`) are the same uplink with every burst 1 to 7
samples later over the same noise (its lead-in and tail 0.15 s shorter), so with the fixture above as offset 0 each
burst meets the receiver at every sampling phase twice over. `DECODE_IQ_TETRA_UPLINK_PHASE_O1`..`_O7` require all 16
bursts in order at each offset. The symbol timing and carrier loops free-run between bursts and could not pull a burst
in from a bad phase (from half a symbol off the timing loop hangs for most of a normal burst; the carrier loop can sit
45 degrees off): offsets 1 to 7 lost 9 of 112 bursts before the uplink took each burst's timing and phase from its
training sequence (`tetra_uplink_timing.h`). With the weak bursts 3, 6 and 9 dB lower (not committed) the sweep decoded
121, 114 and 105 of 128 before and 128, 128 and 117 after. That burst timing holds 128 symbols back, so three cases
check they come out where the Gardner's input stops: `DECODE_IQ_TETRA_UPLINK_SQUELCH` runs the uplink fixture under
`--squelch -47` (every burst but the weak 2007, which the squelch closes on; before the drain on squelched blocks 4
decoded), `DECODE_IQ_TETRA_UPLINK_SHORT_TAIL` (`tetra_uplink_bursts_short_tail_72k`, the last two bursts with the
capture ending 20 symbols after the last) requires the last burst and then the end-of-capture notice, and
`DECODE_IQ_TETRA_UPLINK_GAP` (`tetra_uplink_bursts_gap_72k`, `TETRA_UPLINK_GAP_NAME`, a sidecar on the uplink fixture's
data with a recorded stream gap, a `RETUNE` and a `RESET` as an RTL-SDR stall recovery records them, 20 symbols after
burst 2005) requires all 16 bursts in order, fast and in real time (`_REALTIME`): the reset starts the burst timing
over, and before the replay pushed its look-ahead out at a `RETUNE` or `RESET` it dropped the last 108 symbols of 2005.

`tetra_dmo_call_synth_72k` (`TETRA_DMO_NAME`, `build_tetra_dmo()`, issue #890) is a direct mode group call from one
master at 72 kHz, every identity made up (MNI 460/4242, source 4321, group 6060): DM-SETUP in a DSB in all four slots of
frames 17 and 18, three multiframes of full-slot speech in a DNB in slot 1 of frames 1 to 17 with DM-OCCUPIED in a DSB
in slot 3 of frames 6, 12 and 18 and in slot 1 of frame 18, then DM-TX CEASED in slots 1 and 3 of two frames (EN 300
396-3 clause 4.3). Each burst sits 17 symbols into its slot (EN 300 396-2 tables 14 to 16: preamble, phase adjustment
symbol, then the trunked blocks and training sequences) with a carrier phase of its own, and the carrier is off between
bursts (30 dB of noise below the bursts). The DSB blocks are scrambled with the zero colour code, the speech with the DM
colour code of the MNI and source (EN 300 396-3 clause 8.2.4). `DECODE_IQ_TETRA_DMO_SETUP`, `_OCCUPIED` and `_TX_CEASED`
require 7 of the 8, all 12 and all 4 of those DSBs (the carrier's first DSB comes before the front end knows it is
direct mode, on free-running loops, and 5 of 12 realizations lose one), `_SPEECH` all 51 speech bursts with the class-2
CRC passing and no mismatch, `_CALL_EVENT` the call in the event history as a direct mode group call, and `_DETERMINISM`
the same decode in fast, real-time, short-read and seeded-sleep legs. The chain's symbol timing and carrier loops
free-run on the noise between bursts and pulled each burst in late: before the TETRA chain took a direct mode burst's
timing and carrier phase from its training sequence, as the uplink does (`tetra_uplink_timing.h`, code_map "Direct mode
bursts"), the replay decoded 9 of the 12 DM-OCCUPIED and 35 of the 51 speech bursts, and with random symbols in the
empty slots (a carrier that never stops) all of them. The A/B behind the change, 12 realizations each of this call at 30
and 15 dB (other noise seeds and burst phases, a sample later each) and of the real-air trunked captures and the uplink
with their first samples dropped, is in the issue #890 PR. `TOOLS_BUILD_IQ_FIXTURES_TETRA` checks each burst's layout,
its phase adjustment symbol (SN7 to SN126 turn the carrier by whole turns, table 18), the colour code against the
decoder's seed for the real-air call of `TETRA_DMO`, and the timeslots.

The synthetic TETRA fixtures (`tetra_bsch_*`, `build_tetra_synth()` in `tools/build_iq_fixtures.py`) are pi/4-DQPSK
shaped by EN 300 392-2's root-raised-cosine (roll-off 0.35, 8 symbols each side, the closed form in
`tetra_pulse_shape()`), the transmit half of the matched pair the TETRA receive chain completes; they once used a full
raised cosine at roll-off 0.2, which put inter-symbol interference behind the receiver's matched filter. Their
`_TWO_RAY` variant offsets the second path by 3 Hz at the fixtures' own 54 kHz
(`simulcast_two_ray(..., sample_rate=54000)`; the helper defaults to the 48 kHz of every other caller).
`TOOLS_BUILD_IQ_FIXTURES_TETRA` (`tests/tools/test_build_iq_fixtures_tetra.py`) checks the pulse against the closed form
within 1e-9 and the helper's phase step; it needs numpy, and where the tests' Python has none CTest reports it skipped.
Regenerating them with `--derived-only` into a copy of `tests/fixtures/iq` changed the ten `tetra_bsch_*` captures and
`tetra_call_gap_noisy_72k` and left every other derived fixture byte for byte; `--verify` passes on the committed set.
They repeat one sequence 100 times at 54 kHz: a synchronisation burst with a CRC-valid BSCH (MCC 460, MNC 4242, colour
code 17), a normal downlink burst whose two SCH/HD half slots carry SYSINFO and a MAC-RESOURCE channel allocation, and a
full-slot TCH/S burst whose class-2 CRC passes. `DECODE_IQ_TETRA_BSCH`, `_SYSINFO`, `_CHANNEL_ALLOCATION` and `_TCH_FS`
assert each on the clean replay; the `_INVERTED` (complex conjugate: every dibit XOR 2 and the negative sync words),
`_CFO_AWGN` (300 Hz offset at 14 dB SNR), `_TWO_RAY` (a second path one sample later at -6.9 dB), `_CLOCK_100PPM` and
`_CLOCK_MINUS_100PPM` (sample-clock error) variants repeat all four, and `_SNR6` (the same offset and noise at 6 dB) the
three signalling cases. The TCH/FS cases require the speech CRC on at least 90 of the 100 bursts, and on the clean and
inverted replays every burst with no re-encode mismatch. `tetra_bsch_synth_72k` carries 25 of the same sequences at the
72 kHz DSP bandwidth `-fT` runs an RTL-SDR at (4 samples per symbol): `DECODE_IQ_TETRA_BSCH_72K` requires 24 BSCH
decodes and no rate warning, and `DECODE_IQ_TETRA_TCH_FS_72K` 24 TCH/FS bursts with the CRC passing and none failing.
`DECODE_IQ_TETRA_BAD_CRC_REJECT` and `DECODE_IQ_TETRA_BAD_CRC_CFO_AWGN_REJECT` replay a BSCH with one protected bit
flipped: the burst must sync and no network identity may be published. `DECODE_IQ_TETRA_FLOAT_SYMBOL_REPLAY`
(`tests/iq_float_symbol_replay_check.cmake`) captures the clean replay's symbols (`-c`), writes them as a float symbol
file (`dsd-neo_test_symbol_capture_to_float`) and replays that with `-i symbols.raw`: it must decode as many BSCHs as
the I/Q replay, at least 90 of the 100 (all of them here), which a float symbol file scaled into the PCM sample domain
loses (TETRA's frame-sync slicer has fixed thresholds in the symbol domain). These are deterministic regression
boundaries, not receiver-sensitivity claims.

`DECODE_P25P2_FLOAT_SYMBOL_AMBE_ERRORS` (`tests/p25p2_float_symbol_ambe_check.cmake`) needs no I/Q fixture: the
generator `dsd-neo_test_p25p2_voice_symbol_file` builds eight superframes of a P25 Phase 2 voice channel with the test
burst builder (`tests/protocol/p25/p25p2_burst_builder.c`; 4V and 2V bursts of random voice bits, SACCHs, ISCHs,
scrambled for `-X BEE00164161`) and writes the same dibits twice, as a float symbol file at the nominal levels with a
little noise and as a soft symbol capture at full confidence. Replayed with a frame log, both must decode the same
AMBE frames, at least 200, and the float replay must count errors in exactly the frames the full-confidence replay does
(random voice bits leave Golay something to correct in nearly every frame); a `-c` capture of the float replay must
replay to the same frames and counts. Measured against the fixed CQPSK levels, as they were before reliabilities followed
the slicer, a float symbol file's reliabilities read 0 and every count with them. Error counts are
reliability-weighted, so the float replay's are not the full-confidence replay's numbers, only nonzero in the same
frames. That frame-for-frame match is a strict pin: it holds while the weighting never rounds a corrected frame's count
down to 0. If a later change to the weighting makes it fail, check whether the differing frames are such roundings
before treating it as a coordinates regression.

`provoice` is the sigidwiki ProVoice clip, one 3.5 s transmission (issue #588). Unlike the other audio sources it was
recorded from a receiver's de-emphasized audio rather than from its discriminator: its 9600 baud clock line is there,
but the roll-off smears each transition across its neighbours and, as recorded, it gives no frame sync at all. The
builder undoes a single-pole 225 us de-emphasis (`AUDIO_DEEMPHASIS_US`) before remodulating it; swept over 150-500 us
with the hard-decision decoder of the time, that value decoded the most frames at under one correction per voice
frame. Under `-fp` and `-fh` the fixture decodes 40 ProVoice frames, 160 IMBE 7100x4400 voice frames, 86 of them with
nothing to correct. Nothing in a ProVoice frame can fail a
check: its header carries no CRC, BCH or parity, and the Golay(23,12) and Hamming(15,11) codes that protect the voice
are perfect codes, which decode any input to some codeword. So `DECODE_IQ_PROVOICE` and `DECODE_IQ_PROVOICE_EDACS`
assert on what `-Z` prints: the 64-bit header field after the LID, the same in 30 of the 40 frames (the rest are a bit
or two off, since nothing protects it). `DECODE_IQ_PROVOICE_IMBE` asserts a voice frame that decoded with no correction. With ±45 counts of added
noise the header still matches 21-25 times, and no other preset prints a ProVoice line from it.

`dstar` is the sigidwiki D-STAR clip, its first 4 s: a repeater's 7-frame reply behind its header, closed by its end
pattern, then a call behind its own header, which the fixture ends inside. Under `-fd` it decodes 107 AMBE 3600x2400
voice frames, none needing correction: the reply's 7 and the call's first 100. The frame the capture ends in and
the rest of that superframe are not decoded (issue #1124): the reader has nothing to commit once the capture is over,
and a frame of which any symbol was not committed is no frame of the call (five frames of all-one bits were played
there before). `DECODE_IQ_MBE_CAPTURE_DSTAR` bounds its count from above as well (`MAX_FRAMES`), since no build can
find more whole frames in the fixture.
`DECODE_IQ_DSTAR` asserts the source callsign from the slow data, and `DECODE_IQ_DSTAR_AMBE` (issue #599) asserts what
`-Z` prints for the first frame of the first voice superframe. The hard and soft decoders give the same payload for
every frame of the transmission; they differ only in the superframe behind the header matched in noise.

`dstar_resync_synth` (249 kB, `DSTAR_RESYNC_NAME` in `tools/build_iq_fixtures.py`, issue #1124) is a generated D-STAR
transmission entered without its header: GMSK under seeded noise 30 dB below the carrier, 127 voice frames that are
valid AMBE 3600x2400 code words whose decoded bits carry a mark and the frame's own number, so `-Z` prints
`AMBE 5A3` and the number in three hex digits and a case can name the frames it wants (the generator's encoder was
checked against mbelib-neo's `mbe_encodeAmbe3600x2400Frame()` on random frames). Two exact resynchronization words
confirm it; then word 2 has one wrong bit, word 4 four (none of which makes it read as an end pattern's start or as
bit synchronization) and the end pattern three. `DECODE_IQ_DSTAR_RESYNC` (`tests/dstar_resync_check.cmake`) wants the
whole run in order: every frame from 22 to 126 once with no correction; the slow data line of each superframe but
the one read behind the unreadable word (frames 85-105), which is what tells a word taken within the tolerance from
a coast; the end on the pattern; nothing after it. Frames 43-63 behind the damaged word and 64-84 behind the intact
word after it are the two groups of 21 an exact hunt lost to one wrong bit, the second to the no-carrier pass that
reset the confirmation. Before the fix the fixture decoded frames 22-42 and no end; with the tolerance alone turned
off it fails on the missing slow data. Being generated, it reproduces under `--verify`; the same bytes decode to the
same lines built by gcc and clang, debug and release.

`dpmr_synth` is the exception to all of that: it is modulated from the CCH
reference vectors in `tests/protocol/dpmr/fixtures`, the same vectors
`DPMR_REFERENCE_VECTORS` decodes, as continuous-phase 4FSK at 2400 baud with
dPMR's ±1050/±350 Hz deviations. It was made because the off-air `dpmr` recording
was thought to carry no recoverable CCH (issue #407); the recording is received at
inverted polarity, and read with `-xd` it decodes (issue #890: its nine headers,
all 18 MI copies, pass the CRC-8 from a zero register, and 56 of its 57 CCH frames
pass both CRC-7 halves; `DECODE_IQ_DPMR_OFF_AIR`). `dpmr_synth` is correct by
construction, in the default polarity: every CCH CRC-7 in it passes, and
`DECODE_IQ_DPMR_SYNTH` asserts the identity the vectors encode. Its voice payload is deterministic filler, so
the run reports vocoder errors; the CCH is what it pins.

`m17_lsf_weak` (`M17_SYNTH`, 233 kB) is synthetic as well: four M17 voice transmissions, each a preamble, a link setup
frame, one LICH superframe of stream frames and the EOT marker, at M17's root-raised-cosine pulse (roll-off 0.5) and
2400 Hz outer deviation, with 0.2 s of noise alone after each, in complex Gaussian noise at 9 dB S/N inside 12.5 kHz
(seed 807). The frames come from the fixture builder's own M17 encoder, which `m17_self_check()` holds to the LSF and
stream frame hashes in `tests/protocol/m17/fixtures/m17_reference_vectors.h`. The committed `m17` capture is joined in
the stream and has no LSF, and the LSF is the frame M17's matched filter switches on at (issue #834; a filter switching
on from a cold history once cost it its CRC, #399). `DECODE_IQ_M17_LSF_WEAK` (`-fz`) and `_AUTO` (`-fa`) run `-Z` and
need at least three LSFs whose CRC passes on their own frame (the check printed on the bytes' line, which a
LICH-reassembled LSF prints on a line of its own) and three complete LICH superframes. Without the filter this
realization decodes neither; with it, four of each under both presets.

`m17_lsf_clean` (`M17_SYNTH`, 323 kB) is the clean case: eight shorter LSF-first transmissions (two stream frames each,
0.2 s gaps) at 30 dB, each delayed by its own fraction of a sample, seed 10. Over 576 such transmissions (36
realizations, both presets) every LSF decodes; before issue #834 about one in five failed, because the hunt left the
grid up to two samples off the preamble's symbols and each EOT left the next hunt slicing against the levels its
marker skewed. `DECODE_IQ_M17_LSF_CLEAN` and `_AUTO` need all eight LSFs and eight `LC: 2/6`; this realization decoded
7 under `-fz` and 2 under `-fa` before issue #834. `m17_lsf_offair` (140 kB) is cut from the m17-fme recording at its
second transmission's start, where the stream LSF is sent twice: `DECODE_IQ_M17_LSF_OFFAIR` and `_AUTO` need the
stream's frame 0 (`FSN: 00000`) and no packet or EOT sync, where before the hunt matched both inside the repeated
LSF.

`p25p1_c4fm_no_hdu_synth` (287 kB, `P25_NO_HDU_SYNTH_NAME`) is two clean P25 Phase 1 C4FM calls with no HDU from
`tools/scan_quiet_reception.py`'s LDU generator (`p25_ldu_bits()`), each six LDUs whose voice frames are IMBE frames of
all-zero parameters (`p25_imbe_silent_bits()`: every codeword known, interleaved as `p25p1_const.h` reads them), keyed
for 1 ms either side and with the carrier off for 0.3 s before, between and after them. `DECODE_IQ_P25P1_C4FM_NO_HDU_F1`
needs all 108 IMBE frames, at least the 90 outside the two calls' first LDUs with no correction at all, and none with
more than five. A call's first LDU reads without correction too when the hunt matched its sync word exactly, since the
grid is then placed on that word; the word just after the key-up ramp can come out one sign off by rounding alone (the
optimized builds read the first call's that way: 99 frames without correction, against 108 in Debug), and the
hunt-wide tolerance then accepts it on the grid the hunt left, a sample late, at up to five corrections a frame. `_FA`
needs 99 frames (the AUTO hunt's rotation can miss the first call's first LDU1) and none with more than two
corrections. Before the FSK discriminator's fixed scale the first LDU of each call needed up to 13 corrections a frame
(`-f1`) and 9 (`-fa`).

`nxdn96_synth` (192 kB), `nxdn48_synth` (384 kB) and `ysf_synth` (192 kB) (`SLICER_SYNTH`, issue #834) are clean
frames from `tools/scan_quiet_reception.py`'s generators (`nxdn_levels()`, `ysf_levels()`, the same symbols its
threshold rows send): 50 NXDN RDCH voice frames at each rate (RRC 0.2 x sinc, NXDN TS 1-A, 2400 / 1050 Hz) and 20 YSF
V/D mode 2 frames (RRC 0.2, 2700 Hz), at half full scale and with no noise. Both sync words carry inner symbols (the
FSW two, the frame sync seven); the decoder set its slicer from them as if every symbol were outer and read each frame
at the phase the hunt's crossing loop left on the word. Each NXDN fixture carries the dibits it sent in
`<name>.dibits` ('0' +1, '1' +3, '2' -1, '3' -3), and `tests/symbol_capture_check.py` compares them with the
decoder's `-c` symbol capture: `DECODE_IQ_NXDN96_SYNTH_SYMBOLS` and `DECODE_IQ_NXDN48_SYNTH_SYMBOLS` need every frame
from the first the decoder reads to the last but one (whose end the clip cuts out of the filters) clean outside the
FSW, which the hunt records by sign only. NXDN48's hunt accepts on a second FSW hit, so frame 0 is the hunt's and frame
1 the first read (`--skip-frames 1 --expect-frames 48`); NXDN96 reads frame 2 first (`--skip-frames 2
--expect-frames 47`). Before the #834 fix 7 (NXDN96) and 33 (NXDN48) of the 46 frames after the first three read clean,
after it all 46. NXDN48's frames 1 and 2 still read 51 and 6 symbol errors, on the grid the hunt's crossing loop left a
third of a symbol off, until issue #1055 measured the word that acquires on the matched filter's raw history. `DECODE_IQ_YSF_SYNTH` needs 19 of the 20 FICHs; 9 passed before the fix, 20 after it. The
checker needs only the Python standard library and registers when CTest finds Python 3.

`ysf_acquire_synth` (58 kB, `SLICER_SYNTH`, issue #938) is five frames of the same YSF generator (payload seed 901)
with 50 ms of unmodulated carrier either side (the first and last I/Q sample repeated, 0 Hz deviation) under seeded
receiver noise 30 dB below the carrier, and carries its `.dibits` too. The lead is part of the case: without it the
hunt acquires on a later frame and the failure does not occur. So is its noise: on a noiseless carrier the
discriminator reads float rounding around 0, the hunt's crossing loop walks the grid on that rounding's sign, and a
clang `-ffast-math` build met the frames on another grid, acquired a frame later and never reached the failure. With
the noise, GCC and clang builds at `-O0` and at `-O2 -ffast-math` read the fixture symbol for symbol alike. Before
issue #1034 the second frame's word was the first the symbol anchor measured after the acquisition, read while the
hunt's crossing loop walked the grid: measured on the centres it was read on, it moved the grid two samples where one
was due, and the third frame's word, held on that grid, read the +1 between a +3 and a -3 at its 18th symbol as
negative, so the frame was lost (issue #938, fixed by measuring the word on those centres and on the grid without the
walk, and moving only as far as both agree). The first frame, the one the hunt acquires on, was read where the
crossing loop left the grid, with 45 symbol errors. Now its word is measured on the matched filter's raw history, and
the second frame's word is measured against the crossing loop's walk since that frame as well
(`ANCHOR_MEASURE_UNWALKED`, `docs/code_map.md`). `DECODE_IQ_YSF_ACQUIRE_SYMBOLS` needs all four frames checked (`--skip-frames 0
--expect-frames 4`: every frame before the last) clean outside the sync word, and `DECODE_IQ_YSF_ACQUIRE` the third
frame's FICH (`FN: 3/8`). Before the #938 fix 1 of the 3 frames after the first read clean and FN 3/8 was missing.
`--expect-frames` fails a capture that let the checker score fewer frames than the fixture sends, which would
otherwise pass on the frames it held.

`ysf_reacquire_synth` (85 kB, `YSF_REACQUIRE_NAME`, issue #1034) is two transmissions of three frames of the same
generator (payload seeds 1034 and 1035; FN 1-3/8, then 5-7/8) with 0.15 s of carrier between them and 50 ms either
side, all under seeded receiver noise 30 dB below the carrier. The hunt acquires the second transmission with the YSF
filter still on, so its first word is measured on the raw stream a group delay ahead of the grid. Its `.dibits` holds
one line per transmission, which `tests/symbol_capture_check.py` aligns one after the other.
`DECODE_IQ_YSF_REACQUIRE_SYMBOLS` checks the first frame of each (`--skip-frames 0 --check-frames 1
--expect-frames 2`): 48 and 35 symbol errors before the fix, none after it; a build that measured only unfiltered
words still read the second with 35. GCC and clang at `-O0` and at `-O2 -ffast-math` read both fixtures alike.

`ysf_header_synth` (98 kB, `YSF_HEADER_NAME`, issue #1056) is two transmissions that open on a header frame (DST
`ALL`, SRC `TEST01` and `TEST02`) with no preamble, each followed by three V/D mode 2 frames, after 0.1 s of receiver
noise with no carrier, with 0.1 s of it between them and 50 ms after, 30 dB above the noise. Over a gap with no carrier
the hunt's grid sits wherever the noise left it, so the header word is read while the crossing loop walks the grid in:
both headers read with a wrong sign and were missed (six syncs, no callsigns). The header payload comes from
`ysf_header_payload_bits()` (whitened CSD1/CSD2 with CRC-16, K=5 code, 9 x 20 interleave), checked against a payload
MMDVMHost's own header encoder produced before the fixture is written. `DECODE_IQ_YSF_HEADER`
(`tests/ysf_header_check.py`) needs both headers with both callsign blocks, six communications frames, exactly eight
syncs and no FICH failure. GCC and clang at `-O0` and at `-O2 -ffast-math` read it alike.

`ysf_subsample_synth` (125 kB, `SLICER_SYNTH`), `ysf_drift_synth` (125 kB, `YSF_DRIFT_NAME`) and `ysf_b2b_synth`
(163 kB, `YSF_B2B_NAME`) are issue #1035's: YSF symbols off the 48 kHz grid by a fraction of a sample and on a
transmitter clock off the grid's, each with 50 ms of carrier either side under seeded receiver noise 30 dB below the
carrier. `ysf_subsample_synth` is twelve V/D mode 2 frames half a sample after the grid (the shaping filter's response
carries the delay); `ysf_drift_synth` twelve frames rendered at each symbol's own time (`ysf_timed_samples()`) on a
clock 80 ppm slow from a quarter sample after the grid; `ysf_b2b_synth` two transmissions back to back with no gap,
each a header, six V/D mode 2 frames and a terminator, the first on a clock 60 ppm slow from the grid, the second 60 ppm
fast from 1.25 samples after where the first ended (its `.dibits` one line per transmission).
`DECODE_IQ_YSF_SUBSAMPLE_SYNTH_SYMBOLS` and `DECODE_IQ_YSF_DRIFT_SYNTH_SYMBOLS` check every frame after the first two
(`--skip-frames 2`: read before a held word places an instant), the last included (`--check-last`: carrier follows
it): with the window, which the anchor moves in whole samples, 3 and 9 of the 10 read clean; at the sub-sample instant,
every one. `DECODE_IQ_YSF_B2B_SYNTH_SYMBOLS` checks the first transmission's the same way and the second's from its
header on (`--skip-frames 2,0`, one count per transmission): main reads 8 of the 14 clean, this build 12 (`--min-clean
0.85`); the hunt, on the window as main's, misses the second's terminator word, main's too, and one of the second's
frames keeps a symbol error. At 30 dB the drift alone does not fail a frame read
at the word's instant held all frame long; `DSP_SYMBOL_YSF_SUBSAMPLE` pins the loop that follows it (+-100 ppm, its
bound failing without the loop). GCC and clang at `-O0` and at `-O2 -ffast-math` read the three alike.

`nxdn48_reacquire_synth` (237 kB, `NXDN48_REACQUIRE_NAME`, issue #1055) is three NXDN48 transmissions of eight RDCH
voice frames of the NXDN generator (payloads drawn in turn from one generator), after 0.1 s of carrier and 0.15 s apart,
the whole signal half a sample late and under receiver noise 40 dB below the carrier in the 6.25 kHz channel. The hunt
acquires each transmission on its first frame's word with the grid several samples off, where NXDN48's crossing loop
left it. `DECODE_IQ_NXDN48_REACQUIRE_SYMBOLS` checks every frame but each transmission's last (`--skip-frames 0
--expect-frames 21`): before the fix the first frames of the first two transmissions read 50 and 59 symbol errors; a
build that moved the grid but kept the slicer the FSW set read 11 and 19 there (inner symbols as outer), and the fix
none. GCC and clang at `-O0` and at `-O2 -ffast-math` read it, `nxdn48_synth` and `nxdn96_synth` alike.

`nxdn48_reset_synth` (a sidecar on `nxdn48_synth.iq`, `NXDN48_RESET_NAME`, issue #1055) puts a RETUNE and a RESET where
`nxdn48_synth`'s second frame starts, so the stream restarts inside the symbol the hunt is reading and that frame's FSW
is the first word on the new stream. `DECODE_IQ_NXDN48_RESET_SYMBOLS` requires 47 decoded SACCH lines and no SACCH CRC
failure: when the restarted symbol's samples did not count towards the raw history, the word was not measured and the
two frames after the reset failed their SACCH (45).

`DECODE_IQ_DSTAR_AUTO_HUNT` and `DECODE_IQ_P25P2_CC_AUTO_HUNT` assert on an `SPS hunt:` rotation line rather than a
decoded payload. The `dstar` (4 s) and `p25p2_cc` (2 s) fixtures are shorter than one full hunt rotation (~6 s at
48 kHz), so under `-fa` they cannot be expected to decode; what they can prove is that the hunt is not pinned on its
starting profile, which is the defect those cases cover.

`DECODE_IQ_YSF_AUTO_HUNT` covers the opposite direction, the one issue #391 names: a handler that reports its frames
validated nothing while decoding them rotates the hunt off live traffic. Every other fixture that exercises a
protocol which reports a verdict pins its frame type (`-fy`, `-fh`, `-fn`, `-fi`, `-fz`), so the hunt is inactive in
it. The `ysf` capture is 6 s — one full rotation — and decodes on the hunt's starting profile, so it can assert both
halves: the payload still decodes under `-fa`, and no `SPS hunt: trying` line appears at all. Reporting every YSF
frame unproductive drops the payload from 23 hits to 13 and steps the hunt to 20 sps partway through the capture.
`dsd_neo_add_iq_decode_test` takes the "must be absent" regex as an optional fifth argument.

`DECODE_IQ_P25P1_CQPSK_VOICE_AUTO_HUNT` covers issue #400, the same rule as the YSF case read the other way. A
handler's credit is bounded by what it read, and P25p1 reads 33 symbols when the NID fails against 134 of a
~180-symbol slot when a one-block TSDU decodes, so a channel that was decoding still lost the profile to the failures
between its frames. The `p25p1_cqpsk_vc` capture is already registered under `-f1 -mq`; under `-fa` it steps to 20
sps partway through on `main` and finishes in dPMR, so holding the profile is what the negative half of this case pins.
Both halves were confirmed stable over repeated runs on `dev-debug`, `asan-ubsan-debug` and `tsan-debug`. Under `-fa`
the modulation vote never picks CQPSK on this capture, so that hunt runs the FSK discriminator path; it is
`DECODE_IQ_P25P1_CQPSK_VOICE_AUTO_HUNT_UNLOCKED` now, and `DECODE_IQ_P25P1_CQPSK_VOICE_AUTO_HUNT` runs `-fa -mq`, the
same protocols on the CQPSK chain. The `-mq` lock lets the hunt rotate only among profiles with the same timing, which
prints no `SPS hunt: trying` line, so there the negative half guards against a timing change.

The P25 CQPSK fixtures run the CQPSK chain only with `-mq` after the preset. `-f1` sets C4FM modulation and the last of
the two options wins, so `-f1` alone (how `DECODE_IQ_P25P1_CQPSK_CC`, `_VOICE` and `_SIMULCAST_CC` were first
registered) and `-mq -f1` both demodulate them on the FSK path; the replay jitter host's `REPLAY STREAM` line shows it
(`cqpsk_symbols=0`). They are registered under `-f1 -mq` now, and the same goes for an A/B of a CQPSK change.

Its payload assertion changed in issue #388, and the reason is worth recording: it had been
`ALG ID: 0xC0 KEY ID: 0x3900`, which is not in this capture. The `-f1` preset emits no `0xC0` anywhere in it, reading
three clear-voice headers (`ALG ID: 0x80 KEY ID: 0x0000`) and six `Group Voice Channel User` grants. What `-fa`
produced was a corrupted read of one of those clear headers — the run decoded zero grants, two headers and 127 header
errors — and the case had been asserting that artifact. Holding the 4800/4 co-tenants off the frame brings the `-fa`
run in line with the native one (seven grants, four clear headers, irrecoverable header errors 3 → 0), so the
assertion is now the same real payload `DECODE_IQ_P25P1_CQPSK_VOICE` asserts. The lesson generalizes: an
AUTO case should assert a payload the native preset also produces, or it can end up pinning the corruption it was
meant to catch.

`DECODE_IQ_P25P1_C4FM_CC_AUTO_HUNT` covers issue #388 proper. P25 Phase 1 C4FM's own profile is where the hunt
starts, so the `p25p1_c4fm_cc` capture needs no rotation and gets none — the failure was entirely the company 4800/4
keeps. NXDN96's ten-symbol sync word and M17's alternating-run preamble both fire on P25 payload, and each false
frame consumes symbols the next sync needed, warm-starts the slicer from that payload, and takes the `lastsynctype`
that keeps the C4FM threshold tracker engaged between frames: 26 decoded NACs under `-f1` became none under `-fa`,
every P25p1 sync reading `NAC: 000 duid:EE`. With the span guard the capture decodes 23 of those 26 under `-fa`. The
three still missing are the frames ahead of the first accepted P25p1 sync, which is the earliest point anything can
know P25p1 is on the channel — an evidence-based guard cannot cover its own bootstrap. The case asserts presence
rather than a count, per the policy above, plus the absence of any hunt rotation.

`DECODE_IQ_M17_AUTO` covers issue #399. M17's own profile is where the hunt starts, so the `m17` capture needs no
rotation and gets none: it must publish the same identity under `-fa` that `DECODE_IQ_M17` asserts under `-fz`.
Before the fix it published nothing, because AUTO demanded an exact repeated preamble marker that real M17 never
presents, and because `-fz` switched the matched filter off through the global `use_cosine_filter` while AUTO left it
on over every M17 payload, switching on from a cold history. M17 now runs its own filter after a sync under both,
behind the seam that pays off the switch (issue #834; `DECODE_IQ_M17_LSF_WEAK` above). A BERT transmission has no
fixture; under `-fa` its first frames report unproductive to the SPS hunt until PRBS9 locks, which is the price of a
frame type that carries no CRC of its own.

The other half of #399 — that a capture containing no M17 does not decode any — is pinned in
`FRAME_SYNC_INTERNAL_HELPERS` (`test_m17_alternating_runs_alone_are_never_a_sync`) rather than as a reject case on
the `dstar` fixture. A reject case there was tried and removed: at the time, how far the hunt got through a 4 s
capture under `-fa` depended on front-end and thread scheduling, so the run varied between builds and between
presets, and the assertion failed under `tsan-debug` while passing repeatedly under `dev-debug`. Replay no longer
depends on scheduling (issue #572), but how far the hunt gets still depends on its phase: anything that shifts its
timeline by a few samples, the front end's latency or an event's offset, can move it, so it still differs between
builds (see [Replay determinism](#replay-determinism-issue-572)). Only assertions that hold whatever that phase
belong in an `-fa` decode case, which is why the AUTO cases here assert either a payload the capture always reaches
or a hunt line that always prints.

Reject cases assert the opposite: that a fixture produces *no* decode. `dsd_neo_add_iq_reject_test` takes a
`NOT_EXPECTED` regex alongside the usual `EXPECTED` one, so a run that printed nothing at all cannot pass by
default. `noise_floor` is 10 s of synthetic complex Gaussian receiver noise (seed 398, sigma 16 LSB, regenerated by
`python3 tools/build_iq_fixtures.py --derived-only`) with no signal in it whatsoever. The `DECODE_IQ_NOISE_FLOOR_*`
cases assert `Total audio errors: 0`, which is the count of vocoder frames the decoder synthesized: before issue
\#398's confirmation gate this fixture produced 89 of them under `-fn` and 49 under `-fi`, decoded from nothing.
They deliberately do not cover `-fa`, where how far the hunt gets moves with its phase.

There is no `-fa` hunt case on `noise_floor`, and the measurement behind that is worth recording. Issue #391's
remaining set — DMR, P25 Phase 2 and X2-TDMA, the handlers that report no verdict — is bounded by arithmetic
rather than by a verdict, so a replay assertion cannot see it. Under `-fa` the fixture completes six rotations in its
10 s; defeating the verdict gate in `frame_sync_sps_hunt_note_handler_consumption()` gives five, and every individual
`SPS hunt: trying` line still prints in both. Only the rotation *count* separates them, and how far the hunt gets is
exactly the phase-dependent quantity that keeps a reject case off the `dstar` fixture above. So the property is pinned
where it can be stated exactly, in `FRAME_SYNC_SPS_HUNT_FALSE_SYNC`
(`test_no_verdict_handlers_still_rotate_at_the_noise_cadence`): a handler consuming a dPMR FS2 frame's 372 symbols on
the default productive verdict still reaches its dwell at the cadence that matcher reaches on noise. Both bounds are
mutation-checked — raising the consumption past half the period, or tightening the period below twice the
consumption, pins the profile and fails the case. dPMR itself has since left that set, and the two cases beside it
cover what it does now: at the real 384-symbol frame cadence, which is inside the arithmetic's reach, a carrier whose
CCH decodes nothing still rotates, and one whose CCH decodes on three frames in four holds.

There is no `-fa` case on `nxdn48` for issue #445 either, and for the same reason plus one of its own. The guard
that issue added withholds the NXDN96 and M17 matchers on 4800/4 while a 2400/4 transmission has recently proved
itself, so seeing it work in a replay needs the hunt to complete a rotation *after* a proof — and the `nxdn48`
fixture is 6 s, about one full rotation, which is precisely the phase-dependent regime that keeps a reject case off
the `dstar` fixture above. The change also leaves the hunt's own accounting untouched, so an `-fa` case would mostly
re-assert rotation behaviour that did not move. The property is pinned exactly instead, in
`FRAME_SYNC_INTERNAL_HELPERS` (the matchers stand down inside the span and are live again past it, the level blend
still runs while the sync is withheld, the guard is scoped to its arming protocols and to the profile proved, and it
survives the `symbolcnt` wrap) and in `FRAME_SYNC_POLICY` (the predicate's truth table and both span boundaries).
`DECODE_IQ_NXDN48`, `DECODE_IQ_NXDN96`, `DECODE_IQ_M17` and `DECODE_IQ_M17_AUTO` are the guard that real acquisition
still happens; none of them carries a 2400/4 proof, so they exercise the un-armed path.

What that issue *did* measure is worth recording, because it says something about this suite's limits. The obvious
root-cause fix — letting a passing NXDN CRC report `DSD_FRAME_VERDICT_PROFILE_PROVEN` so a live call holds its rate
against rotation — makes the decoder worse, and no test here would have caught it. Restarting the dwell keeps
`dsd_state::sps_hunt_counter` away from the budget exit in `getFrameSync()`, and that exit is what runs the no-sync
hooks that end a call and clear the state the next one is assembled from. On the uncommitted 35 s four-channel
NXDN48 capture from issue #373, ten rotated replays per build (`tools/replay_ab.sh`) scored 75 NXDN48 syncs and 11
voice calls per run on `main` against 66 and 9 with the verdict change, every paired repeat worse. Single replays
could not see this then: the same build scored anywhere from 57 to 94 NXDN48 syncs run to run under `-fa`, which is
wider than the effect. Replay is repeatable now, so a build scores the same on every replay, but that score is one
draw of the hunt's phase against the calls, which a change to the hunt's timeline can move by as much;
[Replay determinism](#replay-determinism-issue-572) says how to judge such a change across captures and their
realizations instead. Decode *volume* under the hunt is not covered by the `iq-decode` suite, which asks only whether a
build still decodes.

#### WAV I/Q replay and replay resampling (issue #701)

No WAV recording is committed. `dsd-neo_test_iq_wav_fixture_tool` (`tests/io/iq_wav_fixture_tool.c`) writes them into
the build tree (`<build>/tests/iq_wav_fixtures/`) from the committed fixtures, and the `IQ_WAV_FIXTURES` test, a CTest
fixture setup in the `iq-decode` label, runs it once for every case that replays one:

- `scbs_s24/tetra_scbs_50k_s24.wav`: the unmodified 50 kHz `tetra_scbs_real_air_50k.cs16` as 24-bit PCM (each sample
  shifted left 8 bits, exact), with a `meta` chunk, an odd-sized `LIST` chunk and its pad byte, and an `auxi` chunk
  giving the centre (467.913 MHz) and a start time.
- `call_48254/tetra.wav`: `tetra_call_real_air_72k.iq` resampled to 48,254 Hz by the tool's own double-precision
  windowed-sinc filter, as 24-bit PCM laid out as the issue's recording (a 1016-byte `meta` chunk, no `auxi`, no
  frequency in the name), with the issue's hand-written `cf32` sidecar beside it as `tetra.wav.json`.
- `call_known_centre/tetra_call.wav`: the same samples with an `auxi` chunk giving the carrier's centre, 426.7 MHz.
- `pow2/tetra_bsch_2304k.wav`: `tetra_bsch_synth_72k.iq` upsampled x32 to 2.304 MS/s as 16-bit PCM, a rate that
  reaches 72 kHz through the half-band chain alone.
- `u8/tetra_bsch_72k_u8.wav`: `tetra_bsch_synth_72k.iq`'s `cu8` bytes, unchanged, as 8-bit unsigned PCM.
- `if/<fixture>_<variant>.wav` (issue #947): 48 kHz fixtures as a receiver's 12 kHz IF output records them, for the
  `DECODE_IQ_IF_*` cases (the DMR one named `dmr_voice_20261015_123456Z_<variant>.wav`, a start time). The capture,
  widened as replay widens it, is limited to +/-10 kHz by a windowed-sinc low-pass (its mean is kept: an FM capture's
  mean is its carrier line, not an offset) and made real at its own scale, so a level the replay measures is the
  capture's (one whose band-limited peak would pass 0.95 is scaled to peak there): x[n] = Re{z[n] e^(+j 2 pi 12000 n /
  48000)}, from the conjugate of z for an inverted IF. `mono` is a one-channel 16-bit WAV, `right` 16-bit stereo with
  silence on the left, `both` 32-bit float stereo with the IF on both channels, and `_inv` marks an inverted IF.

The end-to-end cases (`iq-decode`, radio builds):

| Case | What it pins |
| --- | --- |
| `DECODE_IQ_TETRA_REAL_AIR_SCBS_50K` | The unmodified 50 kHz capture under its hand-written sidecar `tetra_scbs_real_air_50k.cs16.json` (no WAV): resampled to 72 kHz (`Rate chain: capture=50000 Hz resampled to 72000 Hz`), at least 25 MCC 250/MNC 13/colour `0x2C` identities (79 in dev-debug, the measured baseline; the assertion stays at 25), and no TETRA rate warning. |
| `DECODE_IQ_TETRA_WAV_SCBS_S24`, `IQ_INFO_WAV_SCBS` | The same capture as a 24-bit WAV: the same identities and resampling, the WAV summary line with its `auxi` centre, no rate warning, no `Please specify a frequency`, no `CLIP`; and its `--iq-info` (container, encoding, rate, `auxi` centre and start time, duration, the 72 kHz plan, `Replay compatible: yes`, no warning). |
| `DECODE_IQ_TETRA_WAV_POW2` | The 2.304 MS/s WAV decimated by 32 to 72 kHz with no resampling (`base_decim=32`, no `resampled to`). |
| `DECODE_IQ_TETRA_WAV_CALL_48254` | The issue's case: the 48,254 Hz recording under `-fT -Z` decodes the call as the 72 kHz fixture does, at least 200 BSCH identities (232), the D-SETUP twice and at least 40 TCH/S bursts whose class-2 CRC passes (48), with no rate warning, no frequency refusal and no clipping. |
| `DECODE_IQ_TETRA_WAV_SIDECAR_NOTICE` | The same recording opened by its sidecar: the replay names the sidecar it ignores and decodes from the WAV's header. |
| `DECODE_IQ_TETRA_WAV_CALL_EVENT` | The known-centre recording publishes the group call to the event history (`-J`), as `DECODE_IQ_TETRA_REAL_AIR_CALL_EVENT` does for the 72 kHz fixture. |
| `DECODE_IQ_TETRA_WAV_U8_MATCHES_CU8` | The 8-bit WAV of a `cu8` fixture's bytes decodes line for line as the `cu8` sidecar replay (`tests/iq_decode_match_check.cmake`), so the u8 conversion adds no DC offset. |
| `DECODE_IQ_TETRA_WAV_UNKNOWN_CENTRE_LOOP` | The recording with no centre under `--iq-loop`: three passes, each after the first decoding line for line what the second did, the first (from a cold decoder) at most 2 fewer of each count. `tests/tools/iq_loop_passes_check.py` splits the passes at the replay's `--iq-loop rewound` lines, so the case registers only where CMake finds Python 3. |

`iq_decode_check.cmake` takes `EXPECTED2`/`MIN_MATCHES2` and `EXPECTED3`/`MIN_MATCHES3` for these cases: further
payloads the same run must print, at least as often (1 by default).

The unit tests:

| Case | What it pins |
| --- | --- |
| `IO_IQ_WAV` | The parser's container rules (RIFF, RF64 and BW64 with chunks after `data`, unfinalized RIFFs with RIFF size 0 and 0xFFFFFFFF, pad bytes and the ambiguous missing-pad layouts, `fmt` after `data`, an empty `data` chunk refused), every encoding and EXTENSIBLE through the reader's `cf32` conversion, 64-bit float extremes (DBL_MAX, infinities, NaN), the reader's partial-read contract (complete frames of a short read returned, the error on the next call; reads smaller than one frame), truncation, rewind and seek, the refusals with their messages, the centre and start time from `auxi` and from file names, `--iq-info`, a sidecar beside a WAV (bogus, or semantically invalid) ignored whether the replay is opened by the `.wav` or the `.json` path, and an unfinalized WAV read near its end past 4 GiB (a sparse file; skipped where the filesystem cannot make one). |
| `PLATFORM_FILE_LARGE` | `dsd_stat_path()`/`dsd_fstat()` sizes and `dsd_fseek64()`/`dsd_ftell64()` offsets past 2 GiB and 4 GiB, on sparse files (skipped where they cannot be made). The sparse fixtures (`tests/test_support/sparse_file.h`, also used by `IO_IQ_WAV` and `CORE_WAV_SIZE_PROBE`) set the file's end without writing the gap: on Windows the file is marked sparse, then its end is set with `SetFilePointerEx()` and `SetEndOfFile()` (`_chsize_s()` would write the gap as zeros, which NTFS allocates). |
| `DSP_IQ_RESAMPLER` | The ratio and its ppm error per case (48,254 to 72,000 Hz is 4063/2723, +0.01 ppm), the filter's edges, passband ripple within 0.1 dB and at least 60 dB at every frequency that folds into the protected band (2.048 to 1.152 MS/s, 48,254 Hz to 72 kHz and others), tone frequency, group delay (measured against the reported one), output independent of how input is cut into calls, no I/Q cross-talk, a clear equal to a fresh design, the output bound, and the refusals. |
| `IO_IQ_REPLAY_RATE_PLAN` | Every committed fixture sidecar keeps its recorded chain (and every TETRA one under TETRA but the 50 kHz source, which is resampled), the fold of a power-of-two `post_downsample`, the general rule's examples, an explicit request met exactly, the refusals, the applied config passing the replay validators, and the chunk rule (`dsd_iq_replay_chunk_bytes_for()` equal to `dsd_iq_replay_chunk_bytes()` at equal rates, and a resampled chunk within one live transfer). The source-neutral planner (issue #743): for 28 stream rates from 8 kHz to 1.152 MS/s at TETRA's 72 kHz, 48 kHz and 24 kHz, a WAV's and an explicit sidecar's replay plans equal `dsd_iq_plan_general_rate()`'s and a stream's equals the sidecar's, with its R = D x 2^k shape; the stream refusals in its own words (a stream above the 3.2 MS/s ceiling among them, a sidecar at that rate still planned) and the replay's unchanged; and the live block size (`dsd_iq_live_block_samples()`, the replay's equal-rate chunk in samples). |
| `IO_RTL_REPLAY_RESAMPLE` (radio) | A 48 kHz `cu8` capture with the fs/4 shift, a `MUTE`, a `RETUNE` and `RESET` and a second `MUTE`, replayed at its own chain and under TETRA at 72 kHz: each TETRA block is the native block of the same capture span resampled, the resampler starting over at each event, media spans contiguous but for what a `MUTE` omits, the input level taken from the raw chunk, and identical blocks fast, realtime and with short reads; and a 30 kHz WAV with no centre looping under `--iq-loop`, every pass the same. |
| `IO_RTL_REPLAY_RESUME` (radio) | A replay stopped part way and resumed from `rtl_stream_replay_checkpoint()`: after a `MUTE`, after a `RETUNE` (opening on its centre) and on a second `--iq-loop` pass, the resumed replay's blocks are the straight replay's from the checkpoint on, sample for sample, with its media time going on from the checkpoint; and resumed at an explicit 24 kHz or under TETRA's 72 kHz, from the same media time. |
| `APP_COMMAND_QUEUE` (`test_replay_*`) | Over a fake replay stream: `RTL_SET_BW` on a replay re-plans and resumes from the checkpoint with the request kept, a switch to TETRA and back re-plans each way, a config apply's `[mode] decode = tetra` and RTL-family `rtl_bw_khz` re-plan, and a re-plan that cannot go ahead leaves the session as it was: a refused plan stops nothing and puts the whole receive profile back, a failed start resumes the previous chain from the same checkpoint on the capture's clock, and when that fails too the replay restarts as any failed start's input does (from its start, on the system clock). |
| `RUNTIME_CONFIG_APPLY` | A startup RTL-SDR or rtl_tcp `[input]` `rtl_bw_khz` is an explicit request that outlives the input `--iq-replay` replaces; one that names no bandwidth requests none. |
| `FUZZ_IO_IQ_WAV` (fuzz presets) | `dsd_iq_wav_read_info()` and the replay reader over a WAV (open, read, seek) on arbitrary input; seeds in `tests/fuzz/corpus/io_iq_wav/`. |

#### Raw I/Q over the network (issue #743)

`DECODE_IQ_NET_*` (`tests/iq_net_decode_check.py`, label `iq-decode`, radio builds on POSIX) send committed fixtures,
converted with the standard library to the wire format a sending program writes, to `-i iqtcp:` or `-i iqudp:` at real
time, as a live sender does. A live stream has no end, so the harness watches the output until the counts are met (or
60 s pass), stops dsd-neo with SIGINT and requires exit 0 and no sanitizer report. What a block holds depends on when
the samples arrived, so the cases count CRC-gated decodes with margin instead of comparing lines with a replay. Every
live run measured, in dev-debug, ASan and TSan (TSan also pinned to one core), decoded each payload in full, as the
replay does; the counts below are those, with the threshold in brackets.

| Case | What it pins |
| --- | --- |
| `DECODE_IQ_NET_TCP` (needs `IQ_WAV_FIXTURES`) | The sender is a TCP server that keeps the connection open and quiet after the payload; each run must connect exactly once, counting a connection still waiting to be accepted at the stop. (a) `tetra_scbs_real_air_50k.cs16` as it is, `cs16` at 50 kHz in SDR++'s 1024-byte writes, `-fT` with FREQ: resampled to 72 kHz, 79 identities (25). (b) `tetra_call_real_air_72k` as `cf32` at 72 kHz, `-fT -Z` with FREQ 426.7 MHz: 232 identities (200), the D-SETUP twice (1), 48 TCH/S bursts whose CRC passes (40), and the group call in the event history (`-J`) on its carrier's frequency, as `DECODE_IQ_TETRA_REAL_AIR_CALL_EVENT` publishes it. (c) `call_48254/tetra.wav` cut to `cs16` at 48,254 Hz: resampled to 72 kHz, the same counts as (b). (d) `dmr_voice` as `cs8` at 48 kHz, `-fs`: the inverted polarity found and 51 CSBKs (40), with no voice burst and no RAS notice. None prints a TETRA rate warning or `CLIP`. |
| `DECODE_IQ_NET_UDP` | (d) in 1472-byte datagrams (GNU Radio's UDP Sink size, under macOS's 9216-byte default limit) with an empty datagram before, halfway and after: 51 CSBKs (35, fewer than TCP's since a datagram the host drops is gone). The port is picked free and the payload sent once dsd-neo says it is receiving on it and is still running 0.3 s later; when another process took the port first, dsd-neo exits refusing it and the harness tries a new one. |
| `DECODE_IQ_NET_ANALOG` (also `analog`) | `nfm_tone_synth` under `-fA` and `am_tone_synth` under `-fM`, as `cs16` at 48 kHz at the fixed gain `-n 50`, the monitor on stdout (`-o -`): at least 1.2 s of audio (1.48 s), the 1 kHz tone at 1000 Hz +/- 5 Hz in the 48 kHz output (1000.0), and its RMS level within 1 dB of the replay's (-15.06 dBFS NFM, -15.0 AM; -15.06 and -15.01 live). The NFM tone again at 24 kHz (low-passed and halved in the harness), which the input resamples to 48 kHz (`Rate chain: capture=24000 Hz resampled to 48000 Hz`): the same bounds (1.48 s, -15.06 dBFS, 1000.0 Hz). |

The unit and loopback tests:

| Case | What it pins |
| --- | --- |
| `IO_IQ_NET` (radio builds, every platform) | The input core on loopback. The spec parser: every form that reads (k/M rates, k/M/G frequencies, empty FREQ), each refusal naming its field, and the canonical text. The five wire formats' scaling (`cf32` bounded as the replay bounds it) and a partial sample carried across TCP reads at every byte split. The TCP reader: one-byte writes, a carry discarded at a reconnect, a stall told apart from a close, a stall seen when samples end a wait that began before its deadline (UDP too), a backoff and a stop that end at once (in a read, in a connect, or before one), and a refused connect. `IO_IQ_NET_RESOLVE` (POSIX): a stop while the reconnect's name lookup is held by the fake resolver returns at once. The UDP reader: datagrams that are not whole samples dropped, empty ones ignored, one sending program read at a time and another taken after a stall, a port in use refused, and a rebind after a stop. The rate warning (UDP, and TCP re-armed after a reconnect) and the error classes. |
| `IO_NET_IQ_STREAM` (radio builds) | The real stream against senders on loopback, with the stall clock injected: every block exactly one chunk, also after resampling up and after a gap; the input level published only over a whole block; a full input ring dropping whole blocks; the boundary run for a TCP reconnect, a TCP stall and resume, and UDP silence and a new sending program, with `net_reconnect` and `net_resume` reset as stream gaps; prompt stops; every tuner setter refused and a tune FAILED; the FP mode set on the reader thread; and a start that fails when the stream cannot open or its RATE is above the 3.2 MS/s ceiling. |
| `RUNTIME_IQ_STREAM_LIVE` (`tests/iq_stream_live_check.py`, label `iq-stream`, radio builds on POSIX) | dsd-neo itself on loopback. A UDP stream logs `I/Q stream: receiving on` once, and the port is already bound when it does. A start under `-fT` at 20 kS/s with no FREQ says the TETRA rate warning and the no-FREQ notice once each. A TCP stream with `--api`: a switch to TETRA logs the re-plan, says the no-FREQ notice once the stream restarts, and the sender sees a second connection, while `rigctl_connect_cfg` to a listening fake peer and a `manual_tune` are refused, so the peer never sees a connection; SIGINT exits 0. `-U` beside a stream exits 1 before the peer sees a connection. The run clears `DSD_NEO_CONFIG`, so a developer's config never loads. |
| `RUNTIME_CLI_IQ_STREAM_*` (CLI smoke, radio builds) | The startup lines: a TCP stream with nothing listening logs where it connects and exits 1 at the connect; the minimum-rate warning for TETRA (with the 36 kHz note and the no-FREQ notice), NXDN48 alone, a 12.5 kHz digital channel and an analog FM channel; neither line at 48 kHz with FREQ; and a RATE above the 3.2 MS/s ceiling, from `-i` (`_RATE_ABOVE_CEILING`) or a config (`_CONFIG_RATE_ABOVE_CEILING`), refused before it connects. `RUNTIME_CLI_IQ_STREAM_NEEDS_RADIO` (builds without radio support) refuses the spec. |
| `RUNTIME_ANALOG_CHANNEL` | The DSP target a replay or a stream is planned for (`dsd_input_dsp_target_hz()`: an explicit request, else the recorded bandwidth, else the mode's preset or 48 kHz, and a TETRA rate under TETRA), and the PLANNED rate policy: a stream's spec planned to that target before it opens, none for a spec that does not read or a rate no chain reaches, and the session's TETRA setting followed; and the stream plan check refusing a RATE above the 3.2 MS/s ceiling at any target, with the limit and the fix named. |
| `APP_COMMAND_QUEUE` (`test_stream_starts_say_their_rate_notes`) | Every stream start says its rate notes: a 20 kS/s stream with no FREQ under TETRA warns of the rate and says it cannot tie trunked calls, once each, when the RTL-SDR row brings it back, when a config switches to it, and when a switch to TETRA restarts it; a switch to TETRA that restarts nothing says them once for the start in force, and a second switch does not; a stream with FREQ at 48 kS/s says neither. |
| `RUNTIME_CLI_PARSE` (`test_bootstrap_refuses_config_iq_stream_without_spec`) | A config whose `iqtcp` or `iqudp` `[input]` keys build no spec stops startup with exit 1, naming the key and the parser's reason (`iq_host`, `iq_port`, `iq_rate`, `iq_format`), unless `-i` names the input, another one or the very one the config load left; a config whose keys build one starts. |

#### A receiver's IF audio input (issue #947)

The live `-i ifaudio` input reads a sound card, which no CI runner has, so its reader runs against a test double of the
platform audio input (`rtl_if_audio_test_set_ops()`, `DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS`), and one opt-in case runs
it on a real sound server.

| Case | What it pins |
| --- | --- |
| `IO_IF_AUDIO` (radio builds) | The reader against the double, into a real input ring: the open asks for the device named, whole (a ':' kept), exactly, at 48 kHz 16-bit stereo; a tone on the right lane comes out at its offset from the 12 kHz IF under right and mix (mix at half its amplitude, a quarter of its power), not left; a failed read reopens at once, then after 200 ms and 400 ms, with the state published as reopening and the boundary run before the reopened device's first sample, the converter reset; a loss reported as the first of four queued reads of old audio is taken drops that read and the three behind it, one reported on an empty poll reopens too, one counted between polls with old reads queued behind it drops them all, and one a new handle already counts at its first poll reopens it; each failed reopen attempt's wait is measured from the attempt before it; a read the host holds past the stall time is a gap too; the backend starts once on the creating thread, and the reader thread enters its audio state before its first open and leaves it after its last close; a device that opens and fails its first read is reopened after the backoff, not at once each time; what a reopened device delivers at a resampled rate is what a fresh reader writes for it (the partial block, converter and resampler start over); a stop that lands during a poll drops that poll and runs no boundary; the device reports no stream while it is down or reopening, nor from a stall, until a block of what came after reached the ring; a soft stop through the device stops and joins the reader before the ring goes; a stop in a stalled read is prompt; a stop during a reopen waits for the open and closes what opened; a full ring drops whole blocks; zeros convert to zeros; the mono fallback reads its one channel; a device that does not open, or a backend with no loss count, fails the create with a device failure reported. |
| `DECODE_IF_AUDIO_LOSS` (needs `IQ_WAV_FIXTURES`, label `iq-decode`, GNU-style linkers, a PulseAudio or PortAudio build) | dsd-neo's own start (`tests/io/test_if_audio_decode.cpp`: the options, the bootstrap, the engine run) with `-ft -i ifaudio:...` over a double that plays the fixture tool's IF WAVs at real time: `dmr_voice_synth` to 60 % of its length, then a reported loss; the reopened device plays 200 ms of silence, holds until 1.5 s after its open, then plays `p25p1_c4fm_vc`. A telemetry hook (each state publish, on the decoder thread) notes when the DMR call (TG 100, source 1001) ends: the call active as the loss came (the same epoch), at or after the loss and before the P25 recording's first sample, by about 1.7 s, with exactly one stream gap taken by the decoder. The double reads its WAVs as little-endian whatever the host. The script counts 28 to 32 DMR voice bursts (32 precede the cut; none may follow it) and 2 to 3 P25 group voice LCs (what `-ft` decodes from that fixture's replay). Without the boundary the call ends only once P25 audio arrives, and the case fails. About 9 s. |
| `RUNTIME_IF_AUDIO_LIVE` (`tests/if_audio_live_check.py`, label `live-audio`, POSIX, a PulseAudio build, opt-in) | A pipe source loaded into the running PulseAudio or PipeWire server (`pactl load-module module-pipe-source`, 48 kHz 16-bit stereo) fed `dmr_voice_synth`'s IF at real time: `-fs -i ifaudio::<source>` opens it with two channels and decodes at least 40 voice bursts (52 locally); the source unloaded under the running input is noticed, the decoder keeps running, and SIGINT exits 0. It loads a module into the user's sound server, so it runs only with `DSD_NEO_TEST_LIVE_AUDIO=1 ctest -L live-audio`, and skips (77) otherwise or with no server, as on CI. |
| `RUNTIME_INPUT_SPEC`, `RUNTIME_CLI_PARSE`, `CORE_OPTS_FIXED_STREAM` | The spec (`ifaudio`, `:FREQ`, `:FREQ:DEVICE` with colons kept, 511 bytes whole, 512 refused, the canonical text, FREQ refusals naming the field), the scheme in any case and alone (`IFAUDIO`), `./ifaudio` a file (`RUNTIME_BOOTSTRAP_INTERACTIVE`: the setup wizard asks again for a file path that names an input); the CLI's canonical form, the refusals of `-T`, `-Y`, `--trunk-scan`, `-U`, `--rtl-udp-control`, `--auto-ppm`, `--rtltcp-autotune` and `--iq-capture` in the IF words, `--if-*` beside `-i ifaudio`, refused without an IF before any output opens (an existing `-6` file keeps its bytes), a config's trunking or trunk scan refused beside it at startup; the predicates and the IF words; `--iq-info` refuses an `--if-*` option without `--iq-replay-if`. `ENGINE_TRUNK_SCAN`: silent channel skip's warning names the IF audio input. `ENGINE_RUN_SETUP`: `-i ifaudio` is a radio input from the start's spec reading (no "squelch is off" warning for `--squelch auto`), on its canonical spec. `APP_COMMAND_QUEUE`: a switch to Pulse, a file or a radio row (Airspy, RTL-SDR) stops the IF input first, a lost input with one boundary when the new input fails, the toast's way back first, which the RTL-SDR row reopens; a file name that reads as an input never stops it; the RTL-SDR row back from Pulse closes the Pulse input first and reopens it on failure, refuses trunking beside the IF input, and names it `IF audio DEVICE`; a mode, DSP bandwidth or config that needs another DSP rate is refused (a config before its recording is staged), a mode at the same rate applies; every RR import is refused. `APP_CONTROL_RR_VERDICT`: every import over an IF audio input, running or stopped, in the decoder's verdict and the frontends' snapshot check. `ENGINE_NO_CARRIER_RESET`: two devices or two FREQs are two sources, one input spelled two ways keeps its key. `RUNTIME_CONFIG_USER`: `source = "ifaudio"` loads, applies, saves and reloads; `file_path = "ifaudio..."` is refused, `./ifaudio` is a file; an `if_freq` with a `:`, or longer than its field, and an NFM width wider than the IF band are validation errors; an empty `if_device` and `if_freq` save and reload as set; a key past the 8191-byte line limit is not read, indented or not; an unstartable IF `[input]` (no spec, an unconvertible `if_hz`, a flagged lane or orientation no INI text gives) is not retained; a refused save (a device name, an `if_freq` that builds no spec or is unterminated, an `if_hz` the sound card cannot convert, such a lane or orientation) leaves the file byte for byte, and the renderer reads `if_freq` bounded; the default NFM monitor is held to the IF band at a planned rate of 20 kHz and up, not below; a flagged 0 Hz IF is refused and an unflagged one is the default; an API-built `[input]` naming an IF key without the source is refused whatever its value, a loader's refusal mark is not read with no `[input]`; a retained I/Q stream past the rate ceiling is not kept; an unterminated `digital_resample` renders bounded and is not saved; a refused `if_freq` is never quoted; an IF key in an `[input]` section that does not name `source = "ifaudio"` itself (none, another, a profile over an ifaudio root) is refused by the loader's mark, `--validate-config` and a save, a profile naming the source again loads, and one naming another source drops the root's IF keys; a retained IF `[input]` takes IF keys from an `ifaudio` patch only. `APP_COMMAND_QUEUE` (config): IF audio settings change only at a restart, so a live load that would change the running IF input is refused whole with nothing changed (another `if_channel`, `if_hz` or `if_spectrum`, `source = "file"` with no `file_path` and nothing else, a radio source, another device or FREQ, a bandwidth or TETRA re-plan), one that keeps it applies (squelch, and a width the running band carries), a stopped IF input is not started, a config selecting it over Pulse or an RTL-SDR is refused; a `digital_resample` change and a width the running band cannot carry (a reset to the default included) are refused before anything is staged, an IF key without its source is refused naming the key, a config with no `[input]` reads no stale IF flag, and an IF load refused under a P25 scan row leaves the row as it was; an unchanged load's squelch reaches the options and the demod each time; an impossible IF or FREQ, an unterminated field and a flagged lane or orientation no INI text gives are refused; during a replay a retained IF `[input]` is judged on next-start defaults and on no backend, and an IF patch, with the source or without, is refused; a source-less `rtl_bw_khz` staging would ignore does not block a squelch; a radio-off build refuses the source. `RUNTIME_CLI_PARSE`: a config-only IF audio input with a bad `if_freq`, an IF the sound card cannot convert, or a width certain to exceed its band stops the start, `-i` overrides it, an unsupported build refuses it; an IF key without its source stops the start, `-i` or not; `--print-config` refuses a bad `if_freq` or an unconvertible IF, without quoting it; `--iq-info` and `--iq-replay` with `--iq-replay-if` take none of a config's live IF settings; and the loader names the allowed IF words without quoting a rejected one; an overlong `if_device` refuses the config, naming the audio device. `IO_IF_AUDIO`: the published state belongs to its open, the input and its IF settings (`rtl_stream_if_audio_state_of()`). `UI_MENU_LABELS`, `UI_NCURSES_PRINTER_HELPERS`: the Source line reads mono after the mono fallback; the I/O row cuts a device name in cells. `UI_QT_SESSION_ARGS`: the start preflight refuses `-i ifaudio` extras and an `ifaudio` file path before USB access or the file's mode check; `./ifaudio` reaches argv as written. |

Hardware acceptance on a receiver (an IC-R8600's IF) stays open: a short 48 kHz stereo IF recording of a carrier at a
known positive offset, with the mode and filter noted, settles the orientation and which channel carries the IF.

#### Device-forced rates, live and replayed (issue #806)

An Airspy delivers its own rate. The half-band passes leave 78,125 or 93,750 Hz, and the live I/Q rate step takes that
to the DSP bandwidth rate. No capture at a raw Airspy rate is committed. `tests/io/forced_rate_input.c` makes one at
test time from a committed 48 or 72 kHz `cu8` fixture: an excerpt (2 s at most), upsampled to the device rate with
`dsd_iq_resampler` (625/96 and 125/24 up, never a ratio the step uses, since the step only decimates), with 50 ms of
seeded complex Gaussian noise at `noise_floor`'s level (16 LSB) before and after it, then quantized to `cu8` at 0.9 of
the source's scale (headroom for the interpolation's overshoot). The noise covers the chain's tail bound (the
upsampler's, the half-band cascade's and the step's, about 2 ms) many times over. It is noise, not silence: no receiver
delivers exact zeros, and an exact-zero lead-in made the DMR decoder's audio error count swing with the rate.

Any lead-in costs `dmr_voice_synth` its first superframe, since the call starts at the fixture's first sample: at the
native rate the same samples decode 16 voice bursts in their first 2 s, against 52 in the fixture's 4.4 s whole and more
audio errors at the start. So every threshold below compares with the same samples at the native rate (48 kHz, 72 kHz
for TETRA, no half-band pass, no step), less an allowance for frames at the excerpt's edges.

`dsd-neo_test_iq_forced_rate_fixture_tool` (`tests/io/iq_forced_rate_fixture_tool.c`) writes the recordings into the
build tree (`<build>/tests/iq_forced_rate_fixtures/<name>/`, one directory per test), with the sidecar a live Airspy
capture of that chain writes: the device's rate as `nominal_rate_hz`, `capture_rate_device_forced`, `dsp_rate_hz` and
the step's `iq_step_l`/`iq_step_m`. It reads each sidecar back through the replay reader, which checks the chain. The
`IQ_FORCED_RATE_FIXTURES` test, a CTest fixture setup in the `iq-decode` label, runs it once.

| Case | What it pins |
| --- | --- |
| `DECODE_IQ_P25P1_CQPSK_CC_AIRSPY_312K` | `p25p1_cqpsk_cc` at 312,500 Hz under `-f1 -mq`: the replay keeps the chain (`base_decim=4`, `I/Q step L/M=384/625`, no resampling) and decodes at least 39 network status lines and 16 grants (41 and 18 at the native rate). |
| `DECODE_IQ_P25P1_CQPSK_SIMULCAST_AIRSPY_375K` | `p25p1_cqpsk_cc_simulcast` at 375,000 Hz (`L/M=64/125`): at least 39 network status lines and 16 implicit grant updates (41 and 18). |
| `DECODE_IQ_P25P2_CC_AIRSPY_375K` | `p25p2_cc` at 375,000 Hz under `-f2`: at least 8 SACCH (10). The capture is remodulated audio with no RS-checkable payload, so this is DUID-FEC-level evidence only, and weak. |
| `DECODE_IQ_DMR_VOICE_AIRSPY_312K` | `dmr_voice_synth`'s first 2 s at 312,500 Hz under `-fs`: at least 10 voice bursts (16, less one superframe) and the voice header. FSK modes ran right at these rates before the step too; this is the control. |
| `DECODE_IQ_TETRA_CALL_AIRSPY_375K` | `tetra_call_real_air_72k`'s first 2 s at 375,000 Hz under `-fT -Z` at a 72 kHz DSP bandwidth (`L/M=96/125`): at least 66 identities and 23 TCH/FS bursts whose CRC passed (70 and 25), with no rate warning. |
| `DECODE_IQ_TETRA_CALL_SOAPY_156K` | The same excerpt at 156,250 Hz, where a HackRF at 10 MS/s through SoapySDR is after six half-band passes, its sidecar naming `source_backend` `soapy`: the replay runs one more pass (`base_decim=2`) to 78,125 Hz and the `576/625` step, a ratio no other case runs; the same thresholds (it decodes 70 and 24). Its cell identity comes from the native-rate recording (`REFERENCE_FIXTURE` in `iq_decode_check.cmake`: that run's first identity is the value, and every identity this run decodes must be it), so no identifier is typed into the case. Partial-chain coverage only: it does not run a live 10 MS/s ingest or the Fs/4 tuning before the passes. |
| `DECODE_IQ_P25P1_CQPSK_VC_AIRSPY_375K_DETERMINISM` | `p25p1_cqpsk_vc` at 375,000 Hz: fast, realtime, short-read and jitter legs of the replay determinism harness decode line for line the same (below). `_STALLED_SINK` (where the harness can wrap the audio device) adds a sink that stalls. |

A SoapySDR device that picks its own rate is tested without hardware through a stand-in driver
(`rtl_device_test_soapy_gain_device()`), which reports the rate and bandwidth lists a real driver does, a hardware
key, a configured profile and bandwidth, and a read-back that differs from the rate written.
`IO_RTL_DEVICE_SOAPY_RATE` models SoapyHackRF, SoapySDRPlay3, SoapyPlutoSDR, SoapyLMS7 and SoapyAirspyHF from their
sources (rates, opened filters, the explicit-bandwidth warning, a stream open's capture and input ring through
`rtl_stream_test_open_radio_capture()`, the filter on retunes). `IO_SOAPY_STREAM_LOSS`'s
`retune_mute_covers_hackrf_backlog` feeds the reader a HackRF's whole stale backlog after a retune: the driver's queue
at the depth dsd-neo gives it (the `buffers` stream argument, read from the device) and libhackrf's four transfers in
flight, at 10 MS/s and at 2 MS/s, and checks that the mute the stream arms on that device lets none of it into the input
ring and the samples after it through. These are the drivers' source bounds, not measured latency.

`ENGINE_AIRSPY_FORCED_RATE_*` (`tests/engine/test_engine_airspy_forced_rate.cpp`, Airspy builds with GNU or Clang
outside macOS) run the same samples live. They link the private test-hook archives in a linker group
(`--start-group`), which Apple's linker and MSVC do not take, so macOS and Windows have no live forced-rate test. The real engine runs `-i airspy:F:BW` in-process, its stream workers and the
native adapter on the SDK double (`tests/io/airspy_sdk_double.h`) at the forced rate, with the stream and DSP test hooks
from the private test-hook archives. The test feeds the SDK's receive callback in transfers of the size a replay of the
capture reads (`dsd_iq_replay_chunk_bytes_for()`), paced by acknowledgement, never by time. A transfer goes in once the
demod came back for input with the one before it released, and the decoder found the output ring empty after reading
everything that block published (`rtl_stream_test_get_live_sequence()`). These are the three boundaries the replay's
decoder pacing holds, so each transfer is one demod block and the decoder takes its output before the next block
starts, as in a replay.

Each case asserts, live: the CRC- or FEC-checked counts above (TSBKs whose CRC passed, at least 50 of 52, and the WACN
in the state for the P25 Phase 1 control channels: a TSBK counts when its " TSBK" header is followed by its indented
message line, which the decoder prints only when the CRC passed; the engine clears `p25_p1_fec_ok` at no carrier, before
the run ends; 6 of the voice capture's 8 grants), no producer drop, and the chain the demod runs
(`rtl_stream_test_get_running_chain()`: the passes, the step to the DSP rate, and the device's rate for the
capture-domain consumers: the wideband spectrum, the signal search, the capture writer). The live capture
(`--iq-capture`, `cf32`) must record that chain. The engine then replays the capture, and the replay must run the same
chain (field by field, the step's plan key included: on, L, M, the exact half-band output, target and edges), read the
capture in the live transfers' partition, hand the demod the same samples after the step bit for bit
(`dsd_demod_test_set_post_step_tap()`), meet the same thresholds, and print the same stable decoded fields in the same
order: every decoder record (a line stamped `HH:MM:SS` and the indented lines that go on with it) and the TETRA and P25
Phase 2 lines that carry no stamp. Left out of the comparison: each line's stamp (the wall clock live, the capture's
time in the replay); lines a throttle on the decode clock gates, which the live feed, faster than real time, prints
fewer of (the DMR CACH short LC from a single fragment, ` SLOT n SLC ... (single)`, at most once a second a slot); and
every line that is not decoded content (startup notices, and the live device's and the replay's own messages). The cases
cover `p25p1_cqpsk_cc`, `p25p1_cqpsk_vc`, the simulcast control channel, `p25p2_cc`, `dmr_voice_synth` and
`tetra_call_real_air_72k` at 312,500 or 375,000 Hz, and `p25p1_cqpsk_cc` at 2,500,000 Hz (five half-band passes).
`_RETUNE_375K` retunes the running stream half way: the step starts over with the half-band cascade
(`dsd_live_iq_step_test_clears()` has moved when the retune returns), keeps its plan, the stream decodes on (at least 30
network status lines, where the first half holds 16), and the capture-domain consumers keep the device's rate.

Before issue #806 a replay ran these recordings' chains unstepped at 78,125 or 93,750 Hz: the two P25 Phase 1 control
channels decoded no network status and no grant, P25 Phase 2 one SACCH, the DMR control the same 16 voice bursts, and
TETRA ran only through a resampled replay (288 kHz), not the recorded chain.

#### Symbols a library exports (issue #806)

The terminal menu once had callbacks named like libairspy calls (`airspy_set_lna_gain()` and six more). In the CLI,
which links the terminal UI and the Airspy adapter into one executable, the adapter's gain calls then reached the
menu callbacks instead of the library, and opening an Airspy crashed. Two tests keep a name like that out:

- `UI_AIRSPY_SYMBOL_CLASH` compiles one file that includes libairspy's `airspy.h` (the one the build uses) and the
  terminal's `menu_actions.h`. A callback with an SDK name is a conflicting declaration there, so the build fails. It
  runs wherever the terminal UI and libairspy build, Windows included.
- `UI_AIRSPY_MENU_SHADOW` links the terminal UI and the adapter against the Airspy SDK double built as a shared library
  (`dsd-neo_test_airspy_sdk_double_shared`), as dsd-neo links libairspy, opens an Airspy and checks that the double
  saw the gain calls. A menu symbol with an SDK name would win the lookup, as it did in the CLI. It relies on ELF and
  Mach-O symbol lookup order, so it does not run on Windows, where an import library cannot reproduce the clash.

The static SDK double the other Airspy tests link cannot show this: it defines the same names, so linking it with the
terminal UI is only a duplicate-definition error.

#### stdout audio (issue #659)

`DECODE_IQ_STDOUT_*` (`tests/audio_stdout_check.cmake`, radio builds on POSIX) run the `-o -` output end to end.
`_CLOSED_PIPE` pipes D-STAR into `true`, a reader that is gone before the first block, so the case never depends on how
much the pipe buffers: dsd-neo must exit 0 (not 141, SIGPIPE), log exactly one stdout failure, and write a `-w` WAV
byte-identical to a full run's, which replay determinism makes exact. `_FM_MONITOR` and `_AM_MONITOR` require the
analog monitor's audio on stdout under `-fA` and `-fM`, and `_SOURCE_MONITOR` that `-8` during digital decoding warns
once and leaves stdout byte-identical to the run without it.

#### Replay determinism (issue #572)

Under `--iq-replay` the decoder paces the front end a capture chunk at a time (a chunk is at most one live transfer,
`dsd_iq_replay_chunk_bytes()`: 5.33 ms of a 48 kHz capture), every event and loop rewind lands on an
idle pipeline, the front end's filters carry their state across blocks, and the decode clock runs on the capture's time
(`docs/iq-capture-replay.md` says what that means for a user, and the IO, DSP and Runtime sections of `docs/code_map.md`
how it works). For one build, configuration and machine, a replay without `-T` or `-Y` therefore prints the same decoder
output on every run, fast or realtime, idle or loaded, capture-time timestamps included. The cases under the CTest label
`iq-determinism` (also in `iq-decode`, radio builds only) hold it to that:

```sh
ctest --preset dev-debug -L iq-determinism --output-on-failure
```

The host is `dsd-neo_test_replay_jitter` (`tests/engine/replay_jitter.c`). It runs the real engine on the arguments
`dsd-neo` would get and perturbs only the decoder's side of the replay, through the stream read hook: with
`--replay-jitter-seed N` it sleeps a seeded U(0, `--replay-jitter-max-ms`) ms (120 by default) after about one read in
`--replay-jitter-every` (64), within `--replay-jitter-budget-ms` (1.5 s, which cannot be raised); with
`--replay-short-reads N` it caps each read at a seeded 1 to count samples. Its `REPLAY JITTER:` line counts only what
perturbed the decoding: `sleeps` are sleeps with a positive delay after a read that returned tagged samples (a sleep
after the end of the stream or after a failed read perturbs nothing), `last_sleep_media_ms` is the capture time the
read before the last of them ended at, and `shortened_reads` are reads the cap made return fewer samples than the same
read asked in full would have, from the read's own batch tag (a cap above what the batch still held cuts nothing). Where GNU ld can replace the audio device
layer (`--wrap=dsd_audio_*`, the seam `CORE_AUDIO_GAIN` uses; not on Apple or Windows), `--replay-sink free|stalled`
gives the engine a test sink with the real backends' asynchronous contract (a 1 s ring, writes that never wait, a
pump thread) whose device takes every chunk or stalls after the first. The host fails a leg whose stalled sink never
backed up and dropped audio, whose decoder drained a stalled sink, or whose engine opened a synchronous one. At the end
it prints `REPLAY STREAM: fsk_samples=… cqpsk_symbols=… monitor_samples=… generation_changes=… media_ms=…`, counted
from the batch tags the decoder read, each output kind in its own unit, and a `REPLAY SINK:` line per stream with an
FNV-1a of every sample the decoder handed it. A sample read without a tag, or with an unknown kind, fails the host.
When the engine returns it prints `REPLAY WALL: wall_ms=…`, the real time the engine run took, timed around
`dsd_engine_run_with_lifecycle()` on the real-time monotonic clock (`dsd_realtime_mono_ns()`).

The runner is `tests/iq_determinism_check.cmake`, registered through
`dsd_neo_add_iq_determinism_test(name fixture mode runs expected min_fsk min_cqpsk min_total [NOT_EXPECTED regex])`.
RUNS is a `;` list of at least two legs, each joining parts with `+`: `fast` or `realtime`,
`jitter:SEED:MAX_MS[:EVERY[:AFTER_MS]]` (EVERY passes `--replay-jitter-every`), `short:SEED`, and `sink:free` or
`sink:stalled` (which plays to `-o pulse` in place of `-o null`). Each leg is one
process, held to `iq_decode_check.cmake`'s exit-status and sanitizer checks, to EXPECTED and, when given, to
NOT_EXPECTED. A leg that prints `Retune ignored during IQ replay` fails as misconfigured: only `-T` and `-Y` print it,
and they are outside the guarantee. A leg must also show that its perturbation happened: the host's `REPLAY JITTER`
line has to report `sleeps` above 0 on a leg with a jitter part, `last_sleep_media_ms` at or past AFTER_MS on one that
names it, and `shortened_reads` above 0 on one with a short part, and a realtime leg has to take at least 90 % of its
`REPLAY STREAM` `media_ms` in wall time, so an inert option or a replay rate the host ignores fails the case instead
of comparing two identical fast runs. AFTER_MS keeps a jitter leg honest about where it perturbs: the budget is spent
in sleeps after reads, so a case whose decoder reads often (the monitor reads one sample at a time) spends it in its
first tens of milliseconds unless EVERY spreads the sleeps out. Each jitter leg names the capture time of its case's
transition (a retune group, a capture gap, a squelch edge) as AFTER_MS and an EVERY that reaches past it, and
`DECODE_IQ_NEG_DETERMINISM_JITTER_AFTER` holds the runner to the check: an AFTER_MS past the end of the capture must
fail the leg. The wall time is the host's
`REPLAY WALL` `wall_ms`, never a clock the runner reads: CMake's own timestamps read whole seconds before 3.23 (and
follow `SOURCE_DATE_EPOCH`), which would time the 16 ms `rf_clip` capture's realtime leg at 0 ms. A leg without exactly
one `REPLAY WALL` line carrying `wall_ms` fails, whatever its rate. `IQ_DETERMINISM_CHECK_WALL`
(`tests/cmake/IqDeterminismCheckWall.cmake`) holds the runner to that against a stand-in host: a missing line or one
without `wall_ms` fails, and so does 899 ms for 1000 ms of air time, while 900 ms passes. Every leg's stdout and stderr
are then compared with the first leg's, line for line, after a normalization kept as small as the measurement allows:

- ANSI colour sequences are removed.
- Four kinds of line are dropped: `NOTICE: Runtime:` (the decode loop's real-time duration), `REPLAY JITTER:` (what
  the host injected), `REPLAY WALL:` (the real time the host's run took) and the audio-sink diagnostics
  (`PulseAudio output stats:` and the other backends', and the host's `Replay sink output stats:`, the device side a
  stall changes on purpose). The input-level advisories (`WARNING: …` to raise or lower the RF gain or the source
  volume) are the decoder's own lines and are compared like the rest: their 10 s cooldown runs on decode time
  (`dsd_input_level_publish()`), so a replay prints each at the same capture time however fast it runs, even where one
  lands in the middle of a decoder line.
- Lines the reader, demod or controller threads print would be compared as a sorted set, since where they fall among
  the decoder's lines follows thread timing. The pattern list is empty, by measurement: traced per thread
  (`strace -f -e trace=write`) under every leg kind, everything these legs print comes from the decoder thread.
- CMake itself drops two differences before any of that: `execute_process` turns CRLF line ends into LF, so a CR just
  before a line break is never compared (one anywhere else in a line is), and a CMake list keeps no empty element at
  its front, so blank lines before a stream's first text line are not compared either.

Everything else is compared verbatim and in order: the decoder's lines with their `HH:MM:SS` capture-time stamps, the
`REPLAY STREAM` and `REPLAY SINK` lines and the end-of-run totals. A mismatch prints both legs' specs and the first
differing line with context. A new difference is a defect to fix, not a pattern to add to the list.

Every leg's `REPLAY STREAM` line must also count at least MIN_FSK discriminator samples and MIN_CQPSK CQPSK symbols.
The verbatim comparison already catches one leg reading less than the others; the floors catch every leg doing so,
and keep the case on the path it was written for. On `nxdn48_after_retune` under `-fa` every leg measures 605,114 and
5,342: the hunt spends about 0.89 s on the CQPSK path (6000 symbols a second, 8 samples each), so the legs cross output
kinds and generations, and the two counts cover all but 150 of the capture's 648,000 samples
(FSK = 648,000 - 150 - 8 x CQPSK). MIN_CQPSK is 5,000, just under one CQPSK dwell, a fixed 3 passes of 1,800 symbols
(`DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS`), 5,400: the hunt's request to leave the path lands at the next replay block, so
the count is about one dwell. With 64 KiB blocks (683 ms of this capture) the request landed up to a block late and the
count was 8,189; the hunt's visit and credit accounting may legitimately move it again. MIN_FSK is 535,000, the
measured count less one more full dwell (5,400 x 8 = 43,200 samples, leaving 561,914) and room to spare. MIN_TOTAL
floors the two together, FSK + 8 x CQPSK, which no split of the hunt's time between the paths moves: 647,850 measured,
so 647,000. The comment beside the
registration records the measurement; re-derive all three from it when the hunt or the fixture changes.

The fixture, `nxdn48_after_retune` (1.3 MB, `DERIVED_RETUNE` in `tools/build_iq_fixtures.py`), is a call after a scan
retune: the first 7.5 s of `noise_floor` on one channel, then the four events a real scan retune records, all at byte
720,000 (a `RETUNE` to 467.75625 MHz, a 154.7 ms `retune_mute` `MUTE`, a `RESET` and a 25 ms `MUTE`, the reasons and
lengths of the first retunes in a real 1.536 Msps NXDN scan capture divided by its decimation of 32), then all of
`nxdn48`, byte for byte. Its version 2 sidecar starts the capture at 2026-01-01T00:00:00Z.
`DECODE_IQ_NXDN48_AFTER_RETUNE` (`-fi`) is the control that the eventful path decodes the call,
`IQ_INFO_NXDN48_AFTER_RETUNE` reads the event timeline back, and `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO` decodes the call
under `-fa`, which needs the hunt to land on 20 sps after the `RESET` by itself. The lead-in was chosen by sweeping it,
three fast `-fa` replays per point: 1.5-9.5 s in 0.5 s steps, then 6.0-9.0 s in 0.1 s steps (the grid the comment above
`DERIVED_RETUNE` records), 48 sweep points over 41 distinct lead-ins, since the fine grid repeats seven of the coarse
ones. The three replays were byte-identical at every point, and `-fi` decoded the call at all of them:

| Lead-in (s) | `-fa` decodes `Src=901` | Hunt steps before the `RESET` (sps) | First hunt step after it | `Src=901` lines / audio errors |
| --- | --- | --- | --- | --- |
| 1.5 | yes | 1 (20) | none | 4 / 76 |
| 2.0, 2.5 | no | 1 (20) | 5 | 0 / 8, 0 / 30 |
| 3.0-4.0 | yes | 1 (20) | 5 | 1-2 / 19-72 |
| 4.5 | yes | 2 (20, 5) | 8 | 3 / 30 |
| 5.0, 5.5 | yes | 3 (20, 5, 8) | 10 | 3 / 45, 3 / 55 |
| 6.0-6.6 | yes | 4 (20, 5, 8, 10) | 10 | 4 / 76 (6 / 86 at 6.3 and 6.4) |
| **6.7-8.1** | **yes** | **5 (20, 5, 8, 10, 10)** | **20** | **4 / 76** |
| 8.2, 8.3 | yes | 6 | none | 4 / 76, 6 / 64 |
| 8.4-8.8, 9.0 | no | 6 | 5 | 0 / 0 |
| 8.9 | yes | 6 | none | 6 / 64 |
| 9.5 | no | 6 | 5 | 0 / 8 |

The lead-in had to put at least a whole hunt rotation (five steps) before the `RESET`, with its neighbours 0.5 s either
side decoding under `-fa` too. 7.5 s sits mid-plateau: every point from 6.7 to 8.1 s reaches the `RESET` after the same
five steps and decodes identically, 0.8 s above the four-step edge (which still decodes) and about 0.85 s below the
cliff at 8.35-8.4 s, where the hunt reaches 20 sps just before the `RESET` and its dwell runs out early in the call. A
change to the hunt's dwell or to the front end's latency can move those edges. When `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO`
fails after one, run the sweep again (`build_retune_fixture()` builds a fixture at any lead-in) before moving the
lead-in.

That sweep ran with 64 KiB replay blocks, 683 ms of this capture, so a hunt step's request landed up to 683 ms late. Run
again on the same grid once a replay block became one live transfer (5.33 ms, issue #626), with the same three fast
`-fa` replays and one `-fi` replay at each of the 41 lead-ins, `-fa` decodes `Src=901` at every one from 1.5 to 9.5 s
(2 to 6 lines, 22 to 107 audio errors), `-fi` decodes its six `Src=901` lines at every one, and each point's three
replays are byte-identical. Past 3.0 s the hunt takes the same steps at every lead-in (20, 5, 8, 10 and 10 sps, then
20 again), so neither edge of the plateau above exists at this block size. 7.5 s still decodes the call (6 `Src=901`
lines, 74 audio errors), and the case is kept there.

| Case | Legs |
| --- | --- |
| `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO_DETERMINISM` | `fast;fast;jitter:7:120:128:7700;jitter:11:120:128:7700;short:13` |
| `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO_DETERMINISM_REALTIME` | `fast;realtime` |
| `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO_DETERMINISM_REALTIME_JITTER` | `fast;realtime+jitter:17:120:128:7700` |
| `DECODE_IQ_NXDN48_AFTER_RETUNE_AUTO_DETERMINISM_STALLED_SINK` | `sink:free;sink:stalled`, only where `--wrap` links |
| `DECODE_IQ_P25P2_CC_DETERMINISM` (`p25p2_cc`, `-f2`) | `fast;short:19;jitter:23:120:16:1500` |
| `DECODE_IQ_YSF_GAP_ADVISORY_DETERMINISM` (`ysf_gap`, `-fy`) | `fast;realtime;jitter:29:120:64:16000` |
| `DECODE_IQ_RF_CLIP_EOF_DETERMINISM` (`rf_clip`, `-f1 -mq`) | `fast;realtime;short:16` |
| `DECODE_IQ_ANALOG_SQL_{AUTO,NOISE,LEVEL}_*_DETERMINISM` | `sink:free;sink:free+jitter:7:120:1500:550;sink:free+jitter:11:120:1500:550;sink:free+realtime`, only where `--wrap` links |
| `DECODE_IQ_NEG_DETERMINISM_JITTER_AFTER` (`nfm_burst_synth`, `-fA`) | `fast;jitter:7:120:64:99999`, which must fail on AFTER_MS |

The jitter legs' AFTER_MS is each case's transition: the end of the retune group (7,680 ms of capture time), the end of
the capture gap (16 s), most of `p25p2_cc`'s 2 s, and the end of the squelch bursts' carrier (550 ms). The analog legs
read one sample at a time, so they sleep after about one read in 1,500; at one in 64 they spent the budget in the first
30 ms.

`DECODE_IQ_P25P2_CC_DETERMINISM` holds the CQPSK path decoding real frames to the same rule: under `-f2` the whole
2 s capture runs the CQPSK chain (`fsk_samples=0 cqpsk_symbols=11992`, 95,936 of its 96,000 samples), and every leg
must decode its `P25p2 SACCH` lines alike; MIN_CQPSK 11,900 and MIN_TOTAL 95,000 sit just under the measurement.

`DECODE_IQ_YSF_GAP_ADVISORY_DETERMINISM` holds the input-level advisories to it. `ysf_gap` (`DERIVED_GAP` in
`tools/build_iq_fixtures.py`) is a version 2 sidecar alone: its `data_file` names `ysf.iq` (replay resolves it beside
the sidecar), and it adds one 12 s `MUTE` (a `driver_overflow` gap) 4 s in, so the capture spans 18 s. `ysf` sits near
full scale, RF HOT in every block a replay hands the demod (its peak reaches -1 dBFS in all 1,125 of its 512-byte
blocks; a replay's level carries no digital AGC flag, so it warns from its samples whatever gain the capture ran,
issue #963): every leg warns as the replay starts and again 16 s in, right after the gap, the cooldown having run out at
10 s, and decodes the repeater's frames between the two (EXPECTED `RF Level HOT.*Repeater CC.*RF Level HOT`). Each leg
measured `fsk_samples=287933 cqpsk_symbols=0 media_ms=18000`; MIN_FSK and MIN_TOTAL 287,000 sit just under it. With the
cooldown on real time, before the fix, the fast and jitter legs finished before it ran out and printed only the first
warning, and the realtime leg printed both, so the case failed at the second warning's line. The case first ran on
`nxdn48`, which read HOT throughout only in 64 KiB blocks: in a live transfer's time it reaches -1 dBFS in 6 of its
1,125 blocks, and the decoder's poll every 64 symbols reads the newest block alone, so it saw none (issue #626).

`DECODE_IQ_RF_CLIP_EOF_DETERMINISM` holds the end of the stream to it. `rf_clip` (`DERIVED_CLIP` in
`tools/build_iq_fixtures.py`, 1.5 KiB) is two replay chunks of a tone at a quarter of full scale (in range: no warning)
and one chunk of I/Q pairs on the cu8 rails, 768 pairs (16 ms). The decoder polls the input level every 64 symbols, and
its poll at symbol 64 of the 70 lands while it decodes the last chunk, after the read that took its last samples; the
read after that ends the stream. Every leg must print `RF Level CLIP 100.0%`. The replay used to end the stream on the
read that took the last samples whenever the reader had already reached the capture's end, which cleared the input level
under that poll. A stream now ends only on the read that finds the ring empty (`rtl_stream_read_replay()`), and putting
the old rule back makes every leg miss the warning. The short-read leg's seed (16) cuts the last chunk's 26 symbols into
reads of 7 and 19, and the poll comes after the second. The fixture used to be one 4,096-pair chunk on the rails (8
KiB), which a replay now hands over in 16 blocks: CLIP would print long before the end. With four reads a jitter leg
would hardly sleep. Each leg measured `fsk_samples=0 cqpsk_symbols=70 media_ms=16`; MIN_CQPSK 68 and MIN_TOTAL 544 sit
just under it.

On `main` before issue #572 the cases fail. The host needs the replay batch tag, which `main` lacks, so its own
`dsd-neo` ran the fast and realtime legs through the runner: `fast;fast` and `fast;realtime` both stop at the first
differing decoder line. Even with the timestamps stripped as well, three fast replays decoded 9, 9 and 13 voice frames
of the call and one `Src=901` line each, two distinct outputs in three runs, and a realtime one 50 frames and four
`Src=901` lines. Every leg on the fixed tree decodes the whole call as that realtime run did, four `Src=901` lines and
76 audio errors. Two mutations show the cases are live: leaving the decode clock on the system clock under replay
fails `_REALTIME` on a timestamp alone (`03:15:34` against `03:15:36`), and making replay audio output synchronous
fails `_STALLED_SINK`.

The fifteen cases under the label take 98 s in `dev-debug` run one after another (measured on a loaded machine): the two
`nxdn48_after_retune` realtime ones about 16 s each, since a realtime leg takes the capture's 13.7 s of air time,
`DECODE_IQ_YSF_GAP_ADVISORY_DETERMINISM` 20 s (its realtime leg takes 18 s), the five analog squelch ones 4 to 5 s each,
`DECODE_IQ_P25P2_CC_DETERMINISM` 2.5 s and `DECODE_IQ_RF_CLIP_EOF_DETERMINISM` 1.3 s. Under `ctest -j 16` they run
beside the suite's longest tests. Under `tsan-debug` they take up to 77 s each and under `asan-ubsan-debug` up to 35 s.

Repeatable is not the same as representative. Which frames a replay yields depends on where the decoder stands when each
transmission arrives, the `-fa` hunt's rotation above all but a pinned mode's symbol timing too, and a capture replayed
as recorded is one fixed draw of that: anything that moves the front end's output against the signal, an event's offset,
the filters' latency or a dwell, can win or lose a call or a frame, in either direction, with nothing decoding better or
worse. The sweep above shows it on one fixture. The uncommitted 94 s NXDN48 scan capture behind this issue
(`faNXDNScan`, 88 retunes at 1.536 Msps) shows it on a real one: the streaming filters, which hold back 1.5 ms of
look-ahead and drop it at each `RESET`, took its `-fa` replay from 144 voice frames and a caught `Src=102` call to 82
frames and no `Src=102`, as repeatably as before. Repeating a replay repeats its draw, so two builds paired over
identical repeats read a precision the capture does not have: six realtime replays of the uncommitted 35 s `fiNXDN`
capture (30 retunes) under `-fi` put the branch +4.09 +/- 0.04 errors per voice frame from the build before the
streaming filters.

A draw is a realization of the capture: a copy with every event shifted by k input samples. Over 32 of them,
k = 20i + (7i mod 20) for i = 0 to 31, spread over one 2400-baud symbol (640 samples at 1.536 Msps), the build before
the streaming filters and the branch compare as below (fast replays of `dev-release` builds, paired per realization, 95%
intervals):

- `fiNXDN`, `-fi`: SACCH CRC passes 89.3% against 87.8% (paired -1.6 +/- 3.4 points) and errors per AMBE frame 0.75
  against 0.86 (+0.12 +/- 0.16). Neither difference is resolved, and the build before the filters alone passes anywhere
  from 62% to 100% of SACCH across the realizations.
- `faNXDNScan`, `-fa`: `Src=102` caught at 25 of the 32 realizations against 17 (13 caught only before the change, 5
  only after it: McNemar p about 0.10, not settled), 123.0 voice frames against 114.7 (paired -8.3 +/- 9.1) and 4.19
  errors per voice frame against 4.14.
- `faNXDNScan`, `-fi`: `Src=102` caught at all 32 on both builds, 5.26 errors per voice frame against 4.90
  (paired -0.36 +/- 0.27, better) and SACCH 61.3% against 61.7%.

A capture of a local P25 Phase 1/2 system (593 s, 36 retunes between the control channel and Phase 2 voice channels),
replayed with `-f2 -mq -X` and its WACN, system and control channel, without `-T`, over 16 realizations, puts the branch
at -3.88 +/- 0.18 of 677 Phase 2 syncs, -2.44 +/- 0.75 of 1040 voice frames and +0.19 +/- 0.40 audio errors (equal)
against the build before the streaming filters. That loss is small and repeatable across the realizations, and all of it
comes from the channel filter's streaming change. A frame that straddles a dwell's closing `RESET` is no longer made
from the dropped tail and the new channel's first samples (10 error-type frames against 18), and about one
call-opening `MAC_ACTIVE` a run is missed at a dwell's start (paired -1.9 +/- 0.2). Against `main`, replayed realtime,
the branch is level or ahead on every count except audio errors, 25 against 24 (`docs/iq-capture-replay.md`, "Replay
Pacing And The Decode Clock").

A shift must not be a whole multiple of the front end's total decimation (the capture rate over its `demod_rate_hz`, 32
at 1.536 Msps). Replay anchors the chunk grid (one live transfer a chunk) and restarts every filter at each event, so a
shift of m whole decimations hands every dwell the same output samples, m outputs later: it changes nothing inside a
dwell, and copies shifted that way are not independent draws of the signal. The earlier sweeps of this kind shifted
mostly by multiples of 32 samples at 1.536 Msps, so their copies were not independent draws either. A capture made at
its demod rate, decimation 1, has no other kind of shift, so its realizations vary only where each dwell starts against
the decoder's own timeline.

So judge a hunt, timing or front-end change across captures and across realizations of each, with a pinned mode beside
`-fa`, never from one replay or from identical repeats of it. `tools/replay_ab.sh` replays each repeat as its own
realization (see [Decode-Quality A/B on Real Captures](#decode-quality-ab-on-real-captures)). A shifted copy by hand
needs only a new sidecar: point its `data_file` at the original data and add the same whole number of samples (2 bytes
each for cu8, 8 for cf32) to every event's `byte_offset`, keeping each within the bytes replay reads. Those are
`data_bytes`, or the data file's size when that is smaller or `data_bytes` is 0, rounded down to whole samples. The
number of samples must not be a multiple of the front end's total decimation; spread the copies across one symbol at the
capture's rate, as `replay_ab.sh` does (copy i of n shifted floor(i P / n) + i samples, P the samples in one 2400-baud
symbol, and one sample more where that lands on a multiple of the decimation).

#### Real calls on a -Y row (issue #834)

I/Q replay defers every retune, so a `-Y` scan replayed with `--iq-replay` never lands a step. `DECODE_IQ_Y_CALL_HOLD`
(`tests/y_call_hold_check.py`; radio builds with a GNU or Clang toolchain, not macOS, since the host links with
`--wrap`) therefore runs
`dsd-neo_test_y_call_hold_replay`, a host that notes row zero's landing itself at the first hunt, on the replay's clock.
Each call fixture, followed by as much of `noise_floor` as the leave bound needs (the bound plus 1 s after the call), is
the landed row of a two-row map with no visit cap, in four legs: typed (the row's own mode) at `-t 1` with skip-silent
off and on, typed at `-t 2`, and untyped under `-fa` (the default set) at `-t 1`; `--all-legs` runs every set at both
hangtimes with skip-silent off and on. It fails a frame-boundary step before the call's last sync, and a row still held
more than the hangtime plus 2 s after it (3.5 s for NXDN, which holds a `-Y` row 2 s past each frame whose own CRCs
proved its content), whether the row left late or the run ended first. A call with no PROVEN or
PARTIAL note in its decoder set is what the rule exists to leave: it is reported as `unchecked` and only has to leave
within the same bound from the landing (today the off-air `dpmr` capture, typed and under `-fa`, and `dstar` under
`-fa`, which the default set does not decode as D-STAR within the capture). The host prints a `YHOLD` line for every
sync (PROVEN and PARTIAL notes so far, the hangtime anchor) and every step attempt, which is the timeline to read when
a case fails. Steps `noCarrier()` takes between a call's frames are the hangtime working as set and are reported, not
failed.

#### A digital row on an analog session (issue #1195)

An I/Q replay refuses every retune, so a replayed `-Y` scan never enters a row. `ENGINE_ANALOG_SESSION_SCAN_RIG`
(`tests/analog_session_scan_rig_check.py`, label `scan-rig`; radio builds, not Windows, and numpy, else skipped) runs
the real `dsd-neo` at 48 kHz on the paced scene described below, with `ysf_synth` on the air the whole run and a
one-row map of mode `ysf`: `-fA` opened on the row's own carrier, `-fA` opened on a silent frequency, and `-fM` on the
carrier, side by side. Each has to tune to the row and then decode ten YSF frames whose FICH passed its CRC, with their
voice (about 5 s; a leg that does not stops after 60 s).

#### Simplex digital targets on a tunable input (issue #890)

I/Q replay is no tunable input, so a replayed `--trunk-scan` can never visit a `tetra-dmo-conventional` target.
`ENGINE_TRUNK_SCAN_SIMPLEX_RIG` (`tests/trunk_scan_simplex_rig_check.py`, label `scan-rig`; radio builds with the
control API, not Windows, and numpy, else skipped) runs the real `dsd-neo` against the paced rtl_tcp scene of
`tools/bench_scan_skip_silent.py` (its `Scene`, with channels of the script's own) at the 72 kHz DSP bandwidth: five
targets 2 MHz apart, `nfm-conventional` (`nfm_tone_synth`, 3 s), `nxdn48-conventional` (noise only), `ysf-conventional`
(`ysf_synth`, 4 s), `tetra-dmo-conventional` (`tetra_dmo_call_synth_72k`, 3.8 s) and a second `tetra-dmo-conventional`
target on trunked TETRA alone (`tetra_bsch_synth_72k`, on the air the whole run). A call plays once, from the first
retune onto its channel. Every target has a 2 s dwell and a 1 s hold and the visits are capped at 15 s. The run lasts
until every target has had two whole visits (about 40 s; it stops at 120 s, and the CTest TIMEOUT is 240 s). From the
scene's record of every retune and the control API's `metrics` lines (`--api`) it checks that every visit lands its
target's own profile (symbol rate, levels, `rf_mod`, channel profile and width, output rate; the NFM monitor's width and
output rate), that the NFM, YSF and DMO calls hold their targets for the call and release them within the hold, the
dwell and 3 s after it, that every other visit is an idle one (its dwell and 3 s), and that the trunked TETRA target
never holds though its BSCH is decoded. The targets' dwell and hold come from the target CSV over far longer session
defaults (`--trunk-scan-dwell-ms 8000`, `--trunk-scan-activity-hold-ms 6000`), so a target that ignored its row's would
hold or idle past its bound (a CSV without the hold column held each call about 11 s and failed). The case runs in real
time in the default set. A visit is measured in stream time, the samples the paced source delivered between two retunes,
but the decoder's dwell and hold run on its real clock and the source catches up after a blocked send, so a stalled
decoder can end a visit early or late by about the stall: what carries a slow or loaded runner is the slack, 3 s on
every bound and an idle visit's 5 s bound far under the 15 s visit cap a held trunked target would run to. A visit's
profile is read from the metrics lines between the retune commands as the source received them (not as its next block
went out, which a stalled decoder delays), leaving out 0.3 s after each and before the next, as the API's lines and the
commands come on two sockets read apart. With trunked speech reported as direct mode activity (a deliberate break of
`tetra_nb_speech_decoded()`) the trunked target held to the visit cap on both visits and the case failed. The script
resamples each channel's call to the 1.152 MHz capture rate before the run: done at the first landing, on the paced
source's thread, it stalled the stream for a second or more.

#### Signal search identifies TETRA on a tunable input (issue #748)

Signal search refuses an I/Q replay, so its TETRA identification is tested on the same paced rtl_tcp scene.
`ENGINE_SIGNAL_SEARCH_TETRA_RIG` (`tests/signal_search_tetra_rig_check.py`, label `scan-rig`; radio builds, not
Windows, and numpy, else skipped) runs `dsd-neo_test_signal_search_rig` (`tests/engine/signal_search_rig.cpp`), which
starts the search the way the app does: the decoder configured from a command line (`-i rtltcp:...:72`, the 72 kHz DSP
bandwidth the app starts a TETRA search at, no decode flag), the app-control frontend runtime and the native history
store opened around it, and the search submitted through the app-control command queue, so the real coordinator, the
app-control observer and the store all run. It reads its ranges from the environment and prints the store's status as
it changes, then the history, then the history read back after the store is closed and opened again, as JSON lines.

Each transmitter is a committed fixture read in its own format and rate (`load_fixture_iq()` in
`tools/build_iq_fixtures.py` reads cu8 and little-endian cs16 from the sidecar), resampled to the 1.152 MHz capture
rate, looped from the start of the scene and placed at its frequency against every tune; it stops 4 s after the search
first lands on it. Run a searches, in this order, an analog-only range (`nfm_tone_synth`), an Auto range (`dmr_voice`,
DMR) and TETRA ranges with `tetra_call_real_air_72k` at its own carrier (426.7 MHz), `tetra_cc_marginal_real_air_144k`
(cs16 at 144 kHz, 467.9125 MHz), a synthetic two-carrier cell (`tetra_bsch_synth_72k` on its advertised main carrier,
408.03125 MHz, and on a traffic carrier 100 kHz above), `tetra_dmo_call_synth_72k` and band-limited noise; run b
searches `tetra_call_awgn_72k` at 426.7 MHz and the noise again, then four DMO calls and two presence signal trains
built from `tools/build_iq_fixtures.py`'s DMO bursts (`tetra_dmo_traffic_slots()`, `tetra_dmo_pres_slots()`; the
committed fixture's bytes are unchanged). Each call is one multiframe of traffic looped (a burst in slot 1 of every
frame and DM-OCCUPIED every 340 ms, about 29 % of the time on air), its bursts held at a fixed phase against each tune
that holds it and moved an eighth of a frame (7.1 ms) on at the next, the four starting a quarter frame apart, so the
span measurements and the landings meet them at every phase; each must be found and confirmed as `TETRA DMO`,
`Direct`, by pass 64. The RF detector needs a burst across both of its 10 ms windows, so most phases are missed: in
two runs the measurement that found a call had its bursts 14.2 ms after the tune for 5 of 8 calls, 28.3 ms for 2 and
42.5 ms for 1, and never at the other five phases (the windows shift by a block or so from tune to tune); over five
runs the 20 calls landed on passes 1 to 15, at landing phases from 21.2 to 49.6 ms. A landing is the first status
after the tune has landed, not the tuning status the engine publishes when it queues the tune (0.13 to 0.19 s
earlier); counted so, 12 calls over three runs confirmed 0.16 to 0.83 s after landing, 10 of them in 0.16 or
0.17 s. A presence signal train (DPRES-SYNC from a
type 2 repeater in slots 1 and 3) heard on its visit confirms as `TETRA DMO`, `presence signal`, and stays on until
the search leaves it (8 s after landing at most, so a later pass does not visit it again); the same train
switched off at the search's landing tune (the visit tunes a quarter of the capture rate below its channel, which no
span measurement does) confirms nothing and ends unresolved. The checks: each transmitter is visited and has one
history row at its frequency; the TETRA rows show their protocol (`TETRA`, `TETRA DMO`), access code (`CC 1`, `CC 44`,
`CC 17`, none for DMO) and exact site line, location area included (`Main carrier 426.70000 MHz · MCC 228 · MNC 8889 ·
LA 1`; LA 1052 for the marginal control channel and LA 777 for the synthetic cell, whose traffic carrier's line names
408.03125 MHz too; `Direct`), and the live status shows them confirmed while their carrier is on; the noise visit
confirms nothing and ends unresolved, and every history row in a TETRA range has ended, live and read back, whether
or not it is a transmitter's (the noise's and the switched-off presence train's too); the reloaded history matches the live one in each row's frequency, protocol, access code, site
line and confirmed, ended and unresolved flags; the source only ever runs at 1.152 MHz; and a
confirmed TETRA visit leaves 2.1 s after its carrier stops (1.8 to 3.6 s; the runs measured 2.0 to 2.15 s, and the
analog and DMR visits 0.5 to 0.8 s). The departure is the retune that leaves the search's first visit to the
transmitter, so a visit that leaves too early fails rather than a later range's retune standing in for it. A trunked
downlink refreshes the visit every slot, so its departure is timed from the stop. A direct mode visit refreshes only on checked call content (speech, DM-SETUP, DM-OCCUPIED; never DM-TX
CEASED), so a DMO departure is timed from the end of the last such burst the scene sent before the stop, from the
fixture's own layout: the call fixture's loop has no call content for 0.64 s around its set-up, and a run whose stop
fell 0.36 s into that gap once left 1.77 s after the stop (2.13 s after the last refresh). The presence signal's visit
leaves in the same window after its first confirmation, and must leave before its train's 8 s are up: a presence
signal never refreshes the visit's activity (a run measured 2.11 s; one that refreshed it, or that left only once the
train stopped, would stay past the 8 s). Each run lasts until every transmitter has been visited, stopped and left; the
rig stops when the script creates the stop file (`stop`) in its working directory, not on a signal, so it still prints the
history.
The DMO call is bursty and passes the RF detector only at some burst phases, so it is often found on a later pass. With
the TETRA quiet time set to 500 ms the awgn visit left 0.47 s after its carrier stopped and the case failed.
About 2 to 3 minutes in real time (a run stops at 180 s); the CTest TIMEOUT is 420 s.

The measured times and costs in [Signal search verification](signal-search.md#verification-and-measured-limits) were
taken with a local harness around the same rig executable; the harness is not part of the repository.

#### Signal search shows a RAS Capacity Max site as sent

`ENGINE_SIGNAL_SEARCH_DMR_CAPMAX_RIG` (`tests/signal_search_dmr_capmax_rig_check.py`, label `scan-rig`; radio builds,
not Windows, and numpy, else skipped) runs the same rig at the 48 kHz DSP bandwidth an app search with no TETRA range
starts at, with no `-F`, on one Auto range. Its one transmitter is a DMR base station the test generator makes at run
time (`--slc 3:0x2307 --ras`): a payload channel of a made-up Large model network 3, site 7, colour code 5, with a clear
call on slot 1 whose voice LC headers and terminator carry the RAS signature, a P_SYS_PARMS short LC on every CACH and
no C_ALOHA. The script reads the generator's symbols back from its raised-cosine audio, shapes them through the
standard's root raised cosine at +/-1944 Hz as one circular 2.4 s loop with its phase closed, so the loop plays with
no seam, and stops the carrier 6 s after the search lands on it. The decoder must announce the RAS it detected (so
the run is strict), a live status of the visit must show it confirmed as DMR with the site `TIII Large · Capacity Max
· Net 3 · Site 7 · SYS 2307`, and every status showing the hit ended, its one history row (confirmed and ended) and the
row read back after the store is closed and opened again must show the same site under the same hit ID. A site may
read with the standard numbering (`Net 4 · Site 8`) before the second signature; the visit's last site may not.
Without the recognition at the P_SYS_PARMS short LC the history row reads `TIII Large · Net 4 · Site 8 · SYS 2307`
and the case fails. About 11 s in real time; the CTest TIMEOUT is 180 s.
`ENGINE_SIGNAL_SEARCH_RIG_LIMIT_*` check that the rig refuses a negative, overflowing, zero or over-a-day limit.

#### Received tone (CTCSS) on the analog monitor

`DECODE_IQ_ANALOG_CTCSS_1000`, `_670`, `_DROP` and `_NOTONE` (issue #522) replay synthetic NFM under `-fA -o null`, so
they also show detection needs neither audio output nor a tone policy; `_1506` (issue #643) replays 150.6 Hz, a
transmitter 0.4 % high on 150.0 Hz, which must read `CTCSS 150.0 Hz` and never `none` or 151.4 Hz. The fixtures
(`nfm_ctcss_synth_1000`, `nfm_ctcss_synth_670`, `nfm_ctcss_synth_1506`, `nfm_ctcss_synth_drop`, `nfm_notone_synth`) are
built offline by `python3 tools/build_iq_fixtures.py --derived-only`: voice-band audio (noise limited to 300-3000 Hz,
gated into syllables) plus a 600 Hz-deviation sine at the named tone, through the existing `remodulate()`, with
receiver noise added at baseband. Each asserts the `Received tone:` log line and, as its negative half, that no other
tone was ever
reported; CMake regexes have no negative lookahead, so "any other tone" is spelled out as every value that is not the
expected one. The drop fixture stops its tone at 1.2 s under a live carrier and must log `CTCSS 100.0 Hz` then `none`.
Each case's expected line appears only once the replay has run long enough to reach its verdict, so a replay that
ends early fails rather than passing. Replays that opened on quiet monitor audio used to do exactly that: under `-fA`
the sync hunt's modulation vote could pick QPSK and send the RTL front end a CQPSK symbol profile, after which the
stream carried symbols instead of monitor audio, the unsynced analog path (and the tap) never ran, and the replay
drained with nothing decoded. The analog family now stands the vote down, and the hunt sends the RTL front end no
symbol profile at all in analog-only mode, as the app-control modulation path does not; `FRAME_SYNC_INTERNAL_HELPERS`
pins both, with a digital session as the control.

The detector listens behind the NFM channel filter, so `DECODE_IQ_ANALOG_CTCSS_1000_NFM_8K` and `_NFM_25K`
(issue #525) replay `nfm_ctcss_synth_1000` through the narrowest and the widest channel (`--nfm-bandwidth-hz 8000`
and `25000`) and hold it to `DECODE_IQ_ANALOG_CTCSS_1000`'s assertions: a width must not cost the tone.

The detector's own bounds are pinned in sample time by `DSP_ANALOG_CTCSS`, through the pure receive core
(`src/dsp/analog_rx_internal.h`) and seeded generators in `tests/dsp/analog_tone_synth.h`. Every figure it asserts
holds for its fixed seeds, and each row prints its measured share and p50/p95/worst for the PR evidence.

Every timing row also checks the CTCSS timing contract in `<dsd-neo/dsp/analog_rx.h>`: the lock rows (all tones at both
levels, the off-nominal rows, the tone under speech) keep their p95 within `DSD_ANALOG_CTCSS_LOCK_P95_MS` (400 ms) and
every start within `DSD_ANALOG_CTCSS_LOCK_CEILING_MS` (700 ms); the loss rows (both levels, and the reverse bursts
caught at +10 and 0 dB, which end a lock as a stop does) keep their p95 within `DSD_ANALOG_CTCSS_LOSS_P95_MS` (350 ms)
and every stop within `DSD_ANALOG_CTCSS_LOSS_CEILING_MS` (800 ms). Static asserts keep the fixed pins below (the 400 and
500 ms lock bounds, the 350, 150 and 450 ms loss bounds) inside the ceilings, so the checks that assert only a pin sit
inside the contract too. The loss ceiling sits above the slowest of the 800,000 stops in the ceiling-tail sweeps below
(738 ms). The lock ceiling may not exceed 700 ms, because the tone policy's 800 ms acquisition window (issue #527) has
to leave two hops beyond it; it sits above the slowest of the 2,000,000 starts at 0 dB in those sweeps (651 ms). In
noise a start can take longer than any fixed bound: the 250 ms window alone passed 700 ms on about one start in 125,000
at 0 dB, and the late acquisition windows (`ctcss_step_late()` in `src/dsp/analog_ctcss.c`) are what keep those inside
the ceiling. The p95 targets, the ceilings and those rates are what the
user guide states; the per-row pins are tighter and record what these seeds measure:

- Lock: the 50 tones of the table these rows were pinned on, iterated by their own indices (`analog_tone_synth.h`) so
  the seeds and pins reproduce, at four input rates, at +10 and 0 dB in-band tone-to-noise, lock within 400 ms of an
  onset placed anywhere inside a hop. 150.0 Hz, which joined the table later (issue #518 follow-up), has rows of its
  own: at every rate at +10, +3 and 0 dB it locks within the lock contract on 20 seeds each, and with 151.4 Hz, each on
  its value and 0.2 or 0.35 Hz either side, it never reads as the other on its seeds. The pair has rows of its own for
  the third agreeing hop a candidate needs while its estimate leans more than 0.3 Hz toward the other tone (issue #623):
  on a clean carrier each tone set 0.4 Hz toward the other locks exactly one hop after the same tone set 0.4 Hz away,
  and 146.2 Hz on the same hop either way; starting in noise anywhere in a hop, on seeds of their own, 200 starts per
  row, on the value and 0.2 Hz toward the other at 0 dB and 0.35 Hz toward it at +10 dB, each locks only its own tone
  (p95 347, 389 and 330 ms); 93 starts that named the other tone before the rule, rebuilt from the seeds of the sweep
  the rule was tuned on (the 73 of its 80 such starts in the contract's conditions that the rule stops, and 20 of the
  281 it stops set 0.35 Hz toward the other at 0 and +3 dB), now lock only their own (the slowest at 474 ms); the 22
  slowest starts of the long-run sweep below, the late windows' locks among them, lock within the 700 ms ceiling (the
  slowest at 664 ms); and a locked tone moved to the other tone of the pair, or between 151.4 and 146.2 Hz, at +10 and 0
  dB, is dropped within 450 ms of the move (337 ms at the slowest) while the new one reads within 700 ms (560 ms), never
  a third tone. Tones off their table value by transmitter encoder error lock on that value: 0.2 and 0.35 Hz
  off within 400 ms at +10 dB, and the exact tone at 0 dB on a second seed set within 400 ms too; 0.2 Hz off at 0 dB,
  99% of the starts lock within 400 ms and the slowest at 468 ms (the row asserts at least 95% and 500 ms). The lock
  gate is 0.5 Hz, so encoder error trades against lock time. The 32 slowest of the 2,000,000 long-run starts at 0 dB
  as the 250 ms window alone locked them (8 exact tones and 24 tones 0.2 Hz off, from 701 ms to 1,128 ms), rebuilt from
  the sweep's own seeds, each lock within the 700 ms ceiling (the slowest at 509 ms). Under transmitter-filtered speech 10 dB above the tone
  every tone, 150.0 Hz included, locks within 500 ms and holds that one lock to the end of the run; a tone held 15 s at 0 dB, at each rate,
  locks once and is never lost.
- Rejection: 67.0/69.3/71.9 Hz are each identified; off-table tones lock nothing over 3 s runs down to 0 dB in-band
  (152.6 Hz, 1.2 Hz above 151.4, and 68.2, 161.0 and 166.7 Hz between two table tones), nor do 100.85 and 100.9 Hz,
  just outside the snap
  gate of 100.0, at +10 and +20 dB; a locked tone that moves off the table is dropped within 450 ms (one window plus
  four failing hops) and nothing locks in its place; no DCS waveform locks a CTCSS tone, in the publication or in the
  CTCSS detector's own state, where the DCS lock that outranks it would hide one -- every rotation class of the
  Golay (23,12) code, forward and bit-reversed, which is every periodic DCS waveform in either polarity (what
  the DCS detector makes of each is under [Received code (DCS)](#received-code-dcs-on-the-analog-monitor)),
  plus the words that come nearest a table tone, which lock nothing at all at every rate, clean, at +10 dB
  and at 0 dB; and a minute each of unfiltered speech, transmitter-filtered speech and noise never locks and
  reaches the `none` verdict, which the speech runs hold for 87% of their carrier time (the rows assert 80%;
  each pause that closes the carrier starts the verdict again). Two more minutes of speech, one filtered and
  one not, in which a high voice holds a pitch near 225.7 or 229.1 Hz for most of a late acquisition window and then
  moves on, never lock: the late windows qualify that pitch, and only the check that the newest 250 ms still carry it
  keeps it from locking. The speech model is source-filter speech
  with a jittering, drifting, wobbling fundamental in 85-255 Hz. A steady voice-band tone alone on a clean carrier
  never locks and reads `none`, though decimation folds a residue of it onto the sub-audible band: every table tone is
  hit that way at 6, 8, 44.1, 48 and 78.125 kHz from either side of the first multiple of the decimated rate (the lower
  side only at 6 kHz, where the upper one is past half the input rate), and a spread of tones from the next three
  multiples wherever they lie below it (2300 Hz at 48 kHz lands on 100.0 Hz, 2333 Hz on 67.0 Hz). The other side of
  that check: a tone at +10 dB beside a voice-band tone 30 dB louder whose residue lands on the tone's own bin locks as
  itself within 400 ms, and when the tone stops the residue alone does not hold the lock (dropped within 350 ms).
- Loss and verdicts (the 50 pinned tones, as for lock; 150.0 Hz has rows of its own, below): every tone at every
  rate is dropped after it stops under a live carrier, at +10 dB 99% of the stops
  within 350 ms and all within 386 ms, at 0 dB 98% within 350 ms and all within 476 ms (the rows assert 98% and 400 ms,
  97% and 500 ms), and nothing locks again from what the detector still holds of the stopped tone; every tone at every rate is dropped within 150 ms of a reverse burst at +10 dB, a 180 degree one and
  a 120 and a 240 degree one alike, the flip landing anywhere inside a sub-block; at 0 dB, with a 180 degree flip held
  400 ms before the carrier drops, 91% of the bursts are caught within 150 ms and every caught one within the loss
  contract, and the 4 of 200 that are missed end with the carrier drop, within its 200 ms hangover (the row asserts 89%
  and at most 5 missed); a 120 or 240 degree burst inside the sub-block a tone locks on -- driven through the detector
  alone at +10 dB, every tone on its table value and 0.15 Hz either side, the step at every eighth sample of that
  sub-block -- ends the lock within 150 ms after every one of the 2,879 steps that still lock the tone on that hop, and
  after all but 15 of 2,851 when the tone has just moved there from another table tone it was locked on (2,887 and
  2,859 before 151.4 Hz's leaning candidates waited for a third hop, issue #623, and 2,882 and 2,852 before 150.0 Hz's
  bin joined the detector; 248 of those
  300 tones lock in place of the old tone's lock, the rest just after losing it); the rows assert at most 2 and 20, and
  measured against the lock hop's own estimate 115 and 143 were missed; a tone that stops under a carrier that keeps
  dropping out (up for 20 ms of every 40 to 180 ms,
  a voice-band tone and noise between stretches of digital silence, so the carrier never expires) is dropped at every
  rate, period and block size, 95% of the 100 stops within 427 ms and all within 457 ms, and nothing locks again (the
  row asserts the 800 ms loss ceiling only, since the p95 target is for a live carrier); a carrier with no tone reads
  `detecting` until 500 ms of it and `none` by the next hop, and a tone that starts after that verdict still locks
  within the lock bound; the verdict, the no-tone one included, is identical at the three input scales and for any
  block size; the front end runs from 2400 Hz up to its 320 kHz limit and reports itself unavailable outside it.
- 150.0 Hz loss: at every rate, on seeds of its own, it is dropped after it stops under a live carrier, 40 stops each
  at +10 and 0 dB (p95 312 and 289 ms, all within 318 ms), nothing locks again, and a 180 degree reverse burst at
  +10 dB ends the lock within 121 ms on all 40.

Fixed seeds say what the detector does on those seeds, not how often it misses in the long run. The long-run figures
below come from wider seed sweeps run offline over the same generators and the same core (x86-64 at -O0 and -O2 give
identical results), and they are the numbers the user guide quotes:

- Lock, 10,000 starts each (every tone of the 50-tone table at every rate, onset anywhere in a hop, measured before
  150.0 Hz joined the table; the 150.0/151.4 Hz pair's own sweeps are below): at +10 dB, p95 255 ms and none beyond
  400 ms (the slowest 331 ms); at 0 dB, p95 341 ms and 0.30% beyond 400 ms (447 ms); 0.2 Hz off at +10 dB, none
  (331 ms); 0.35 Hz off at +10 dB, 1 start (424 ms); 0.2 Hz off at 0 dB, p95 362 ms and 1.55% (553 ms).
- Loss, 4,000 stops each: 2.0% beyond 350 ms at +10 dB (the slowest 515 ms) and 1.25% at 0 dB (494 ms), and about 2%
  at +60 dB too: what is left after the stop is noise, and at the locked bin noise alone clears the 0.15 hold threshold
  on about one hop in eighty, whatever its level, which restarts the four-hop count. Making the hold stricter once a hop
  has failed cuts that tail to about 0.4%, but a held tone at -3 dB then drops 7 to 45 times as often, so the hold
  stays as it is. Reverse burst, 40,000 each: none beyond 150 ms at +10 dB (123 ms); at 0 dB 6.1% beyond 150 ms (the
  slowest 344 ms) and 1.1% missed, where the carrier drop that follows ends the lock. The 120 and 240 degree variants,
  40,000 each: at +10 dB 12 and 13 missed and 4 and 1 beyond 150 ms (the slowest 244 ms); at 0 dB 8.9% beyond 150 ms
  (the slowest 408 ms) and 8.0% missed.
- Loss under a carrier that keeps dropping out, 11,264 stops (openings of 1, 5, 20 and 60 ms between dropouts of 10 to
  199 ms, the stop anywhere inside a hop, at 0 and +10 dB, with and without a voice-band tone in the openings): none was
  held, p95 465 ms, 30% beyond 350 ms and the slowest 693 ms, inside the loss ceiling. A hop changes the verdict only
  when its newest 100 ms heard the carrier, so each opening makes the two hops that read it count, and a dropout the
  hangover allows leaves at most three hops in a row that do not; if every hop that closed inside a dropout kept the
  verdict instead, openings that missed every hop's end would keep the stopped tone for good.
- Ceiling tail, sweeps up to a hundred times larger: over 100,000 starts each, the exact tone at +10 dB and 0.2 and
  0.35 Hz off at +10 dB stayed within 400 ms but for 11 starts 0.35 Hz off (334, 334 and 452 ms at the slowest); over
  1,000,000 starts each at 0 dB, none of the exact tones or of those 0.2 Hz off passed the 700 ms lock ceiling (651 ms
  at the slowest for both, on the same seed, whose noise kept the harmonic test failing on nearly every window for 250 ms;
  the next slowest 583 and 596 ms), and 0.33% and 1.43% took longer than 400 ms. Before the late acquisition windows the 250 ms window
  alone passed the ceiling on 8 of those exact starts (the slowest at 1,128 ms) and 24 of those 0.2 Hz off (843 ms), and
  took longer than 400 ms on 0.93% and 3.06%. Over 400,000 stops each at 0 and +10 dB, none passed the 800 ms loss
  ceiling (738 ms at the slowest at both), though 24 and 31 took longer than 550 ms. The p95s did not move with sweep
  size (lock 342 and 360 ms at 0 dB, loss 299 and 312 ms).
- Lock under transmitter-filtered speech 10 dB above the tone, 50,000 starts at 48 kHz (voice from the carrier's start,
  the tone 200-250 ms later): p95 301 ms, 1.4% beyond 400 ms, 0.16% beyond the 700 ms lock ceiling and the slowest at
  1,314 ms. Twice a voice holding 254.1 Hz locked that tone for 150-250 ms, once before the real tone locked and once
  in its place (the detector hands a lock to a steadier tone). The contract covers tones in noise, so the speech row
  holds only its fixed seeds to it.
- Off-table tones, two hours of continuous carrier at 0 dB each, at 48 kHz and 8 kHz: 68.2 Hz locked a neighbour 20
  and 25 times, 161.0 Hz 5 and 5, 166.7 Hz 6 and 4, each for 200-260 ms; at +3, +6 and +10 dB, 68.2 and 161.0 Hz never
  locked in two hours. Before 150.0 Hz joined the table it never locked in two hours either; with it, 152.6 Hz (1.2 Hz
  above 151.4, whose gate is now 0.7 Hz) locked 151.4 Hz 2 and 3 times, each for 200 ms.
- 150.0 and 151.4 Hz (issue #518 follow-up), 1.4 Hz apart with a 0.7 Hz gate each, and since issue #623 a third agreeing
  hop for a candidate whose newest estimate leans more than 0.3 Hz toward the other tone, which was chosen on a sweep of
  seeds of its own and measured on another: 10,000 starts per row (every rate, the onset anywhere in a hop after 300 ms
  of noise, offsets toward and away from the other tone in rows of their own; figures for 150.0 and 151.4 Hz). On the
  table value at +10 dB, p95 256 and 262 ms and never the other tone; at +3 dB p95 306 and 309 ms, never the other; at 0
  dB p95 352 and 351 ms, 0.58% and 0.55% beyond 400 ms, never the other. 0.2 Hz toward the other at 0 dB, p95 390 and
  393 ms, 3.6% and 4.0% beyond 400 ms, the other tone on 0 and 3 starts; at +3 dB on 0 and 1; at +10 dB never. 0.35 Hz
  toward the other at +10 dB, p95 325 and 344 ms, never the other; at 0 dB, outside the contract, p95 476 and 484 ms,
  the other on 5 and 9. Starts set away from the other tone lock about as before (0.2 Hz away at 0 dB, p95 361 and 363
  ms; 360 and 363 before). 100,000 starts per row at 0 dB: on the value the other tone on 2 and 0 starts (p95 350 and
  352 ms), 0.2 Hz toward it on 12 and 9 (p95 391 and 394 ms), 0.2 Hz away on 1 and 0, and no start slower than 664 ms.
  Each named the other for at most 236 ms. The same seeds before the rule: on the value the other tone on 9 and 17 of
  the 100,000 starts at 0 dB, 0.2 Hz toward it on 78 and 154, and 0.35 Hz toward it on 79 and 128 of 10,000 at 0 dB and
  0 and 14 at +10 dB (each start watched for 1 s after its onset). In the sweep the rule was tuned on, on 282 of the 309
  starts whose first lock named the other tone the candidate leaned more than 0.3 Hz toward the true one, as noise that
  carries an estimate into the other tone's gate leaves it. With the tone from the reception's start (a squelched
  carrier) a start locks on a hop's end, and set 0.2 Hz toward the other at 0 dB the p95 is the eighth hop for both
  tones (400 and 402 ms; a hop is 50.2 ms at 44.1 kHz), as it was for 151.4 Hz before the rule (150.0 Hz's was the
  seventh, 352 ms); from the reception's start the other tone was named on 0 of 10,000 starts each 0.2 Hz toward it (1
  and 4 before) and 5 and 5 set 0.35 Hz toward it (59 and 78). Two hours of continuous carrier at 0 dB, at 48 and 8 kHz:
  on their values never the other tone; 0.2 Hz toward each other, never (3, 0, 0 and 2 times before the rule); 0.35 Hz
  toward each other, the other tone 1 and 2 times (150.35 Hz) and 5 and 1 times (151.05 Hz), each for up to 200 ms (50,
  37, 57 and 41 before). Under the tone policy with an allow list, a tone starting 300-350 ms after the carrier opened,
  set 0.2 Hz toward the other at 0 dB, locked after the 800 ms window had run out on 11 and 15 of 5,000 starts (0 and 5
  before the rule), turning the reception audible at its lock as before (first audible p95 703 ms from the carrier, 700
  ms before); with the tone from the reception's start, never. The ad-hoc driver links the same generators and core at
  -O2; every other tone's verdicts are bit-identical with and without the rule (200 starts each at 0 and +10 dB, on the
  value and 0.2 Hz either side).
- Holds, 200 runs of 20 s: at 0 and +3 dB a held tone never dropped. Under transmitter-filtered speech 10 dB above the
  tone, 300 runs of 20 s: 4 drops, all on 250.3 and 254.1 Hz, each reading `none` for 340-740 ms before the same tone
  locked again.
- Talk-off: over two hours of seeds the unfiltered speech model locked a tone three times (at 233.6, 241.8 and
  254.1 Hz, where a high voice with weak harmonics holds near a table tone), and the transmitter-filtered model once
  (at 254.1 Hz). The 250 ms window alone locked the 233.6 Hz and the filtered 254.1 Hz voice too; without the check
  that the newest 250 ms still carry the tone, the late windows would lock another five unfiltered and one filtered.
- Transmitter tone error (issue #643). `DSP_ANALOG_CTCSS_TONE_ERROR` pins, at every rate:
  - 150.6 Hz (a radio 0.4 % high on 150.0 Hz, as the reporter's were) read as 150.0 Hz at +20 and +30 dB and clean, from
    a carrier's start before any `none` and after 300 ms of noise, held 3 s and never read as 151.4 Hz, and 150.8 Hz as
    151.4 Hz; at +10 dB 150.6 Hz never reads 151.4 Hz;
  - every tone from 127.3 Hz up 0.4 % off its value (below 125 Hz that is within 0.5 Hz, on its value), and the pair
    0.6 Hz off, at +20 dB, within the off-value lock bounds (`DSD_ANALOG_CTCSS_OFF_VALUE_LOCK_P95_MS`, 500 ms, and
    `_CEILING_MS`, 650 ms) and never another tone (the long-run sweep below covers every tone from 100 Hz);
  - 150.70 Hz, the pair's midpoint, and 150.68 and 150.72 Hz, naming neither;
  - the estimate's precision against what it claims, with white and f^2 noise, at every span the detector uses: |z| > 3
    on at most 0.5 % of the stationary hops, and the non-stationary ones left at 0.5 Hz;
  - the review cases, each against what the detector did before: a tone the on-value rules acquire beside a voice line
    near another tone is confirmed when it was and kept, a tone that moves within its tolerance is kept and hands over
    to the on-value tone that follows, and a 150.6 Hz onset after noise never names 151.4 Hz;
  - an off-value lock keeps the DCS candidate published, and five receptions of the sweeps below, where a voice line's
    off-value lock coming and going delayed or lost the real tone and a hop the wider hold kept dropped a held tone,
    lock and hold exactly as the on-value rules alone do, as does a tone their late windows were already agreeing on
    when an off-value lock came first (250.72 Hz beside 242.32 Hz: confirmed on its value at 500 ms, not a hop later),
    and the loss of an off-value lock under a chattering carrier returns to the NONE they had already reached.

  `test_150_and_151_4_hold_only_their_own_side` in `DSP_ANALOG_CTCSS` was rewritten for nearest-tone naming: a locked
  tone moved nearer the other tone of the pair is still dropped within the moved-off bound, and the other tone is then
  named, being nearest and within 0.5 % of it, where nothing was before. `DSP_ANALOG_TONE_POLICY` pins the off-value
  deferral (pending to the window's end, rejected there, a passing one allowed at once, a fresh window after a pass, the
  DCS extension under it), and `ENGINE_TRUNK_SCAN` runs the real policy on two scan targets: an unlisted 254.1 Hz named
  off its value at 300 ms, then the listed 100.0 Hz at 700 ms, keeps the target and ends allowed, and the same 254.1 Hz
  on its value leaves at the next tick; likewise for a DCS list beside an off-value CTCSS lock.

  The long-run sweeps ran the old and the new detector on the same seeds through an offline driver (the same
  generators and core, at -O2), every run compared publication by publication, with each rule the change added
  counted as it fired. Of about 6,300,000 runs, every one in which no added rule fired published exactly what the
  old detector did; the rest are below.
  - Lock (1,000,000 starts per condition at 0 dB, on the value and 0.2 Hz off; 100,000 at +10 dB on the value and
    0.35 Hz off; 100,000 from a carrier's start; the pair's rows of 100,000 at 0 dB and 20,000 at +10 dB on the value,
    0.2 and 0.35 Hz toward the other): p95 the same or lower on every row, none past 700 ms inside the contract, the
    other tone of the pair named on the same starts as before.
  - Loss (400,000 stops at 0 and +10 dB, 24,000 under a flickering carrier): p50, p95 and the slowest the same; at most
    9 more stops in 100,000 past 350 ms, none past 800 ms.
  - Off-table carriers, two hours each at 0 dB (68.2, 161.0, 166.7 and 152.6 Hz, at 48 and 8 kHz): identical, and at
    +30 dB nothing; every tone set just past its gate at +30 dB never named it.
  - The midpoint, 150.64 to 150.76 Hz in 0.01 Hz steps at +10 to +60 dB, 2,000 starts each: never the far side;
    150.70 Hz names nothing at any level; at +40 dB and up 150.68-150.72 Hz names neither, where the analog oracle's
    exclusive 0.5 % rule leaves 150.643-150.75 Hz unlabelled. Two hours of 150.70 Hz at 0 dB read the pair as often
    as before (about 2,950 times an hour, the old detector's own rate there), at +20 dB never.
  - Off-value lock: 810,000 starts from a carrier's start at +20 dB and up, every tone from 100 Hz 0.4 % off: p95 402
    ms (499 ms for the pair), the slowest 553 ms; at +10 dB 150.6 Hz p95 753 ms, all within 1 s, and 250.3 Hz 0.4 %
    high p95 503 ms; at 0 dB 150.6 Hz p95 1.56 s, 250.3 and 254.1 Hz 0.4 % high p95 1.05 s. Every other-tone read is
    one the old detector made too (at 0 dB 150.6 Hz still reads 151.4 Hz on about one start in five, on the on-value
    rules).
  - Precision, 4.6 million hops at 250, 400, 500 and 600 ms with white and f^2 noise: |z| > 3 on 0.04-0.43 % of the
    stationary hops of each cell, mean z^2 0.36-0.82; onset windows that pass the stationarity test, 0.38-0.42 % at
    250 ms (3,400 windows each), 0.42 and 0.44 % over all spans.
  - Talk-off: 20 hours of each speech model with no tone locked the same tones as often as before (4.45 and 0.80 an
    hour at this level, with no noise); 150,000 onsets under speech 10 dB above the tone: none later or another tone,
    78 sooner; 3.4 hours of every tone held under such speech: the same 1,259 relocks. A tone beside a stronger steady
    line near another tone (250,000 receptions): the real tone confirmed when it was before on every one, and the
    line's own tone named on 74 % of them (62 % before), 1.3 s of 2.35 (1.2 before).
  - DCS, 1,000,000 code starts at +10 dB and 200,000 each at +3 dB through 75 and 750 us de-emphasis: no added rule
    fired, every publication and allow-list verdict the same; the CTCSS detector's own state locked on a code's
    waveform on 2 of the 1,400,000, as before.
  - The capture from issue #643, replayed under `-fA --nfm-bandwidth-hz 15000 --squelch noise+3`: `CTCSS 150.0 Hz` 46
    times, `none` 20 and 151.4 Hz once (before: 3, 40 and 1); the 151.4 Hz is the old detector's too, at a
    transmitter's end of message, where its tone runs up to 151.3 Hz for 150 ms. Through the core alone, all 28
    receptions of 0.6 s or more lock 150.0 Hz (p50 380 ms, the slowest 540 ms), never `none` first (before: none).

Detection runs on the FM monitor only (issue #524), DCS (issue #523) as well as CTCSS. `DSP_SYMBOL_REPLAY` feeds the
same CTCSS-bearing monitor blocks, and the same D023N-bearing ones, through the tap on the FM monitor, where they lock,
and on the AM monitor, where nothing is published or logged and a live switch to AM forgets the FM lock;
`APP_COMMAND_QUEUE` checks that the decode-mode switch from Analog to AM clears a received tone or code, and
`RUNTIME_ANALOG_TONES` pins the predicate every frontend's row asks. The `Received tone:` forbid on
`DECODE_IQ_ANALOG_AM_REAL` only guards against a false report: that excerpt carries no sub-audible tone or code.

Retune clearing is covered where each path lives: `DSP_SYMBOL_REPLAY` (the tap reads the raw block before the voice
high-pass removes the tone, leaves the audio byte-identical, clears on an RTL stream-generation or
trunk-tuning-generation move, on a change of the analog profile the RTL stream publishes with neither moved (a width
alone, then the channel filter alone, while the same profile published block after block keeps the lock and its
generation) and on a change between two usable input rates, dropping the read the change falls in (also
sample by sample, where after a drop from 48 kHz to 2500 Hz the old reception ends within one 20 ms read at the new
rate, not 384 ms later at the end of the block, and where the 958 samples of a 1920 Hz tone waiting in the block at 48
kHz, which read as 2500 Hz input are a 100 Hz tone, are dropped rather than locking 100.0 Hz, and a 131.8 Hz tone at the
new rate then locks), publishes an unusable input rate as unavailable without resetting block after block and warns
about it once for each stretch of input at it (a 384 kHz, 48 kHz, 384 kHz sequence warns twice), logs `Received tone:`
once per change of verdict -- not per block, nor for a fade inside the hangover -- and again for a new reception after
the hangover, a reset or a change of input rate, and on a UDP stream whose producer pauses -- driven on an injected
clock -- stamps the deadline the frontends age the row against and starts a new reception after the pause, dropping the
read that spans it and never showing the previous channel's tone, also when the pause falls part-way through a block
(driven sample by sample through the unsynced analog path at 8192 Hz, where the 958 samples waiting in the block locked
the old tone again over a quiet carrier), and on a live radio stream that stops delivering (an `rtl_tcp` outage) the
same way, while IQ replay keeps no deadline and never resets on a gap, and starts a new reception the moment a TCP audio
connection drops when it reconnects inside the read, whose 300 ms backoff is shorter than the pause deadline; skips, on
Pulse, stdin, UDP and TCP input after a reset or a trunk-tuning generation move, the half second of the old channel's
100 Hz tone the input had queued -- read with no time passing on the injected clock, as a decoder drains a backlog,
which heard locked 100.0 Hz again on the new channel -- whether the new channel then arrives in 20 ms reads or in 100 ms
bursts, also when the reset came in a digital mode before detection started, on stdin input whose monitor playback holds
the decoder for each block's 20 ms, and with a raw WAV whose per-block sync to disk holds it 12 or 15 ms (issue #576; a
test hook stands in for the sync, so no test waits on the disk), which makes each 20 ms of the backlog take more than 10
ms to read but is no time spent waiting inside the input read, and while the decoder is descheduled 3 or 9 ms inside
each backlog read, which is time in the read but leaves the span short of half its length, also with stdin's synchronous
playback holding it for each block's 20 ms on top, which only leaving the time spent playing out keeps short of half --
and its own 131.8 Hz tone locks within the p95 target plus one read, while a WAV file is heard at once after a reset, a
UDP stream with nothing queued from the third read after a reset or a generation move, a new channel arriving live after
the backlog on a decoder a 15 or 17 ms sync holds, which leaves it only 5 or 3 ms of each 20 ms read to wait, from its
second read (an 18 ms sync, 2 ms, is below the eighth of a read that shows the input ran dry, and is heard only 2 s
after the retune), and stdin fed faster than real time again after 2 s; driven through `getSymbol()` on UDP input, where
the symbol path brackets the live read and a fake producer delivers each sample at its real-time arrival on the injected
clock, keeps the same skip across a 400 ms hold with a 12 ms sync per block, both after a reset and after a generation
move: the old tone never returns, nothing is heard until a read has had to wait for the producer, well short of the 2 s
cap, and 131.8 Hz then locks within the
p95 target plus one read; restarts the tap at the first sample of the next block when the symbol path drops a
part-collected block (`dsd_symbol_analog_block_reset()` on a receive-family change, or a family switch landing on an
RTL front end), where read on from its place in the dropped block it missed the new block's opening samples; and --
driven through `getSymbol()` on 2500 Hz WAVs, where one 960-sample block is 384 ms -- reads the block as it fills, so a
tone starting mid-block locks within the 400 ms p95 target of its start and a carrier drop is forgotten within the
hangover and two 20 ms reads (read only at block ends they took 576 and 544 ms), and sets aside the part of the monitor
block already assembled at a reset, so the tap reads none of the old channel's samples and the new channel does not lock
its tone again, while the raw WAV keeps every sample of that block -- also in a digital mode, where detection that
starts part-way through the block, after a reset or with none announced, reads from the sample it started on, also
when 959 old samples wait and that sample completes the block),
`FRAME_SYNC_INTERNAL_HELPERS` (the acquisition reset), `ENGINE_NO_CARRIER_RESET` (survives `noCarrier()`,
cleared by the legacy `-Y` step -- on RTL, by rigctl on PCM input in radio-off builds too, and by a failed step whose
rigctl leg already moved the radio -- and kept by a refused one), `ENGINE_CLEANUP_AUDIO` (engine stop frees the detector
and moves the generation on), `ENGINE_CHANNEL_SCAN`/`ENGINE_TRUNK_SCAN` (row commit and target switch),
`DSP_WAV_INPUT_EOF` (the switch to live Pulse input when a WAV file ends), `APP_CONTROL_RX_TONE_VIEW`,
`UI_NCURSES_PRINTER_HELPERS` and `UI_QT_METRICS_MODEL` (a paused stream's publication reads no carrier past its deadline
on the caller's clock) and `APP_COMMAND_QUEUE` (decode-mode change, `RTL_SET_FREQ`, `MANUAL_TUNE`, a manual channel
cycle and scan avoid by rigctl on PCM input, accepted, pending or refused; switching to WAV, Pulse, a named Pulse
source, UDP or symbol-stream input, replay and stop-playback, each opening its input for real (issue #634: files in a
temporary directory, UDP on a free loopback port, Pulse through the `openAudioInput()` wrap), while a switch that cannot
open its input, a stop whose Pulse open fails included, keeps the tone; TCP connect and
reconnect, accepted or refused; and a config apply, which clears the tone when it moves the input or changes the decode
mode -- out of the analog monitor and straight back with no monitor block read in between, the row returns with no
carrier, not the old tone -- and keeps it, generation included, when it changes an unrelated setting or restates the
mode the session is in). The `APP_COMMAND_QUEUE` cases for `RTL_SET_FREQ`, `MANUAL_TUNE`, the manual channel cycle, scan
avoid, the TCP connect and the failed Pulse open, and the `ENGINE_NO_CARRIER_RESET` `-Y` step cases (the rigctl step,
the legacy RTL step and the failed partial hop), stub what they drive through the linker's `--wrap` seam, so they run
only where that seam exists: GCC or Clang builds off macOS, and for `APP_COMMAND_QUEUE` off Windows too. The RTL cases
also need a radio build. All of these bounds come from synthetic signals. `--wrap` replaces only calls that reach the
symbol from another object file, so a call made inside the object that defines it is not wrapped: the input switch lives
in `dsd_audio_input_switch.c`, apart from `dsd_audio.c`, so the `openAudioInput()` wrap reaches its Pulse open.
The untyped manual walk's cases (issue #666: a refused row, the visit windows, a walk with nothing to land on) need no
`--wrap`: they answer the manual retunes' io_control leg through the queue's portable seam,
`dsd_app_command_test_set_manual_tune_leg()` (a sibling of the frequency entry's `dsd_app_command_test_set_tune_leg()`),
with a result scripted per frequency, so they run on every toolchain.

The off-air excerpts are pinned against their oracle labels (see [Tone and code labels](#tone-and-code-labels)) by
cases in the analog block, run through the analog replay host, which reads the received tone from the decoder's
publication into its `tone`, `tone_lock_ms` and `tone_lock_pct` fields:

- `DECODE_IQ_ANALOG_REAL_CTCSS_1514` (`nfm_ctcss_real`): CTCSS 151.4 Hz, locked within the 400 ms bound
  (`--analog-max-tone-lock-ms 400`; 300 ms measured) and no other tone ever reported, the 173.8 Hz neighbour 12.5 kHz
  away included. The excerpt also holds what a detector must drop the tone for: at 3.73 s the tone's phase reverses by
  180 degrees for about 180 ms (a reverse burst), then the tone is absent for about 60 ms under an unbroken carrier
  and comes back at a new phase. The detector drops the tone at 3.86 s, about 130 ms after the reversal, logs `none`,
  and locks 151.4 Hz again at 4.26 s, so the tone reads locked for 88.67% of the excerpt; the case allows that `none`
  rather than requiring it, since only the tone value is a confirmed label.
- `DECODE_IQ_ANALOG_REAL_CTCSS_NOFALSE_SQUELCH_A`, `_SQUELCH_B` and `_AM` (`nfm_squelch_real_a`, `nfm_squelch_real_b`,
  and `am_airband_real` through the FM monitor): each must log the `none` verdict, which shows detection ran, report
  `tone=NA` with a 0.00% lock share, and never log a tone. The squelch excerpts carry 150 bit/s data below 300 Hz and
  speech, the AM one voice on a steady carrier.

The neighbour's 173.8 Hz has no case: `--iq-replay` plays a capture at its recorded centre, with no way to tune
12.5 kHz off it, and a shifted copy would be another committed fixture, which neither the #518 fixture reservations
nor the budget below plan for. The copy is rebuilt outside the tree, byte for byte, by mixing `nfm_ctcss_real.iq` up
by 12.5 kHz with the fixture builder's own cu8 helpers, so the neighbour sits at 0 Hz:

```sh
mkdir -p /tmp/neighbour
python3 - /tmp/neighbour <<'EOF'
import json, math, os, sys
import numpy as np
sys.path.insert(0, "tools")
from build_iq_fixtures import load_cu8_fixture, to_cu8
src, out = "tests/fixtures/iq/nfm_ctcss_real.iq", sys.argv[1]
iq = load_cu8_fixture(src)
iq *= np.exp(2j * math.pi * 12500 * np.arange(len(iq)) / 48000)
to_cu8(iq, headroom=1.0, normalize=False).tofile(os.path.join(out, "nfm_ctcss_real_neighbour.iq"))
with open(src + ".json", encoding="utf-8") as handle:
    meta = json.load(handle)
meta["data_file"] = "nfm_ctcss_real_neighbour.iq"
meta["center_frequency_hz"] -= 12500
meta["capture_center_frequency_hz"] -= 12500
with open(os.path.join(out, "nfm_ctcss_real_neighbour.iq.json"), "w", encoding="utf-8") as handle:
    json.dump(meta, handle, indent=2)
EOF
tools/replay_ab.sh --metric analog --capture /tmp/neighbour/nfm_ctcss_real_neighbour.iq.json \
    --mode -fA --reps 3 --out /tmp/ab/neighbour /tmp/ab/analog_replay.main /tmp/ab/analog_replay.branch
```

The hosts are set up as under [Analog A/B](#analog-ab), which says why three repeats are enough. Over the 12 realtime
repeats measured when this case was added, the detector locked 173.8 Hz at 300 ms on every one, reported no other
tone, and dropped and re-locked it once around a similar reversal and gap at 2.44 s, 90.33% locked in all.

#### Received code (DCS) on the analog monitor

`DECODE_IQ_ANALOG_DCS_023N`, `_023I`, `_NOISY`, `_DROP` and `_NOCODE` (issue #523) replay synthetic NFM under
`-fA -o null` like the CTCSS cases. The fixtures (`nfm_dcs_synth_023n`, `nfm_dcs_synth_023i`, `nfm_dcs_synth_noisy`,
`nfm_dcs_synth_drop`) are built by `python3 tools/build_iq_fixtures.py --derived-only`: the same voice-band audio and
receiver noise with a DCS word in place of the tone, repeated at 134.4 bit/s, bit 0 first, as NRZ at 600 Hz deviation
(a one as positive deviation in normal polarity, the complement in inverted polarity), low-passed below 300 Hz. The
words come from the builder's own Golay encoder, whose layout `RUNTIME_ANALOG_TONES` and `DSP_ANALOG_DCS_GOLAY_XCHECK`
pin against the published words, so the fixtures are correct by construction. No public off-air DCS recording exists
(see [Tone and code labels](#tone-and-code-labels)); a real accept fixture waits for a maintainer recording.

- `_023N`: must log `Received tone: DCS D023N / D047I` (both spellings of the signal, canonical first), and never
  `none`, a tone or another code.
- `_023I`: D023 sent in inverted polarity is the signal of D047N and must log `Received tone: DCS D047N / D023I`, never
  `DCS D023N / D047I`, which a detector that ignored polarity would report. Together the two cases pin the polarity
  convention end to end, through the RTL replay chain; `DSP_FM_DEMOD_REF` pins the discriminator's sign on its own (a
  carrier above the tuned frequency demodulates positive, and D023N sent as +/-600 Hz NRZ reads back as D023N).
- `_NOISY`: D023N's word sent two bits wrong, the same two bits in every repetition, which is no code (two bits from
  D023N and, the code words being at least 7 bits apart, at least 5 from every other); it must log `none` and never a
  code or a tone.
- `_DROP`: the code stops at 1.2 s with no turn-off tone while the carrier and voice carry on: `DCS D023N / D047I`, then
  `none`.
- `_NOCODE`: `nfm_notone_synth` through the narrowest NFM channel (`--nfm-bandwidth-hz 8000`), voice with no code:
  `none`, never a code. `DECODE_IQ_ANALOG_CTCSS_NOTONE`, which fails on a code too, replays the same voice at the
  default width.

The CTCSS cases and the off-air cases fail on any DCS code too, so none of the tone fixtures, the squelch captures'
150 bit/s data or AM airband voice reads as a code. `DECODE_IQ_ANALOG_DCS_023N_HOST` and `_023I_HOST` replay the two
accept fixtures through the analog replay host and match its `tone=` field, which reads the publication's code as both
spellings of its signal, canonical first: `tone=D023N/D047I` and `tone=D047N/D023I` (never `D023N/D047I` for the
inverted word), locked within the 520 ms bound (360 ms measured, 83% of each run locked). Over 12 realtime
`replay_ab.sh --metric analog` repeats against `main` (see [Analog A/B](#analog-ab)), this build read `D023N/D047I`,
`D047N/D023I` and `D023N/D047I` on `_023n`, `_023i` and `_drop` on every repeat (first lock 360 ms on each; 83, 83 and
57% locked), where `main`, which has no DCS detector, reads `NA`; `_noisy`, both squelch captures and `nfm_ctcss_real`
(151.4 Hz at 300 ms, 88.67% locked) read the same in both builds, with every audio column unchanged.

The detector's own bounds are pinned in sample time by `DSP_ANALOG_DCS`, through the pure receive core. Its signals are
built the way a receiver hears them: the transmitter's NRZ word through the receiver's de-emphasis (75 us, or the
750 us land-mobile option) and the demodulator's DC block (`dc += (x - dc) / 2^11`, as `demod_pipeline.cpp` runs it),
plus white noise at an in-band (0-290 Hz) signal-to-noise ratio against the NRZ's power, all from seeded generators.
Its pins are stronger than the per-event ceilings in `<dsd-neo/dsp/analog_rx.h>`: every stop meets the loss p95
target on its own, and at 3 dB every row through the demodulator's DC block meets the lock p95 target and every
fixed-seed start there locks within 700 ms.

- Lock: every code in both polarities at 48 kHz, with both de-emphasis settings, within 520 ms of its onset at 10 dB and
  700 ms at 3 dB (p50 347-356 ms; the slowest 400 ms at 10 dB and 529 ms at 3 dB), each 3 dB row within the 450 ms p95
  target; at 8, 44.1, 48 and 78.125 kHz, every eighth code in both polarities within 520 ms at 10 dB and every second
  code, 104 starts a row, within 700 ms at 3 dB, each 3 dB row within the p95 target (p95 370, 379, 393 and 415 ms;
  worst 529 ms at 78.125 kHz); PCM input through a 10 Hz sound card coupling in place of the demodulator's DC block, at
  48 kHz with 75 us, every second code in both polarities within 520 ms at 10 dB (worst 376 ms), and at 3 dB, which the
  timing contract does not cover through a coupling, every code in both polarities within the row's own pins, p95 550 ms
  and 1,000 ms a start (p95 436 ms, worst 683 ms); a DC step at the onset, as a carrier off frequency puts under the
  code: through a DC-coupled PCM input at 48 kHz, every second code in both polarities with a step of 1, 2 and 4 times
  its level, up or down, within 520 ms at 10 dB (worst 413 ms), and every code in both polarities with a 4x step within
  700 ms at 3 dB and the 450 ms p95 target (p95 390 ms, worst 473 ms); through the demodulator's DC block at 8 kHz,
  where it removes a step slowest, every second code with a 4x step within 520 ms at 10 dB (worst 422 ms) -- the
  detector without its balance slicer fails the first row (some starts not locked within 670 ms, p95 639 ms); a code
  under transmitter-filtered speech 10 dB above it within 700 ms, and held from then on for 20 s; a transmitter at 134.3
  or 134.5 bit/s locks and holds for 8 s; the alias pins (D023I is published as D047N, D047I as D023N, D754I as D116N
  and others) through the detector.
- Acquisition: a code whose every other word is damaged, so that no two windows 23 bits apart match, started at the top
  of a clean word once random bits have settled the receiver, at 8 kHz: one bit off, the bit spread over the word, locks
  every code in both polarities within 520 ms of its start, and bits 3 and 12 off lock none. A rule asking for both
  windows exactly fails the first, and one allowing two bits the second.
- Hold and loss: one wrong bit in every word, in the same bit or moving through the word, holds for 20 s; two wrong bits
  in every word lose the lock within 522 ms of the damage (a window holds both errors only once it lies wholly after the
  damage started, up to a word later), and nothing locks in its place; a code that stops under a live carrier is lost
  within 350 ms (p50 293 ms), and the 134.4 Hz turn-off tone within 150 ms (p50 76 ms, worst 99 ms); a steady 130, 134.4
  or 140 Hz component at the code's power or 3 dB above it, starting under a held code, never ends the lock (the
  turn-off rule waits for the code to go too); a carrier drop is forgotten within the 200 ms hangover, and a 150 ms
  dropout inside a transmission keeps the lock; that hangover running out, and the core's reset under a running code,
  unlock the detector at once: a carrier back with no code never locks, one back with another code never shows the old
  one, and the same code shows again only once read twice from scratch, not within 330 ms of the reset; a code that
  stops under a carrier up for 20 ms of every 40-180 ms is lost within the 64-bit span and a word of the stop (649 ms;
  worst 577 ms over 100 cases at every rate, 1 and 20 ms blocks), with the carrier open throughout; the same code
  starting over 1 to 22 bits and a share of a bit further on in its word, on a continuous carrier and after 120 and
  190 ms gaps, keeps one lock and never reads `none`.
- Publication: a code outranks a tone. A CTCSS tone that locks under a held code never shows while the code holds, and a
  code that locks under a held tone replaces it at once, within the 10 dB bound of the code's start; both detectors are
  locked meanwhile, so the rule, not a missed detection, decides the display. The two long-run starts at 10 dB in which
  a code's own waveform read as a CTCSS tone before the code locked (D274N as 67.0 Hz at 8 kHz, D122N as 77.0 Hz at
  78.125 kHz), replayed exactly, show the code 346 and 357 ms after its onset; a rule that let the first lock keep the
  publication showed D122N only after 535 ms, when the tone was lost.
- Rejection: ten minutes of random bits at 134.4 bit/s; the 74 rotation classes of the Golay (23,12) code that carry
  no supported code, in both polarities; every supported word sent bit-reversed that is more than one bit from every
  supported word; every CTCSS tone at 8 and 48 kHz, clean and at 10 dB, never locking even for a moment; and two
  minutes each of unfiltered and transmitter-filtered speech: none locks. A carrier with no code reads `detecting`
  until 500 ms, then `none`, and a code that starts later still locks within its bound. A rate beyond the detector's
  sample ring (none the front end delivers) leaves it inert, reporting no code.
- Invariance: the RTL live, replay and int16 PCM scales lock in the same block, and block size never moves the lock.

`DSP_ANALOG_CTCSS` also checks that every supported code's waveform locks once as DCS, under its canonical name, and
never as a CTCSS tone, reading the CTCSS detector's own state, where the code's lock would hide one from the
publication; that every other periodic waveform locks nothing, not even for a moment, unless it is one bit from a
supported word, when it locks once as that code; and that the words that come nearest to a table tone, at least three
bits from every supported word, lock nothing at every rate and SNR. `DSP_SYMBOL_REPLAY` runs D023N and the inverted word
through the real tap and checks the `Received tone: DCS` line, and the resets that clear a tone are shown to clear a
code as well: a trunk-tuning or RTL stream generation move and an announced reset in `DSP_SYMBOL_REPLAY`,
`RTL_SET_FREQ`, `MANUAL_TUNE` and a decode-mode change in `APP_COMMAND_QUEUE` (each named for the tone and the code
pass), a `-Y` row commit in `ENGINE_CHANNEL_SCAN`, and an `nfm-conventional` target switch in `ENGINE_TRUNK_SCAN` (the
visit cap moving on under the carrier that carries a code, then an operator advance back). The two scan tests clear the
code through their own stub of the acquisition reset each switch calls, so they show that the switch calls it and that
no parked state brings the code back; `FRAME_SYNC_INTERNAL_HELPERS` checks that the real reset clears a code, called as
a trunk-scan target switch calls it. That a reset clears the detector itself, not only the publication, is shown twice:
in `DSP_SYMBOL_REPLAY` the same code running on through a generation move is neither shown nor logged for 300 ms after
it, less than the 342 ms a lock read from scratch needs, and after the announced reset the inverted word locks as D047N
with D023N never shown again; `DSP_ANALOG_DCS` runs the core's own reset (the carrier hangover running out, and
`dsd_analog_rx_core_reset()` under a running code) and checks the detector is unlocked at once and the old code never
shows again. A reset that kept a held lock fails both. `APP_CONTROL_RX_TONE_VIEW`, `UI_NCURSES_PRINTER_HELPERS`,
`UI_QT_METRICS_MODEL` and `UI_QT_QML_CALL_LISTS` pin the `DCS D023N / D047I` text (both spellings of the signal,
canonical first, with the second one's code and polarity beside the first's), the names the view refuses (an unsupported
code, a rotation alias, a non-canonical polarity), and the received code kept apart from a configured policy value.
`RUNTIME_ANALOG_TONES` pins that every supported signal has exactly two supported spellings, the canonical normal code
and one inverted code, against the golden alias table, and the label that names both; and that every supported code's
word carries 11 or 12 ones in either polarity (000's carries 7), which the balance slicer relies on.
`RUNTIME_ANALOG_TONES` and `DSP_ANALOG_DCS_GOLAY_XCHECK` pin the published words of 023, the inverted 023, 047, 020 and
000 (onfreq's DPL/DCS page), 047 a supported code of its own and 020 a word of another rotation class, so check bits
that do not follow from 023's, before and after the mapping onto `Golay24.hpp`.

Long-run sweeps (offline, the `DSP_ANALOG_DCS` signal model through the pure receive core, a random code and polarity
per start with the onset anywhere in a word; `<dsd-neo/dsp/analog_rx.h>` sets its ceilings above the slowest event):

- Lock at 10 dB, 7,000,000 starts: 500,000 each with 75 and 750 us at 48 kHz, p95 369 and 370 ms, the slowest 429 and
  422 ms; 1,000,000 each with 75 and 750 us at 8, 44.1 and 78.125 kHz, p95 367-370 ms, p99.99 398-412 ms, the slowest
  437 and 445 ms at 8 kHz, 428 and 434 ms at 44.1 kHz and 428 and 424 ms at 78.125 kHz (75, then 750 us). No code's own
  waveform read as a CTCSS tone first. An earlier 7,000,000-start sweep, on other seeds and before the balance slicer,
  found it twice (D274N as 67.0 Hz at 8 kHz, D122N as 77.0 Hz at 78.125 kHz, both 75 us), shown for 161 and 71 ms
  until the code outranked it; `DSP_ANALOG_DCS` replays both on this detector. Under a rule that let the first lock
  keep the publication, D122N showed only after 535 ms, when the tone was lost.
- Lock at 3 dB, 8,500,000 starts: with 75 us, p95 376, 382, 385 and 399 ms at 8, 44.1, 48 and 78.125 kHz (500,000,
  500,000, 1,000,000 and 1,000,000 starts), the slowest 868, 830, 861 and 1,022 ms; with 750 us, p95 385, 392, 396
  and 415 ms (500,000, 500,000, 2,000,000 and 2,500,000 starts), p99.9 at most 690 ms, the slowest 781, 910, 992 and
  1,224 ms. 23 starts took longer than a second, all at 78.125 kHz and 21 of them with 750 us, where the demodulator's
  DC block sags the most and the de-emphasis smears a code's isolated bits. None read a tone first.
- The acquisition rule, 100,000 starts per rate (8, 44.1, 48 and 78.125 kHz) and de-emphasis at 3 and 10 dB, against the
  same detector asking for both windows exactly: at 3 dB p95 377-416 ms against 436-666 ms (past the 450 ms target in
  7 rows of 8), at most 0.1% of starts past 700 ms against 0.3-3.5%, and none past the 1,500 ms ceiling against 8 (the
  slowest 1,662 ms); at 10 dB the slowest 422 ms against 553 ms, 2 of 800,000 past 520 ms.
- A DC step at the code's onset, from a carrier off frequency, of 1, 2 and 4 times the code's deviation up or down,
  50,000 starts per rate (8, 44.1, 48 and 78.125 kHz) and condition, 75 us (and 750 us for the 4x step through the
  demodulator's DC block and a DC-coupled input): through the demodulator's DC block, a DC-coupled PCM input and a 1 Hz
  coupling, every one of the 1,200,000 starts at 10 dB with a 1 or 2x step within 520 ms (the slowest 473 ms,
  DC-coupled) and p95 at most 421 ms at 3 dB (the slowest 882 ms); with a 4x step 1 of 1,000,000 at 10 dB past 520 ms
  (526 ms, DC-coupled at 48 kHz with 750 us, the next 496 ms) and at 3 dB p95 up to 474 ms (a 1 Hz coupling; 473 ms
  through the demodulator's DC block at 8 kHz with 750 us), the slowest 1,020 ms. Through a 10 Hz coupling every start
  at 10 dB within 520 ms (the slowest 511 ms), and at 3 dB p95 482-544 ms (475-483 ms without a step). A DC-coupled
  input with no step: p95 367 ms at 10 dB and 377 ms at 3 dB. Once a code's own waveform read as a CTCSS tone first
  (D225I as 77.0 Hz for 50 ms, a 2x step through a 10 Hz coupling at 44.1 kHz and 10 dB). The detector before the
  balance slicer, through a DC-coupled input with a 2x step at 48 kHz and 10 dB: p50 617 ms, 19,990 of 20,000 starts
  past 520 ms; with a 4x step p50 837 ms, every one past it.
- PCM input through a sound card's coupling in place of the demodulator's DC block (a one-pole high-pass, 75 and 750 us,
  75 then 750 us in each pair below): with a 10 Hz corner at 10 dB, 200,000 starts each at 44.1 and 48 kHz, p95
  371-372 ms, the slowest 441 and 451 ms at 44.1 kHz and 477 and 465 ms at 48 kHz; at 3 dB, 200,000 each at 44.1 kHz and
  500,000 each at 48 kHz, p95 475 and 525 ms at 44.1 kHz and 483 and 535 ms at 48 kHz, p99.9 837-930 ms, the slowest
  1,372 and 1,605 ms at 44.1 kHz and 1,463 and 1,702 ms at 48 kHz. With a 15 Hz corner at 48 kHz and 75 us, 100,000
  starts each: 5 past 520 ms at 10 dB (the slowest 649 ms), and at 3 dB p95 716 ms, the slowest 2,284 ms. A droop
  slicer that matched the 10 Hz coupling (0.63 a bit in place of 0.55) was slower there (p95 518 against 485 ms at
  48 kHz, 75 us, 3 dB, the same 100,000 starts).
- Loss when the code stops under a live carrier, 1,000,000 stops at 3 and 10 dB over the same rates and de-emphasis:
  p95 at most 328 ms, p99.9 at most 377 ms, the slowest 591 ms. About 9 stops in 100,000 take longer than 450 ms: the
  noise that follows reads as the code once more (within one bit of the word expected next, or exactly at another
  place in it), which starts the 32 bits over. The balance slicer holds only on an exact read: allowed a bit of slack,
  it read noise as the code about twice as often (25 against 14 of 200,000 stops past 450 ms at 48 kHz, 75 us, 3 dB).
- Loss on the turn-off tone, 1,000,000 at 3 and 10 dB: p95 at most 134 ms (750 us at 3 dB; 97-109 ms otherwise), p99.9
  at most 224 ms, the slowest 353 ms (78.125 kHz, 750 us, 3 dB, a turn-off the detector before the balance slicer reads
  the same, which is why the ceiling is 400 ms and not 350).
- Loss under a flickering carrier (openings of 1-60 ms between dropouts of 10-199 ms from the stop), 16,000 stops at 8,
  44.1, 48 and 78.125 kHz, 3 and 10 dB: p95 at most 548 ms, the slowest 619 ms (a loss that counted only bits read with
  the carrier open, with no span, took p95 1,270 ms and the slowest 1,755 ms at 48 kHz). After a single 120 ms dropout
  with the code gone, 16,000 returns: lost p95 368 ms after the carrier came back, the slowest 591 ms (twice in 16,000
  the noise read as the code once more).
- The same code at another place in its word, a shift of 1-22 bits and a random share of a bit, half on a continuous
  carrier and half after a 120 or 190 ms gap: at 10 and 20 dB, of 7,040 restarts at 8, 44.1, 48 and 78.125 kHz one
  showed `none` briefly (48 kHz, 10 dB, after a 190 ms gap, as the detector before the balance slicer does too) and none
  another code (a hold that followed only the expected place dropped 396 of 440 to `none` at 48 kHz, 20 dB); at 3 dB,
  0-19 of 440 per condition dropped and locked again.
- Holds (random codes, 60 s each): at 3 dB with nothing else in the band, a held code dropped once in 200 minutes with
  750 us at 78.125 kHz and once in 200 minutes with 75 us at 48 kHz, never in 200 minutes with 750 us at 48 kHz, each
  time locking again, and never in 20 minutes at 10 dB; with a steady 130 Hz component 3 dB above the code or 134.4 Hz
  at its power, about once or twice a minute at 3 dB and never at 10 dB; under transmitter-filtered speech 10 and 20 dB
  above the code never in 12 minutes each; under unfiltered speech 10 dB above it, outside the contract, about 7 times
  a minute (the code shown 96% of the time; before the balance slicer 9 times a minute and 94%); at 0 dB in-band,
  outside the contract, about twice a minute. A DC-coupled input with a 4x step at the onset of each 10 s hold, at 3 and
  10 dB, and the demodulator's DC block with the same step at 8 kHz and at 48 kHz with 750 us, 3 dB: 200 holds each, no
  loss.

Known gaps and caveats:

- **TETRA** replays are synthetic apart from two off-air control-channel captures, so no replay covers a real
  traffic channel, direct mode or a retune to follow a call; following runs against stand-in tuning hooks in
  `TETRA_TRUNK_SM`, `ENGINE_TETRA_TRUNK` and `TETRA_CALLS` ([TETRA protocol tests](#tetra-protocol-tests)). The
  speech path's unit tests drive it with a stand-in decoder whose samples say which frame they came from;
  `TETRA_VOICE_CODEC` and `DECODE_IQ_TETRA_REAL_AIR_CALL_AUDIO` check that mbelib-neo's decoder plays, not how the
  speech sounds. The uplink is not decoded.
- **X2-TDMA** has no usable public sample and is untested here.
- **dPMR** decodes only what its CRCs verify (issues #407, #890). The `dpmr` off-air capture is received at inverted
  polarity: under `-xd` it decodes (`DECODE_IQ_DPMR_OFF_AIR`: the nine powersave and normal Communications_Start
  headers of one key-up, called and calling `3939*5*`, channel code 2, one call row, the CCH CRC-7 passing), and its
  end frame lies past the capture's 10 s. Read in the default polarity it carries nothing checkable, which is why the
  CRC was once thought to be broken: `DECODE_IQ_DPMR_MARGINAL` pins that it still syncs and publishes no identity
  then. `DECODE_IQ_DPMR_SYNTH` is the synthetic accept case.
- **P25 Phase 2** asserts SACCH framing only. Full payload decode needs the
  system WACN/SYSID/CC via `-X`, which the public sample does not identify.
- Call-state timers run on the capture's clock under replay (issue #572), so an
  assertion that depends on one holds in `fast` and `realtime` replay alike.
  `-T` and `-Y` replays are outside that guarantee (see
  [Replay determinism](#replay-determinism-issue-572)): under `-T` the P25
  trunking watchdog checks its timers at a real-time cadence, and under `-Y`
  replay refuses the scanner's retunes, so its hangtime and visit timers cannot
  follow the scan they time.
- **AM** cases run `-fM`, native AM reception (issue #524): `DECODE_IQ_ANALOG_AM_*` in the table below. Under `-fA` the
  FM monitor demodulates `am_airband_real`, which measures an FM discriminator on an AM signal, so `-fA` cannot stand in
  for an AM case (`DECODE_IQ_ANALOG_REAL_CTCSS_NOFALSE_AM` uses it under `-fA` only as no-false-lock material for the
  tone detector). The excerpt serves `-fA` for another reason: its carrier sits within a few hertz of 0 Hz, where the
  modulation auto-switch (`frame_sync_maybe_auto_switch_modulation()` in `src/dsp/dsd_frame_sync.c`) votes for CQPSK.
  The switch used to run in analog-only mode too, because `-fA` does not set `opts->mod_cli_lock`: it applied the P25
  CQPSK demod profile to the RTL front end, which then delivered CQPSK symbols instead of monitor audio, after 0 or 20
  ms of monitor audio in `fast` replay and 680 ms in `realtime` (the switch's dwell was then timed by the wall
  clock). The analog family (`dsd_opts_is_analog_family()`) now stands the switch down, so the front end stays on the
  monitor path whatever the carrier offset, and replay of the excerpt is sample-deterministic. Two tests pin it:
  `FRAME_SYNC_INTERNAL_HELPERS` feeds the switch CQPSK-favouring metrics under the analog preset and requires no vote
  and no demod profile, with no clock involved, and `DECODE_IQ_ANALOG_NO_MOD_AUTO_SWITCH` replays the excerpt under
  `-fA` and requires all 8000 ms on the monitor path. The vote is not the hunt's only request: every symbol profile the
  sync hunt asks for goes through `rtl_maybe_apply_demod_profile()`, which sends the RTL front end nothing in
  analog-only mode, so a two-level profile the hunt re-normalises when its dwell runs out (a live switch to `-fA` from
  D-STAR leaves the hunt on 4800/2) cannot narrow the monitor to a digital channel either; `FRAME_SYNC_INTERNAL_HELPERS`
  pins that guard on both paths. The analog replay host still warns whenever the front end delivers CQPSK symbols, since
  symbols are not samples at the output rate and its stream clock then does not measure stream time, and every
  registered `-fA` case fails on that warning (`NOT_EXPECTED`); `tools/replay_ab.sh` leaves such repeats out (its
  `off_path` column). An AM case on this excerpt (`-fM`) carries the same guard.


### TETRA protocol tests

`ctest --preset dev-debug -L tetra --output-on-failure` runs them. Signalling blocks are built field by field from the
ETSI tables (`tests/protocol/tetra/tetra_test_pdu.h`), so a test states the PDU it sends rather than a hex string,
except where a published vector is the point. Whole bursts are encoded by `tests/protocol/tetra/tetra_test_burst.h`,
the downlink transmit chain of EN 300 392-2 clause 8 (signalling blocks, the BSCH and the AACH) and full-slot speech
(EN 300 395-2 clause 5.5), whose CRCs, mother codes and scrambling sequence are written out from the standard rather
than taken from the decoder, so a decoder that agrees
with them on a wrong seed or polynomial fails. Tests that need time run on the decode clock's TEST source.

| Case | What it pins |
| --- | --- |
| `TETRA_BITS` | The bounded bit reader: MSB-first reads, a read past the end fails and keeps failing, type-2 presence bits and type-3/4 element chains (EN 300 392-2 clauses 14.7, 18.4). |
| `TETRA_AIR_CHAIN_VECTOR`, `TETRA_REAL_AIR_BIT_TRACE` | Fixed BSCH and SYSINFO type-5 vectors through descrambling, deinterleaving, depuncturing, Viterbi and CRC, kept out of the fixture generator so a generator and decoder cannot agree on a wrong order (deinterleaving before descrambling fails the CRC); a CRC-decoded off-air BNCH; BSCH and SYSINFO parsing against a [published Osmocom real-air decode](https://lists.osmocom.org/hyperkitty/list/tetra@lists.osmocom.org/thread/6DN55M2TG23RWBDOLGJYJPNQB337C4H6/) (MCC 293, MNC 7, colour code 3, 393.7125 MHz). |
| `TETRA_RCPC_MAP`, `TETRA_DEPUNCTURE_REGRESSION`, `TETRA_SCH_HU` | Every RCPC puncturing scheme against its clause (EN 300 392-2 8.2.3.1, EN 300 395-2 5.4.3.2), a round trip through the production coding chain, and the SCH/HU coding loop. |
| `TETRA_SPEECH_CHANNEL`, `TETRA_SPEECH_REORDER`, `TETRA_ACELP_REFERENCE` | The speech channel decoder against an encoder written from EN 300 395-2 clause 5, CRC and parity bit included (a wrong parity bit fails it; random blocks are almost never speech); type-1 bits to speech frames (tables 4 to 6); telive's GPL-3.0 "Hello Tetra" sample decoded to the 8,220 bits the ETSI reference decoder produces, with every class-2 CRC passing (`tests/fixtures/tetra/acelp/PROVENANCE.md`). |
| `TETRA_BURST_VERDICT` | Whole bursts through the dispatch handler: PROFILE_PROVEN for a burst that decoded a CRC-passed block and UNPRODUCTIVE otherwise, the synchronisation burst's BNCH decoded with the scrambling its BSCH just set, a failed signalling CRC dropping the timeslot's partial TM-SDU, and the MAC given the network's colour code. A colour code 0 cell's blocks, SYSINFO included, decode with the predefined all-zero scrambling whatever its network, and name no MCC or MNC from a `--tetra-net` preset. A synchronisation burst is read with its own training's polarity, which becomes the carrier's only once its BSCH (or a DSB's SCH/S) passed, so a failing burst of the other polarity leaves the normal bursts after it decoding. Every burst, a control uplink burst included, ends for the frontends with its own publication. A radio's clear registration in a control uplink burst's SCH/HU or a normal uplink burst's SCH/F publishes the algorithm it proposes and the uplink's encryption; a block whose CRC failed, a stealing channel half slot and a synchronisation burst's block 2 in an uplink session change neither, a carrier boundary publishes the uplink's encryption unknown at once and leaves the published mode alone, and direct mode clears it. A block of all zero bits, which fails the signalling CRC and passes as speech, is tried as full-slot and half-slot speech under an AACH naming a traffic usage marker or one with four bit errors, and not under one saying common, assigned or both kinds of control or unallocated (three corrected bit errors either way). |
| `TETRA_AACH` | The shortened (30,14) Reed-Muller code of the AACH (EN 300 392-2 clause 8.2.3.2) and the downlink usage of table 21.82, against AACH words received off air from `tetra_call_real_air_72k` (common control, the call's traffic usage marker 51, assigned control between its talkers, two with bit errors corrected), so an encoder and decoder sharing a wrong generator fail; minimum distance 8 over every codeword, every error of up to 3 bits corrected and every 4-bit error on a codeword refused. |
| `TETRA_TDMA_CLOCK` | The BSCH sets TN, FN and MN as sent (1-based); normal bursts advance the clock by the slots counted since, wrapping FN 18 to 1 and MN 60 to 1 and counting hyperframes, so the EN 300 392-7 initial value is never 0. |
| `TETRA_MAC_STATE`, `TETRA_MAC_PDUS`, `TETRA_MAC_FRAGMENTS` | The downlink MAC and basic-link LLC of EN 300 392-2 clauses 21 and 23: PDUs bounded by their length indication, several PDUs per block, fill bits, the Null PDU, encrypted TM-SDUs left unparsed, the LLC FCS against the CRC-32/BZIP2 check value and an annex C long division, MAC-D-BLCK, ACCESS-DEFINE and SYSINFO through their decoders, the cell's security from SYSINFO (the extended services broadcast and the BS service details' air encryption bit, each kept until the next SYSINFO that carries it, forgotten with the cell); TM-SDU reconstruction per timeslot with its guards and the N.203 limit. |
| `TETRA_MLE_CMCE`, `TETRA_MLE_PDUS`, `TETRA_CMCE_PDUS`, `TETRA_SDS_PDUS`, `TETRA_SDS_APP`, `TETRA_D_TX_GRANTED_CHAN` | MLE routing and the CMCE, SDS, SNDCP and MLE protocol decoders against their tables (clauses 14, 18, 28, 29): a PDU that does not fit, or ends without its O-bit or terminating M-bit, acts on nothing; SDS text with unpaired surrogates and C1 controls made safe; concatenated SDS reassembled per session and timed out on the decode clock; the SDS PID extension, SDS-TL types, type-3 elements, every text coding scheme against the published mappings, location system coding, user data headers and their reassembly, and each notice form. |
| `TETRA_SDS_REFERENCE_MAC` | A published 272-bit MAC PDU from smarek/kaitai-tetra-sds (Apache-2.0) through the MAC, LLC, MLE and CMCE into the event history as a data notice: message reference 32, text `Ahoj`. |
| `TETRA_MM_DISPATCH` | MM PDUs (EN 300 392-2 clause 16, EN 300 392-7 annex A) through `tetra_mm_decode()`, with frozen hexadecimal PDUs for tables A.4, A.26, A.30a and A.31, the KSG the ciphering parameters of D-LOCATION UPDATE COMMAND and REJECT name for the serving network, the KSG of an SCK Provide counted only with an SCK for trunked mode, and the carrier-number-to-frequency calculation. |
| `TETRA_UL` | The uplink reader (`tetra_ul.c`): MAC-ACCESS and MAC-DATA headers with SSI and event label addresses, length indications bounded by the block and their reserved, QAM-only and stealing-channel-only values, Null PDUs (their encrypted flag counts), fill bits, encrypted TM-SDUs, the other uplink PDU types left unread, only the first PDU of a block read, an encrypted PDU's SSI named as an encrypted short identity, the basic link LLC with its FCS (a fragment start read without it), the MLE discriminator, and a U-LOCATION UPDATE DEMAND's ciphering parameters (class 2 and class 3, all ten bits) noted as a proposal for the serving network, never as its algorithm. |
| `TETRA_DMO` | Direct mode (EN 300 396-2 to -5): each DM PDU read with its own layout, the DM colour code, the security class of the current call and the KSG and key number of the DMAC-SYNC that set up its transmission; SCH/S and SCH/H vectors from a real 851.0125 MHz call. |
| `TETRA_AIR`, `TETRA_CRYPTO` | The EN 300 392-7 initial value, the encryption cipher key TB5 derives for the carrier being received (Midnight Blue's published TB5 vectors), the key stream segments of full- and half-slot speech (table 6.4), the published TEA1, TEA2 and TEA3 vectors, and TEA1 from its reduced key (the registers TETRA_crypto builds for those TEA1 keys); which key decrypts which carrier (a reduced key only its own channel, a key's own algorithm, the network's single signalled one), and the KSG evidence kept per network, keyed networks never evicted, with the algorithms uplink registrations proposed kept apart from it. |
| `TETRA_CALLS` | Call records by call identifier, channel allocations attached to the call they came with or to the addressed party's, the followed call chosen by talkgroup policy and the encryption lockout, and the followed, heard and direct mode calls published as canonical calls from their signalling and speech. |
| `TETRA_TRUNK_SM`, `ENGINE_TETRA_TRUNK` | The trunking state machine per session: CRC evidence before a grant is followed, tunes the backend completes at once, completes later or fails, the grant timeout and the hangtime after speech, releases by call identifier; the engine's tick, the carrier boundary that drops a followed call without tuning, and the no-carrier pass that forgets the carrier's evidence. |
| `PROTOCOL_TETRA_FOREIGN_CELL` | A followed call returns to the control channel it left (the home), and nothing another cell sends on the followed carrier changes that, with real MAC, BSCH, call records and state machine and the carrier's bursts encoded whole: every way back (hangtime, release, grant timeout, trunking turned off and on, a follow on the home's own carrier) goes home after another cell's SYNC or SYSINFO was heard, and tunes in flight, refused, deferred and failed returns and every end of a follow keep or drop the home as they should. While a follow is guarded, another network or colour code's SYNC (its block 2 undecoded, no polarity), a SYSINFO naming another main carrier or location area, a direct mode burst (hard and soft decision) and another colour code's grants change nothing; a home SYSINFO gives an unknown home its location area. A channel allocation with its cell change flag (a D-SETUP, a move, a usage marker, an event label, a go to the MCCH, in a MAC-END, with MM PDUs) is logged only. Another cell's AACH word (0x0000 under colour code 8 reads as usage marker 51 under the home's colour code 1) keeps a silent call no longer than 4 s after the home's last CRC-passed block and gives or keeps no receive permission without it, while a live home carrier keeps a silent call to its grant timeout, its SYNC or its CRC-passed full-slot speech on another timeslot (another colour code's is none) being that block; adverse AACH words still end a call. |
| `TETRA_VOICE_GATE` | The followed call's timeslots on its settled carrier once its signalling proved it there; one heard timeslot at a time when not trunking, held only by speech that plays (muted speech shows its call and gives way); direct mode always; the call each burst belongs to and its encryption class. |
| `TETRA_VOICE_PIPELINE`, `TETRA_VOICE_CODEC` | The speech path against a stand-in decoder (`tests/protocol/tetra/tetra_test_codec.c`) installed with `tetra_voice_set_codec_for_test()`, its samples saying which decode made them: speech starts at a CRC-passed burst, bad frames after it are concealed until a run of four ends it, a stolen half slot's frame is concealed ahead of its speech frame, 240-sample frames leave the output whole 160-sample blocks with the rest carried, a carrier-boundary reset drops the carry and resets the decoder, air-encrypted speech is decrypted at the right key stream bits once it is back in speech frame order, a TEA1 reduced key decrypts its own carrier's speech and no other's, speech starts over at another call or another talker, and the channel, timeslot, encryption, talkgroup and record gates hold back what they should. A decoder that cannot be made, and one whose decodes fail, give one log line each and no audio. `TETRA_VOICE_CODEC` also plays good, CRC-failed and stolen frames through mbelib-neo's decoder and requires exactly the samples a fresh decoder makes of the same frames, before and after a carrier-boundary reset. |
| `TETRA_PUBLICATION`, `APP_CONTROL_TETRA_VIEW`, `TETRA_FMT_HELPERS` | What the decoder publishes for the frontends (nothing before a block decoded, the timeslot bitmap TN1 first, the algorithms signalling named and, apart from them, those uplink registrations proposed, the uplink's own encryption, the cell's security, the carrier being received through tunes in flight, completed and rolled back, which kind of key applies, never a key, cleared with the state), the rows every frontend shows from it, and the encryption-mode and MM status names. |

### NXDN sites and control channels (discussion #748)

`ctest --preset dev-debug -R 'NXDN|ENGINE_P25_POLICY_STORE_GUARD' --output-on-failure` runs these with the rest of
the NXDN tests. The element decoder and the channel resolver are the real ones. `NXDN_COMPOSITE_CONTROL` and
`ENGINE_NXDN_FOREIGN_CONTROL_RETURN` build whole frames as the air carries them (LICH, the convolutionally coded CAC,
FACCH1 and SACCH with their CRCs, the PN95 scramble) and read them back through `nxdn_frame()`, so the LICH reading
and the foreign-frame decision are the decoder's, not a classification the test hands it. Time runs on the decode
clock's TEST source.

| Case | What it pins |
| --- | --- |
| `NXDN_CHANNEL_ACCESS` | A site's channel access parameters (TS 1-A §6.5.36) through SITE_INFO and CCH_INFO: another site's parameters with overlapping channel numbers give new frequencies and drop what DFA learned under the old ones; a SITE_INFO in channel notation (RCN 0) after DFA leaves DFA; imported channel map rows, and a row re-imported at a DFA frequency, are never dropped; a repeated SITE_INFO keeps everything; invalid parameters resolve nothing; the display resolver keeps nothing; a full learned record answers without keeping. Following a call, another site's SITE_INFO (other base and step) changes nothing and its CCH_INFO channels are only displayed; back on the control channel this site's CCH_INFO resolves with this site's parameters. An SRV_INFO naming a new site stops the old parameters. CCH_INFO prints Curr/New/Add/Del in both notations. |
| `NXDN_COMPOSITE_CONTROL` | Composite control channels (RTCH_C, TS 1-C §16.3) and another channel's control traffic on a followed channel: a session starting on a composite control channel reads Type-D until a CCH_INFO says Type-C, then decodes SRV_INFO with the Type-C layout and latches the site without parameters until a SITE_INFO; a CAC says Type-C too; with nothing saying Type-C the Type-D reading is unchanged, and noting Type-C drops a Type-D misreading. Site B's CAC or RTCH_C on the followed frequency, with B's RAN or one A also uses, changes no site, RAN, access code, received identity, control channel or voice activity, follows no grant and stamps the foreign marker, through the whole frame path too; a call on this site's own composite control channel (2.5 kHz off counts as the same channel, 6.25 kHz does not) is the site's own. The verified talkgroup proof (issue #903): a conventional, Type-C traffic and composite (after Type-C) group VCALL is noted with its variant, call type and inter-system bit; a Type-D one by its full address once the next SCCH confirms the run; a cold-start composite VCALL (either layout), a followed channel with no Type-C, a private call and the ARIB VCALL are not. |
| `NXDN_CIPHER_SESSION` | NXDN DES and AES voice from received frames to the vocoder's bits: whole frames built around the tone vectors of NXDN TS 1-D §§7.2.1.2 and 7.2.1.3 go through `nxdn_frame()` and the real vocoder, and the frame log gives the bits back. A transmission heard from its start decrypts to the tone, and its second session under the second IV. A late entry is silent until an IV was received; so is one after a TX_REL, a DISC, a TX_REL with a spare flag, or a new transmission's first frame whose IV was lost, whether the ended session was half used or its next IV still waited, and so is the voice after a frame that was not read. A forced scrambler and a VCALL that names no call leave things as they are. A TX_REL_EX keeps the session, what DMR and P25 do to the shared buffers does not reach it, a control channel's 0x03 is no IV, 32 words use it up, and a clear call after a retune, a release or a new first frame plays from its first word |
| `ENGINE_NXDN_FOREIGN_CONTROL_RETURN` | The real engine loop and NXDN frame decoder, a rigctl peer taking the tunes: A's CAC grant is followed to F, A's DISC is missed, and site B's control channel keeps NXDN sync on F, dedicated (CAC: SITE_INFO and a VCALL_ASSGN_DUP of B's) or composite (RTCH_C: SRV_INFO, the grant and voice frames), the composite one with B's RAN and again with A's (a RAN reused across sites). While on F, the site, its RAN, the received control channel and the call's voice clock stay as the follow left them; the receiver is back on A's control channel within a second after the hangtime, not before it, B's call is never followed, and A stays this site. The carrier dropping from F is the control. `ENGINE_P25_POLICY_STORE_GUARD` (`test_trunk_receive_release_due_nxdn_foreign_control`) pins the release check itself: not within the hangtime, not for a marker older than the call's last voice, not for a call on this site's own control channel, not while the call's data is still heard, never for P25 or DMR. |

### Synthetic DMR signals

`ctest --preset dev-debug -L dmr-synth --output-on-failure` runs the `DMR_SYNTH_*` cases (issue #729). Each one runs
the helper `dsd-neo_test_dmr_synth_gen` (`tests/protocol/dmr/dmr_synth.c`, not itself a test; its options are in the
comment at the top of the file), decodes the WAV it writes with `dsd-neo -o null -fs -i <wav> --frame-log <log> -Z`
and the case's key, and compares the result in `tests/protocol/dmr/dmr_synth_check.cmake`. The decoder output stays
in `build/<preset>/tests/dmr_synth/<case>/`.

The generator's `-o` and `-e` options take new filenames in its working directory. Directory separators, `..`
and `:` are rejected, and existing files (including symlinks) are never replaced. Run it in the intended output
directory; the CTest runner and I/Q fixture builder create a fresh directory for each run. `DMR_SYNTH_OUTPUT_PATHS`
checks both output options against traversal, absolute paths, Windows drive/stream paths and existing files.
Rejected paths must also leave nonexistent destinations absent, including paths into existing subdirectories;
ordinary filenames with spaces, leading dots and multiple extensions remain valid.

The CodeQL 2.27.2 `cpp/path-injection` reports
[#2779](https://github.com/arancormonk/dsd-neo/security/code-scanning/2779) and
[#2780](https://github.com/arancormonk/dsd-neo/security/code-scanning/2780) are false positives for these two options.
The query treats the outer `open_output()` call as the file-access sink without accounting for its filename checks.
Those checks run before the actual open, and exclusive creation prevents following existing or dangling symlinks.
The alerts are handled individually with the `DMR_SYNTH_OUTPUT_PATHS` evidence; the query remains enabled.

What the generator models: a DMR repeater (BS) outbound channel at 48 kHz as 4FSK discriminator audio through ETSI TS
102 361-1's square root raised cosine (alpha 0.2), whose receive half is the decoder's DMR filter, with white Gaussian
noise and an optional symbol-clock offset. Until issue #834 it wrote the whole raised cosine, which suited the decoder's
old wide low-pass; through the matched root raised cosine that pulse carries inter-symbol interference, and
`DMR_SYNTH_RC4_BURST_LOSS` read one unprotected bit wrong. `--pulse rc` still writes the raised cosine, whose audio at
each symbol centre is that symbol's level: the I/Q fixture builder and `tools/scan_quiet_reception.py` read the symbols
back that way and shape them themselves. The channel carries CACH/TACT, voice superframes (voice sync, EMB, embedded
LC), voice LC, PI, terminator and idle bursts with their FEC built through the project's decoders, AMBE+2 voice from
mbelib-neo's encoder, DMRA AES-256, AES-128 and RC4 voice with the per-superframe MI advance and late-entry MI
fragments, and faults placed on a named burst: a lost burst (the redundant-carrier copy that ends the BS frame loop
exactly there), CACH and sync noise, a wrong colour code, a TACT miscorrected to the other slot, corrupted late-entry
fragments, and voice superframes lost after the headers. It can also change the colour code from a given voice
superframe on, with no new header (`--cc-change`), and start the voice at another point of its waveform (`--voice-t0`),
so separately generated calls carry different audio. Output is deterministic for a given seed.
With `--slc SLCO:CODE` every CACH carries a C_SYS_PARMS (2) or P_SYS_PARMS (3) short LC with that system code, its
CRC-8, Hamming(17,12,3) rows, column parity and interleave written in the generator, and with `--ras` the voice LC
headers, PI headers and terminators carry the RAS signature (BPTC reserved bits set, the codeword whole, the check
keyed so the standard one fails); `ENGINE_SIGNAL_SEARCH_DMR_CAPMAX_RIG` uses both.
With `--ms` it writes one MS transmission instead (issue #834): the MS sourced voice and data syncs, no CACH, and slot
1's bursts alone, 27.5 ms on every 60 ms, with the audio at 0 between them. `DMR_SYNTH_MS_CLEAR_VOICE` decodes it
through the MS path and checks all 49 bits of every frame. The hunt re-acquires each voice superframe on its burst A,
and its crossing loop left the grid one or two samples off that sync, which bursts B to F then kept: 21 of the 540
frames came out with an unprotected bit wrong (an inner symbol read as outer), which the continuous BS channel, whose
loop places the grid on every burst's sync (the sync anchor), never did. The MS path now places the grid on each
burst A's sync the same way (`docs/code_map.md`, sync anchor). The checker places an MS frame by the one `VC*` line
the MS path prints per superframe, then VC1 to VC6 three frames at a time; the superframe's first decoded burst is the
one of A to C whose expected frames it matches, since the voice gate holds the bursts before the colour code repeats
(burst A, and B too unless exactly one header decoded).
Under `-Z` (which every case passes) a held burst prints as received after a line marked `(held)` (discussion #958).
The checker places the decoded bursts as before, then matches each held burst by content to the transmitted burst it
is, on the slot and VC its line names: a superframe whose transmitted frames, from the first its mark names, are the
ones printed, preferring the first that no earlier held burst took and no decoded frame was placed in. It never places
a held burst by sequence: a burst held before the polarity is proven is noise, matches none, and moves no slot's
placement. After a held MS burst the next burst is the one after it on a content tie, and no decoded frame position
may be claimed twice. A held burst counts toward no decoded total or drop-out check; a decoded frame in a burst
printed held fails, as does a burst with more than three frames, a held mark on a DMR voice line in a form the decoder
does not print (checked on the line as printed), a held AMBE line that is not one whole record, or held lines of both
forms (BS slot lights and MS) in one run, or of the other form than `HELD_FORM` (`bs` or `ms`) names. With `HELD` (the held bursts in order as `slot:superframe:vc`, or `slot:superframe:vc:F` for
an MS burst A read back from frame F on) exactly those bursts must be held, each matching a transmitted burst and
printing the frames its mark names; `BEFORE_HELD_REGEX` must match a line strictly before the first held burst's.
`DMR_SYNTH_RC4_HELD_PAYLOAD` and `DMR_SYNTH_RC4_MS_HELD_PAYLOAD` (an RC4 call with a PI header, BS and MS) hold all
three frames of VC1 and VC2 of slot 1's first superframe, after the PI line with the call's MI; the `_NO_KEY` runs
decode without the key, so `MATCH transmitted` checks every decoded frame against the ciphertext.
`DMR_SYNTH_AES128_BOTH_SLOTS` holds VC1 and VC2 of each slot's first superframe, and
`DMR_SYNTH_INVERTED_BOTH_SLOTS` holds noise on both slots before the polarity is proven. `DMR_SYNTH_CHECK_PARSER`
(`tests/protocol/dmr/dmr_synth_check_parser.cmake`) runs the checker on decoder text it writes (`DEC_STDERR`,
`EXPECTATION`) and pins those rules, each with a case that must fail. What the checker does not prove: the order of
decoded bursts relative to held ones beyond `HELD`'s own order, and decoded placement after a run of unseen bursts
stays content-based (an MS superframe's first decoded burst is the one of A to C it matches, whatever its line says).
`DMR_SYNTH_MS_TAIL` (`tests/protocol/dmr/dmr_ms_tail_check.py`, issue #834) cuts an MS call without a terminator at
each burst of its last superframes, adds discriminator noise and decodes with per-call recordings and the recording
journal: the only recording published is the call's, under colour code 2, talkgroup 100 and source 1001. Before the MS
path took its EMB colour code through the colour-code gate, a noise EMB that QR(16,7,6) decoded named a random colour
code, which ended the call and published the noise as `DMR_CC_<n>__TGT_0_SRC_0`.

`DMR_SYNTH_STREAM_BREAK` (`tests/protocol/dmr/dmr_stream_break_check.py`, issue #1176) reads the generator's dibits back
(`--pulse rc`) and joins two systems' calls into symbol captures. Looped with `-~`, a capture starts over in the middle of
the second system's calls: a break in the stream, as a retune leaves one. The pass after it must decode exactly what the
first pass decoded from a cold start, frame for frame and call for call, with the two systems' bursts on one 144-symbol
grid or two, in either slot order, under one colour code or two, on the BS and the MS reader. A splice with no break in
the other slot order may put only the first burst on the wrong slot, and a call on slot 2 after the loop ended under slot 1's
must be heard with either slot preferred (`-z`, peak of the static WAV). It does not show what a tuner's landing does to the
symbols around the break.

`DMR_SYNTH_RECEIVE_NAMES` (`tests/protocol/dmr/dmr_receive_names_check.py`, issue #637) decodes three repeaters that
share one frequency and differ only by colour code, named with `--dcc-name`: three calls with silence between them,
the same calls back to back, and one call whose colour code changes twice. Every call must carry its own name, and each
per-call recording must hold its own audio (normalised correlation with the expected audio; for a colour-code piece
after the first, its frame-by-frame loudness, since the bursts the voice gate holds at the change change the vocoder's
synthesis after them).

`DMR_SYNTH_BP_KEY` (`tests/protocol/dmr/dmr_bp_key_check.py`) uses the generator's Basic Privacy (`--alg bp
--bp-key N`: the LC's privacy bit under FID 0x10, no PI header, the project's Basic Privacy keystream) and its
`--no-hdr` (no voice LC header: the call is named only by its embedded LC). An RC4 call on talkgroup 123 ends, then a
Basic Privacy call on talkgroup 456 starts on a colour code `--dcc-allow 2` refuses and changes to 2 after its first
superframe, so its first frames are not admitted and come before its LC. Its own key decrypts it (its frames carry the
plaintext, and play), no key mutes it, and a key for the ended call's talkgroup is not its key: it stays muted, where
the frames before its LC once loaded that key and the call then played, decrypted with it. The same case decodes two
Basic Privacy calls under one key, once on both slots (talkgroups 123 and 124) and once back to back on slot 1
(123, then 456, joined on the generator's burst grid so the carrier never drops), with a key for talkgroup 123 only:
the call whose talkgroup has no key is muted and never recorded, where the key loaded for 123 once decrypted it
too. With `-b` and no keys file, every call of both signals decrypts.

The expectation file gives, for every transmitted voice frame, the 49 bits a correct decoder prints: the plaintext
(for an encrypted call the plaintext that decrypts from the ciphertext actually sent, whose four late-entry bits carry
the fragment nibble), and then the bits transmitted (the ciphertext of an encrypted call, the plaintext of a clear
one). The MI/IV LFSRs, the late-entry layout and the RC4 keystream are written independently in the
generator, so a decoder and generator cannot share a wrong LFSR; only the AES block primitive and the FEC decoders
used to search parity are the project's. The checker places each decoded frame by the voice burst header printed
before it and the per-slot burst sequence, re-anchoring by content after an unseen gap, and names every mismatch by
case, slot, superframe, VC and frame with the expected and decoded value.

What it does not prove: the channel is ideal apart from noise and clock offset (no fading, multipath, frequency offset,
deviation error or receiver filtering), the signal comes in as discriminator audio rather than I/Q, and the MS path is
covered only for a clear voice call. A pass shows the decoder agrees with an independent model of the standard, not with
a real radio; `tools/replay_ab.sh` on real captures remains the evidence for decode quality.

| Case | What it pins |
| --- | --- |
| `DMR_SYNTH_CLEAR_VOICE` | A clear call decodes exactly, at most the two bursts the voice gate skips at call start missing. |
| `DMR_SYNTH_MS_CLEAR_VOICE` | An MS transmission (`--ms`) decodes through the MS path: every frame but the bursts the voice gate skips at call start, exactly. |
| `DMR_SYNTH_MS_TAIL` | An MS call cut inside a superframe and followed by noise publishes one recording, the call's, under its own colour code and identity. |
| `DMR_SYNTH_AES256_CALL_START`, `DMR_SYNTH_AES128_BOTH_SLOTS` | Every decoded frame of an encrypted call decrypts right from superframe 0 on, on one or both slots. |
| `DMR_SYNTH_AES256_BURST_LOSS`, `DMR_SYNTH_RC4_BURST_LOSS` | One burst lost at slot 1 superframe 10 VC3: every later frame decrypts right, and every frame from the next superframe's first opened burst on is decoded. |
| `DMR_SYNTH_AES256_LOSS_NO_LE` | The same with every later late-entry MI undecodable, so the MI chain has to survive on its own. |
| `DMR_SYNTH_SLOT_FLIP` | A TACT miscorrected to the other slot mid-call costs at most the flipped burst: no frame after it is muted or garbled on either slot. |
| `DMR_SYNTH_FIRST_TACT_CLEAR`, `_AES256`, `_STAGGERED` | The first burst A's TACT miscorrected to the other slot costs the call nothing: the data bursts before it name its slot. |
| `DMR_SYNTH_COLD_FIRST_TACT`, `DMR_SYNTH_COLD_SECOND_TACT` | With nothing received before two aligned calls, one miscorrected burst A costs no more than the voice gate opening a burst later. |
| `DMR_SYNTH_WRONG_IDLES_CLEAN_TACT` | Two miscorrected idles before a call do not override its first burst's clean TACT. |
| `DMR_SYNTH_PI_TACT`, `DMR_SYNTH_TERMINATOR_TACT` | A PI header or terminator inside the other slot's call, its TACT miscorrected, stays its own slot's. |
| `DMR_SYNTH_STREAM_BREAK` | After a break in the stream under a call, or another system taking the frequency over, nothing of the left call decides how the next one decodes, on the BS and the MS reader. |
| `DMR_SYNTH_DRIFT_20PPM`, `DMR_SYNTH_DRIFT_M20PPM` | A 20 s dual-slot clear call at +/-20 ppm and 25 dB SNR: at least 95% of each slot's frames decoded, fewer than 100 AMBE corrections in all, and no BS loop drop-out before the end. |
| `DMR_SYNTH_PI_FIRST_SUPERFRAME_LOST` | PI header decoded, first superframe faded out: frames may be muted until the MI is known again, never decrypted with a wrong one. |
| `DMR_SYNTH_RC4_HELD_PAYLOAD`, `DMR_SYNTH_RC4_MS_HELD_PAYLOAD` (and `_NO_KEY`) | Under `-Z` the bursts held at an encrypted call's start (VC1 and VC2 of the first superframe, BS and MS) print as received, after the PI line with its MI; the frames decoded after them are the plaintext with the key and the ciphertext without it. |
| `DMR_SYNTH_CHECK_PARSER` | The checker matches a partly read-back held MS burst A by its mark and refuses misprinted held bursts. |
| `DMR_SYNTH_INVERTED_VOICE`, `DMR_SYNTH_INVERTED_AES256`, `DMR_SYNTH_INVERTED_BOTH_SLOTS` | The discriminator audio at the other polarity (`--invert`) and no `-xr`: the decoder proves the polarity from the bursts, and every frame it decodes after that is right. |

The same generator writes the I/Q fixture `dmr_voice_synth` (a clear call on slot 1, colour code 2, slot 2 idle),
which the DMR voice, MBE capture, voice-chain and float-output cases replay: `tools/build_iq_fixtures.py
--dmr-synth-gen build/dev-debug/tests/dsd-neo_test_dmr_synth_gen` regenerates it with the other fixtures (without the
option the script skips it). Its outer symbols sit at the standard's +/-1944 Hz: the script maps the generator's known
+/-3 level to it, with no mean removed, and measures the +3 and -3 symbols of the written baseband separately, refusing
a synthesis with either more than 3 % off (a 99.5th-percentile deviation once put them near 1300 Hz, and removing the
audio's mean put them at 1880 Hz and -2008 Hz). Its bytes follow mbelib-neo's AMBE encoder: the committed ones are
2.6.8's, so an mbelib bump that changes the encoder fails `--verify --dmr-synth-gen` until the fixture is regenerated.

The generator's voice is a vowel-like buzz, not speech: the harmonics of a pitch gliding between 80 and 160 Hz, weighted
by three formants, under a 3 Hz envelope that never pauses. Until issue #518 (B21) each harmonic's phase was the pitch
times the time rather than its integral, so the frequencies swung wider as the call went on (by 4 s the pitch track
jumped between 70 and 270 Hz and some frames sounded like noise), and the source peaked at +8 dBFS, past the encoder's
nominal full scale, so the fixture decoded at -13.27 dBFS P.56 at `-g 1` with its peaks held at -1 dBFS. The phase is
now the integral and the source peaks near -6 dBFS. `DMR_SYNTH_VOICE_SOURCE` (`--voice-selftest`) checks over the first
60 s that every harmonic's frequency stays within 0.1% of h times the pitch contour (the old phase was off by up to
9300%) and that no sample passes -3 dBFS (it read +8.17). `DECODE_IQ_SPEECH_LEVEL_DMR_SYNTH_FIXED` holds the
regenerated fixture at -27.08 dBFS P.56 at `-g 1` (+/-1 dB; peaks -7.5 dBFS). The DMR voice, MBE capture, voice-chain,
float-output, receive-policy and Airspy cases decode the regenerated call unchanged: 52 voice bursts, the same routing,
WAV and sample counts.

The two sigidwiki DMR fixtures, `dmr_voice` and `dmr_t3_cc`, are control channels received at inverted polarity;
before issue #729 `-fs` read their data bursts as voice, and the old voice cases pinned that. `DECODE_IQ_DMR_T3_CC` and
`DECODE_IQ_DMR_POLARITY_AUTO` now pin what they are: CSBK and idle bursts on colour code 1, found at the polarity the
decoder proves, with no voice burst decoded.

`dmr_bs_weak` (504 kB) takes the same generator's call (5 s, `--seed 7`) as symbols rather than as its discriminator
audio: the generator's raised-cosine pulse is not the standard's, and a receive filter is matched to the standard's.
The script reads the levels at the symbol centres, sends them through ETSI TS 102 361-1's square root raised cosine
(roll-off 0.2, eight symbols either side, unity DC gain, outer +/-1944 Hz) as `tools/scan_quiet_reception.py`'s DMR BS
row does, and adds complex Gaussian noise at 8 dB S/N inside 12.5 kHz (seed 7). `DECODE_IQ_DMR_BS_WEAK` (`-fs`) and
`_AUTO` (`-fa`) need at least 146 lines printing `Color Code=02 |`, each a burst whose slot type or EMB decoded, of
about 160. Until issue #834 the DMR matched filter was a low-pass flat to 3 kHz rather than the receive half of that
pulse, and 132 decoded under `-fs` and 134 under `-fa`; behind the root raised cosine, 156 and 158.

### MBE capture checks (issue #661)

`DECODE_IQ_MBE_CAPTURE_*` (CTest labels `iq-decode` and `mbe-capture`) replay a voice fixture with
`-d <dir>/caps`, given without a trailing separator, through `tests/iq_mbe_capture_check.cmake`. Like the decode
runner it requires exit code 0, the decode regex and no sanitizer report first, so a run that never decoded cannot
pass a check for missing files. Then every file in `caps/` must carry its extension's 4-byte header and hold whole
records, at least one (a capture is created by its first frame), nothing named `caps*` may sit beside the folder,
and each case pins a file count or minimum frame count. Frame counts are lower bounds, because what a replay
captures is fixed for one build, not across builds. The AUTO cases (`-fa`) assert only what holds whatever the hunt's
phase: every file is well formed, and YSF is captured at all. The runner removes its work folder, failing or not.

Name collisions are pinned with GNU ld `--wrap` in `CORE_MBE_OUT_COLLISION`: `dsd_nonce_u16()` and
`dsd_decode_time()` return fixed values, so the test knows in advance the capture name and the per-call WAV final
name the code will try, creates a file there, and checks that it keeps its bytes while the recording lands under the
next number. `YSF_MBE_CAPTURE` compiles `test_ysf_dch_decode.c` again with `DSD_YSF_TEST_REAL_VOCODER`, linking the
real vocoder in place of the `processMbeFrame` stub, so the V/D1 and full-rate frames YSF hands the borrowed NXDN and
P25 Phase 1 decoders reach the capture writer.

### rdio-scanner export of digital calls with no talkgroup (issue #888)

`DECODE_IQ_M17_RDIO_DIRWATCH_UNKNOWN_TG` (CTest label `iq-decode`, radio builds with Codec2) runs the real binary three
times through `tests/rdio_dirwatch_check.cmake`, each with `-P -7 <dir>/calls --wav-journal <dir>/journal.jsonl
--rdio-mode dirwatch --rdio-system-id 48`, on the synthetic M17 call `m17` (851.375 MHz), which names its parties by
callsign alone (no talkgroup number). Every leg must exit 0, print the decode regex, report no sanitizer error, and
leave at least one recording, no `TEMP_` file, and one journal `publish` line a recording, not failed, naming a file in
the folder, with the `target` the script is given (`-DTARGET=BROADCAST`; empty by default): the number is the export's
alone. Each leg runs with `DSD_NEO_CONFIG` unset (`cmake -E env --unset`), so it neither loads a developer's config nor
autosaves its options into it. Then it reads the finalized WAV/JSON pairs:

| Leg | Input | What each recording's sidecar must hold |
| --- | --- | --- |
| `rf` | `--iq-replay m17.iq.json -6 raw.wav` (the replay's discriminator audio is saved for the next legs) | talkgroup `851375` (the frequency in kHz), tag `M17 CAN 7 851.3750 MHz`, `freq` 851375000 and a `freqList` naming it, system 48, `short_name` `M17_CAN_7`, not emergency, not encrypted |
| `audio` | `-i raw.wav --rdio-unknown-talkgroup 4242`, an audio input with no frequency | talkgroup `4242`, tag `M17 CAN 7` (no MHz), `freq` 0 and no `freqList`, system 48, `short_name` `M17_CAN_7` |
| `audio_off` | `-i raw.wav` with no `--rdio-unknown-talkgroup` | no sidecar at all; the "not exported" line logged exactly once, and no "skipped" or "export failed" line |

`DECODE_IQ_M17_RDIO_DIRWATCH_BY_FREQUENCY` (same label and conditions) runs the same three legs on the same call with
`--rdio-system-by-frequency` added to every leg through `-DMODE` (issue #931). The `rf` leg's sidecars hold system
`851375` (the replay's frequency in kHz) and `short_name` `System 851375`, the rest as above; the `audio` leg, which
knows no frequency, keeps system 48 and `short_name` `M17_CAN_7`; `audio_off` is unchanged.

`DECODE_IQ_YSF_RDIO_DIRWATCH_UNKNOWN_TG` runs the same three legs on the synthetic YSF call `ysf_synth`, which names no
target or source and has no terminator (the capture ends first), with `-DNO_FALLBACK=ON`: a YSF call takes the
fallback only once it has ended on a decoded terminator, so every leg leaves its recordings with no sidecar and logs
the "did not end on its own terminator" line exactly once.

The canonical paths are pinned in unit tests: `CORE_CALL_ALERT_HISTORY` through the real observation, render and commit
rotation, its close a stub (`test_m17_rdio_export_by_address_width`: an M17 destination at `UINT32_MAX` is the talkgroup
as decoded, one above it and the broadcast address take the kHz number and the `M17 CAN 3 433.4750 MHz` label, a source
above it lists no radio), and `CORE_WAV_JOURNAL` through the real close and export
(`test_rdio_system_by_frequency_in_one_session`, issue #931: in one session, with `--rdio-mode both` and one stand-in
API server per call, a numbered DMR talkgroup 1 call on 154.4375 MHz and one on 456.9500 MHz go to systems `154437` and
`456950` named `System <kHz>`, each upload's form `system` part and meta part naming its sidecar's system, the first
call still on its own carrier although the `-Y` hop's tune was written and rendered before it closed; the label, the
file name less its random field and the journal's `system` match the same session with the option off, where both go to
system 48; `test_tetra_first_call_leaves_unowned_audio`: a TETRA anonymous call is exported under the fallback once
signalling proves the carrier, and the speech before it is not; `test_playback_unnumbered_call_export`: a played
SDRTrunk call with no talkgroup, on a receiver tuned to 452.3125 MHz with colour code 3, is exported under
`--rdio-unknown-talkgroup` at its first frame's second, labelled `DMR`, with `freq` 0 and no `freqList`, and is kept
local without the option;
`test_playback_records_play_as_one_call`: a file of two records makes one history row, named by the identity the row
ends with and filed at the first frame of the last call the call-state layer opened, and, not being in SDRTrunk's own
shape, no recording at all (no WAV, no temp file, nothing published), with the run's one line said;
`test_playback_stream_off_record_stays_local`: a stream=off radio's record before an unrestricted one's is not recorded
or exported with it, and the unrestricted record alone is exported;
`test_playback_new_call_without_time_takes_the_decode_clock`: a second call with no frame `time` takes no stamp of the
first call's;
`test_tetra_first_call_conceals_nothing_before_it`: a TETRA call admitted on a half slot after earlier speech conceals
nothing from that speech; `test_tetra_first_call_starts_the_high_pass_over`: with the digital high-pass on, the call's
recording after five bursts of speech no call owned is sample for sample the one it makes with none before it;
`test_playback_malformed_frames_play_nothing`: a short or long `hex` of hex digits, and an 18-digit frame in a P25
Phase 1 export, play and record nothing while the file's good frames are recorded, and an empty or non-hex `hex`
leaves the file out of SDRTrunk's shape, so nothing of it is recorded;
`test_playback_file_shape_decides_its_recording`: a file is checked against SDRTrunk's writer before it plays. A
`from`, `to` or `encrypted` after the frames, two records (one of frames alone, or the first with its frames before
its protocol), a `metadata` object (with or without frames of its own), an escaped key (`"\u0074o"`), an unclosed
record, an outer array, `"to":[]` and a frame with no `hex` leave no WAV, no temp file (counted apart from the WAVs:
a `TEMP_` name has no extension) and nothing published, the run's one line said; a file in SDRTrunk's own order is
exported, a Stop part-way included (the Stop is the log tap setting the exit flag at a 17-digit frame's warning, so it
lands after three frames); a zero-padded source (`"00000005678"`) is radio 5678, whose `stream=off` row keeps the
recording local; a `to` the reader cannot read (`Q:77`), and a roaming source (`ROAM 5678(...)`) to an ISSI
talkgroup, are recorded but get no fallback talkgroup (no sidecar), and a roaming source to talkgroup 1234 is exported
under 1234; an SDRTrunk patch group's `to` (`P:1234`, `P:1234 [5001, 5002]`) is talkgroup 1234, whose `stream=off` row
keeps the recording local; an escaped `from` (`"56\u00378"`, its radio `stream=off`) or `to`, an escape JSON has not
(`\q`), a short `\u` escape or bytes that are not UTF-8 in `system` or `site`, a `version` with a `site` after the
frames, no `version` with a `system` before them, a bare `02`, a negative `version`, `time` or key id (`-2`, `-5`,
`-1`, `-0`), a `version` or key id past 16 bits (65536), an algorithm past 8 bits (256), a `time` past a Java `long`,
a tagged frame in a record with no `version` (the `site` after `frames`, or no location at all), and an NXDN tag
written with an escape that names a SACCH place (`SACCH \u0031`, `\u0053ACCH 1`, `SACCH \t1`) leave nothing
recorded, while every JSON escape and UTF-8 text in `system` and `site`, and `version` 65535, is exported. A case
installs its policy rows by flags (`played_policy`), so a talkgroup-0 row is installed too: a `stream=off`
talkgroup 0 record alone is recorded and not exported, as is the two-record file;
`test_playback_unread_ids_say_they_stay_local`: a played call with an unreadable `to` (`Q:77`), and one from a roaming
source to an ISSI talkgroup (no ID and no text on the row, so the run-end early close does not allow the fallback),
are recorded, kept local, and the run's one line says so; `-r unread.mbe next.mbe` with the roaming call first says it
at the file boundary, where the event layer drops its row and rotates the recording unexported, with no sidecar,
while the next call's is exported under 1234 (`playback_unread_ids_then_a_call()`);
`test_playback_sdrtrunk_written_files_record`: calls printed as Jackson's pretty printer prints SDRTrunk's (DMR, P25
Phase 1 and 2, NXDN with `tag`, NXDN with a free-text `tag` holding an escape (`UN\u004bNOWN`, and naming no SACCH
place: `SACCH UN\u004bNOWN`, `SACCH \u0035`, `SACCH \"1\"`), DMR with `SACCH \u0031`, the writer before
2025-11 with `system` and `site` after `frames`, CRLF line ends, a value with escaped quotes) are recorded whole and
exported under 1234 from 5678;
`test_playback_empty_file_leaves_the_next_recording`: `-r empty.mbe normal.mbe` (an empty array, or a call of no
frames from an unread source) records and exports the second file's call;
`test_empty_segment_discard_checks_the_removal`: an empty recording whose removal fails (a read-only folder, skipped
where that does not stop a removal; then a read-only folder and a recording made unreadable by the discard seam,
`dsd_wav_test_set_discard_hook()`, after the close read its size; the leg fails when the hook never ran or could not
set the modes, and is skipped only when it set them and a mode-0000 file can still be read) is left with one warning
and an `error` of kind `discard` naming it, no `discard`;
`test_playback_next_file_takes_no_earlier_stamp`: an export of a protocol the reader does not play fails and stages
nothing, not even its frame's `time`, and the next file's unstamped call is filed on the decode clock, in the journal and
the file name; `test_playback_seeded_stamp_is_not_the_calls`: a stamp seeded on the staged row before an unstamped
export is not its call's (the reader's staged-stamp clear, which the unplayable export no longer reaches);
`test_playback_silent_files_leave_the_next_recording`: a nonstandard export and one from an unread source, each of
frames withheld (encrypted, no key: they play and record no audio), then a normal export, whose recording is whole and
exported; `test_playback_file_with_no_voice_files_no_call` (issue #1037 part 2): a good export, then a file with no
frame the reader plays (no frames, of the same or another talkgroup; malformed frames only; a protocol the reader does
not play; a raw cookie or part frame) or a good one stopped in its check pass, played one at a time through
`dsd_mbe_play_files()`: the second leaves the recording handle, its frames (`wav_segment_info()`), the call's epoch and
its pending row as they were, and the run ends with one row and one recording, the first file's;
`test_playback_record_order_and_stamps`: a metadata-only record before or after a stamped one files the row at the
right record's time; `test_playback_unrecorded_warning_waits_for_a_played_file`: the once-a-run shape warning names a
file that played, not an unplayable one before it;
`test_playback_long_export_plays_once`: an export with more than 1 MiB of text before its last frames is one recording
of all its frames, exported once, and an export over `DSD_SDRTRUNK_JSON_MAX_BYTES` (written sparse) is refused with one
log line and records nothing). `CORE_MBE_FILE_IO` `test_sdrtrunk_json_words_in_values_are_not_keys` reads keys only in
key position: `time`, `protocol` and `to` inside a quoted value, escaped quotes included, change nothing.
`CORE_MBE_FILE_IO` `test_sdrtrunk_json_lost_frame_keeps_the_keystream_place` plays encrypted P25 Phase 1 (v1 and v2),
P25 Phase 2 and DMR RC4 calls of four frames whole and with the second malformed (no hex digits, an array, an object
holding a `hex` of its own), each pass on a state of its own on the heap, and compares the MBE capture records: the
frames after the lost one are byte for byte those of the same frames in the whole call (so each took its own keystream
bits), and NXDN's published DES-OFB vectors with one frame lost still decrypt to their tone;
`test_sdrtrunk_json_dmr_aes_incomplete_late_entry_mi` builds a superframe whose frames carry a chosen MI's
late-entry fragments (an MI whose first Golay word is all zero), played as AES and with a forced RC4 algorithm, and
checks the MI is taken from the whole superframe and not when that word's six frames are lost;
`test_sdrtrunk_json_stop_during_the_read` plays a 3 MiB export, written with `dsd_test_mkstemp()` in the test temp
folder and removed after with `dsd_remove_file()`, on `sdrtrunk_run_open()`'s heap fixtures, and raises Stop from the
read hook (`dsd_sdrtrunk_test_set_read_hook()`) after the first MiB, before the reader looks at the flag: the reader
reads exactly that MiB and the processed-input marker stays clear. `test_sdrtrunk_json_stop_during_the_shape_check`
raises it from the shape poll hook past the check's start, on a small export the read takes whole: the reader returns
before it touches the call, so an earlier call on the slot is still active with its epoch.
`test_sdrtrunk_json_check_pass_stops` raises it from the check hook (`dsd_sdrtrunk_test_set_check_hook()`) at the
eligible frame and at the end of a text with none: STOPPED, nothing changed, and a playlist of a missing file and such
a file fails once. `test_sdrtrunk_json_stop_in_a_long_span` plays a call with
a 2 MiB `system` of six-byte `\u00e9` escapes and 2 MiB of white space after it through the shape check's poll seam
(`dsd_sdrtrunk_test_set_shape_poll_hook()`, `src/core/file/sdrtrunk_test_support.h`): no two looks at the exit flag are
more than a MiB apart, and a Stop the seam raises in the white space after the record leaves the earlier call active.
`test_sdrtrunk_json_playlist_stop_during_the_shape_check` plays `-r first.mbe next.mbe` through `playMbeFiles()` (the
same long call as `next.mbe`): a Stop raised in `next.mbe`'s check leaves `first.mbe`'s call active with no committed
row, and the speech decoder as `first.mbe` alone leaves it; with no Stop, `next.mbe` ends it and its row commits.
`test_sdrtrunk_json_refused_file_leaves_the_earlier_call` reads a sparse export one byte over
`DSD_SDRTRUNK_JSON_MAX_BYTES`: the reader refuses it and the earlier call on the slot is still active, its row not
committed, and the borrowed stream is still open.
Live status in playback (issue #1093): `CORE_MBE_PLAYLIST` plays files through `dsd_mbe_play_files()` with a telemetry
hook that reads each publication through the shared call view (`dsd_app_slot_call_view()`), as the frontends do, and a
control pump that counts the frames played, so a case states after which frame each publication went out and what it
showed. `dsd_mbe_playlist_test_set_clock()` replaces the clock the playlist publishes and paces by, and its sleep: the
pacing cases measure the scripted clock and wait for nothing. A sound device is not paced on the backend named "null", so those cases
ask `dsd_audio_backend_name()` what to expect.

The outcome of a played file (issue #1037 part 2): `CORE_MBE_FILE_IO` `test_mbe_file_read_record_tells_the_ends_apart`
reads records whole, at the end and cut short on `tmpfile()`, and, where glibc's `fopencookie()` is there
(`DSD_TEST_STREAM_FAULTS`), from streams that fail at a chosen offset (a read error at once, after a whole record, after
a whole record and part of one: an error, never a short record), and prints `CORE_MBE_FILE_IO: direct read-error rows
ran (3)` (or `... not built in this configuration`); `test_playback_file_outcomes` plays each kind of file through
the checked opener and `dsd_mbe_play_files()` (its status, its failure count, frames in the frame log, the run's file
left as the earlier one's after each file that does not commit) and `openMbeInFile()` with the exit flag left set;
`test_sdrtrunk_json_member_golden` gives the check pass and the walk independent expectations (outcome, the first
played frame's `hex` offset and protocol, frames) over each member kind where its guard holds and where it does not,
protocol recognition and inheritance across records, which `hex` plays first, nested, escaped and NUL-cut text;
`test_playback_unplayable_file_changes_nothing` plays `first.mbe` alone and then followed by each file with nothing to
play (frame log and MBE capture on, the voice chain observed): the frame log, captures, call, pending row, speech
decoder, file type, protocol, payload and key fields and the chain's frames are the same, and each such file and each
Stop before a commit leaves the processed-input marker clear; `test_sdrtrunk_json_stop_after_the_commit` pins the
documented limit (a Stop raised by the malformed-frame warning ahead of the first good frame: STOPPED, no frame, the
earlier call ended); `test_sdrtrunk_json_lost_frame_at_zero` repeats the lost-frame comparison with the lost frame
first (P25 Phase 1 v1 and v2, DMR RC4, NXDN DES-OFB, DMR AES-128); `test_sdrtrunk_json_capture_waits_for_a_later_protocols_frame`
plays a two-record export whose first protocol has no frame: one capture, the later protocol's.
`CORE_SDRTRUNK_PROVOICE_YSF` plays SDRTrunk's ProVoice and YSF exports: golden frames made by SDRTrunk's own classes
from the symbols of the `provoice` and `ysf` fixtures, and V/D mode 1 and full-rate voice from its test vectors, each
checked against the parameters JMBE corrects it to and, for the fixtures, the live decode (the comments beside the
tables say how each was made); muted calls and groups counted on the speaker, `-w`, `-P` and `-d` one at a time, with
loaded keys and forced algorithms changing no sample or record; which vectors mute (7 and 8 bits off the clear field,
malformed ones, and the whole export of the clear `provoice` fixture with its 18 vectors, every frame of which plays);
that other content in the muted frames changes no sample after them, damaged frames included (each run seeds
mbelib-neo's comfort noise, `mbe_setThreadRngSeed()`), and that speech after a mute, or after a YSF call's change of
rate, is sample for sample a new file's (`expect_tail()`: the last eight frames, at a fixed gain, with the high-pass
on and the noise seeded at every frame); that a `-d` capture of either replays the samples heard; a missing target
against the talkgroup and radio lists on every output; the identity and history line of each; what a frontend is shown
meanwhile and the 20 ms each frame takes, heard, muted or lost, on the playlist's test clock, with the real command
drain while the first frames are lost and a frontend that attaches later; and the refused files, among them
every kind of file that names either protocol outside SDRTrunk's shape: no frame, capture, row, readiness call,
publication or wait, the earlier call untouched. Capture folders are compared by the sorted sums of their files, since
the names are random and a folder's order is the platform's.
`ENGINE_EXIT_AUTOSAVE`
plays playlists through the engine (exit code, autosave, frames in a frame log, the log tap's diagnostic naming its file
in the same line); where
the opener can be wrapped (`dsd_neo_test_wrap_condition()` and glibc's `fopencookie()`), `--wrap
dsd_fopen_existing_regular_file` serves the playback file from a stream that fails at a chosen offset (the cookie, the
first record, after one record, after one and a part, the JSON rewind, a chunk read, the over-cap read after exactly
64 MiB) or fails the open, each with the exit flag clear (a failure) and set as it fails (a Stop), alone and before a
good file, and a failure whose own log line raises Stop; and, with `--wrap realloc` and `--wrap free` too, a Stop raised
during a call that does not fail (`test_playback_stop_classification`: as the first record's read ends at EOF, a
Stop; as an incomplete or unrecognised cookie is read, still a failure; as the over-cap probe returns a byte, a Stop;
as a failed allocation's buffer is freed, still a failure). It prints `ENGINE_EXIT_AUTOSAVE: wrapped read-error rows
ran (38)`, and linux-ci's dev-debug job fails unless both markers are there with their counts. `PLAYBACK_OUTCOME`
(`tests/playback_outcome_check.cmake`) runs the CLI in a fresh folder per case, no config, no sound server: exit codes,
frame-log lines, event-log rows and the named diagnostics of each kind of file and playlist, and `-r` with no file
refused before help, the config and any output.
`test_sdrtrunk_json_wav_honors_talkgroup_policy` also
plays a file in no shape of SDRTrunk's (a record-level `hex`, string `version` and `encrypted`): its static WAV is
written as the policy allows, its per-call WAV gets nothing.
`CORE_WAV_JOURNAL` `test_playback_record_reads_only_its_own_members` plays one-record files whose headers carry members
the reader does not know: `total_frames`, `from_site` and `protocol_name` (names that start with a key's name) leave the
call one call, whose row has its own talkgroup and radio, and a `time` of the record, of a `metadata` object or of
another object's `frames` does not stamp it (each row is filed at its first voice frame's second); none of these
members is SDRTrunk's, so the files get no per-call recording. The number and label
rules themselves are in `RUNTIME_RDIO_EXPORT`, and which closes may give the number in `CORE_WAV_JOURNAL`'s `test_d7_*`
cases. `test_d7_fallback_journal_rdio_flag` expects an API-only upload's sidecar removed only when its upload succeeded,
which needs the loopback stand-in server (`RDIO_CAPTURE`, not on native Windows, where the queued upload fails and keeps
the sidecar).

`RUNTIME_RDIO_EXPORT` checks `--rdio-mode both`'s private upload inputs: short names under the longest public stem
whose temp sidecar (`<stem>.json.tmp.XXXXXX`) fits the test folder's name limit (`pathconf(_PC_NAME_MAX)`, at most 255;
the case is skipped below 64), no copy and no job after a Stop, a Stop at the sidecar's
publication (through `dsd_rdio_set_sidecar_published_observer()`, after the private inputs and before the enqueue)
leaving the job unqueued and its WAV unheld, no private input made for a call a full queue refuses (counted at its
sidecar's publication), and removals that fail (a read-only folder) leaving their files with one log line a run; those
cases first check that a folder turned read-only (`chmod` 0500) really refuses a removal there, and are skipped where it
does not (as root, or on a FAT or CIFS mount whose options fix the permissions). The
failures no real file system gives on demand are simulated by test doubles of the calls, linked in through GNU ld
`--wrap` (`DSD_TEST_WRAP_RDIO_SEAMS`, GCC or Clang builds off macOS and Windows, as the other `--wrap` tests): a hard
link that fails as on a drive with none while the Stop arrives (the copy fallback then ends), a private open that makes
its file and no stream (also with the folder turned read-only right after, so that file's removal fails and is the run's
one log line), a hard link that fails with the folder turned read-only first (the WAV's copy then fails, and the private
sidecar copy already made, which cannot be removed, goes through the same once-a-run warning, not a second line), and a
worker join that reports failure after the worker ended (the queued jobs are released). That last case leaves the upload
worker failed for good, so it runs last in `main()`. `--wrap` reaches only calls the linker resolves into the test: the
callers in `dsd-neo_runtime` and `dsd-neo_platform` must be static libraries (not `BUILD_SHARED_LIBS`), and under
IPO/LTO the wrapped calls can be resolved before the linker sees them. So the doubles and their cases are left out
there, as on macOS and Windows: with a shared runtime or platform library, with `DSD_ENABLE_LTO`, with `-flto` in
`CMAKE_C_FLAGS` or `CMAKE_CXX_FLAGS` (as `CFLAGS`/`CXXFLAGS` set them), and in any configuration whose
`CMAKE_<LANG>_FLAGS_<CONFIG>` carries `-flto` or whose `CMAKE_INTERPROCEDURAL_OPTIMIZATION` or
`CMAKE_INTERPROCEDURAL_OPTIMIZATION_<CONFIG>` is on (generator expressions, so a multi-config build decides per
configuration; the definition and the `--wrap` options follow the same answer). The issue #888 sidecar cases share one
heap ring and options (`rdio_case_hist()`, `rdio_case_opts()`), zeroed for each case, rather than each keeping a static
ring.

`PLATFORM_FILE_COMPAT` checks `dsd_hard_link()` in a folder the test makes (`dsd_test_mkdtemp()`), never the working
folder. Whether that folder's file system takes hard links is asked of the platform: on Windows the volume's
`FILE_SUPPORTS_HARD_LINKS` flag, asked through the wide or the ANSI call as `dsd_hard_link()` picks it
(`dsd_win32_path_wide()`, so the code page 1252 folder with byte `0xE9` is asked as an ANSI path) for the folder's full
path (`GetFullPathName()`: for a relative path `GetVolumePathName()` answers the boot volume), on POSIX a `link()`
between names the probe creates exclusively there, removing only what it made. A link over a taken name must fail with
`EEXIST`, and a missing source with `ENOENT`, only where the volume takes links; where it takes none, a refusal with the
files as they were is enough, as a FAT or exFAT volume can refuse the link before it looks at the name, and a runner
whose policy denies `link()` refuses it with `EPERM` before the source is looked up. Where the Windows volume cannot be
asked (its full path or root does not resolve), the capability is unknown: only what holds either way is checked, that
neither refused link (over a taken name, from a missing source) changes or makes a file. A missing source is linked to an
unused name, so `ENOENT` does not compete with a taken name. Every fixture and probe name is built with
`dsd_test_path_join()`, so under a long `DSD_NEO_TEST_TMPDIR` a name that does not fit fails the case before any file is
touched, and none is cut short to another folder's name.

### Console line starts (issue #1037)

A diagnostic never starts on the end of a half-printed stderr line, and every other byte stays as it was
(`docs/code_map.md`, Platform, console line starts). The checks:

- `RUNTIME_LOG` drives the line state through its test seams (`src/platform/console_line_test_support.h`): a writer
  stand-in that records each write (the separator and the message apart) and can accept fewer bytes, a seeded state,
  and a failing allocation. It covers the three kinds, prints of 1023, 1024, 1025 and 2048 bytes (the 1 KiB stack
  buffer) ending in a newline through `%s`, through `%c`, in another byte and with an empty last conversion, each row
  of the counted write (empty output, failed separator, failed message, a message cut short, all accepted, a dropped
  long print), colour sequences, the logger's 4096-byte truncation and an embedded NUL, captures in a row, a failed
  redirect, and two threads (one held inside an accepted write while the other's diagnostic waits and then starts a
  line). Run that last row under `tsan-debug` too. `RUNTIME_LOG_TAP` checks that the tap gets each message as formatted,
  without the separator, whatever its kind. `RUNTIME_UNICODE_PUT_SCALAR`, `UI_NCURSES_INIT` (the terminal UI's null
  device and a restore that fails), `RUNTIME_BOOTSTRAP_INTERACTIVE` and `RUNTIME_BOOTSTRAP_AUDIO` (an answer typed on a
  pseudo-terminal, echo on and off, stderr in a file; skipped where no pseudo-terminal opens), `CORE_CSV_IMPORT` (the
  `Hashed ` lead-in, ordinary and validation imports, `--show-keys` on and off), `ENGINE_MANUAL_TUNE_PENDING` (the
  `-Z` retune line) and `M17_STATE_DISPATCH` (the LSF line) hold the rest at unit level.
- `CONSOLE_LINE_CHECK` (`tests/console_line_check.cmake`, radio builds) replays I/Q fixtures through the CLI in a fresh
  folder with no config and looks for exact bytes on the real stderr: the DMR capture close starts its own line after
  `Sync: +DMR  ` as often as the capture closes; on `p25p1_cqpsk_cc` with `-T` every `NOTICE: Retune ignored during IQ
  replay.` starts a line (none runs into the `P25 FREQ: map ... MHz` line); M17's ` CAN: 7 DST: BROADCAST SRC: N0CALL Voice (3200bps)` stays one
  line; `-F`'s four notices are whole lines, each `NOTICE: ` + colour + text + reset, followed by a notice on a line
  of its own and never a doubled `NOTICE: NOTICE:` (issue #1138), with the colour sequences built from the
  `COLORSLOGS` option, so a `-DCOLORSLOGS=OFF` configure checks the plain form. `PLAYBACK_OUTCOME` adds the playback
  rows: each diagnostic after an open payload or metadata line (a missing file, the cut-short warning, a malformed
  frame, a frame log that cannot open under four inputs, a frame log write to `/dev/full` where it exists) follows that
  line after exactly one newline. `ENGINE_EXIT_AUTOSAVE` runs its read-error rows that play a frame before the fault
  under `-Z` with stderr in a file and prints `ENGINE_EXIT_AUTOSAVE: wrapped line-start rows ran (6)`.
- The byte-identity gate (a local check before a change to the line state or its users is pushed): the CLI of the
  change and of the commit before it, built alike, each run twice per row in a freshly prepared copy of one folder
  (fixtures at the same relative paths, an empty `cap/`), stdin from the null device, no config, no sound server.
  The rows: `-fs -Z -d cap/` on `dmr_voice_synth` (every `Sync: +DMR  NOTICE: \nClosing MBE out file 1.` gains a newline
  after `Sync: +DMR  `, at least once), `-Z -r` of one raw AMBE file, one raw IMBE file (the cleanup `NOTICE:` after the
  payload, once), one AMBE file then a missing one (before `Error: could not open`, once), a cut-short file (before
  the warning, once), `-r malgood.mbe` (`Encryption: false` then the malformed-frame warning, once), and with no change
  at all `-Z -r` of an SDRTrunk export, `-fs -F -Z` on `dmr_t3_ras_cc`, `-fz -Z` on `m17`, `-o - -r` of a raw file
  (stdout audio non-empty and identical) and the `iq_determinism` fixtures `nxdn48_after_retune -fa`, `ysf_gap -fy`,
  `rf_clip -f1 -mq`, `tetra_dmo_call_synth_72k -fT` and `p25p2_cc -f2`, each with and without `-Z`. The expected
  stream is the earlier build's bytes with exactly those insertions; stdout and stderr must then match byte for byte,
  and a row whose two runs of one build differ fails as inconclusive. On Windows the separator is a `\n` the C runtime
  writes as CRLF in text mode. The migration of the audited direct diagnostics (`DSD_DIAG_FPRINTF()`) adds a row,
  `-f1 -mq -T` on `p25p1_cqpsk_cc` (each `MHzNOTICE: Retune ignored during IQ replay.` gains a newline after `MHz`, at
  least once), and the rows above must then show no change at all. That row's `[P25 SM]` lines and what the notice
  follows depend on when the trunking watchdog's real-time beat lands (`-T` replay is outside the replay determinism
  guarantee): run the gate on an idle machine, where its two runs per build match; under heavy load it can come out
  inconclusive, and is run again, never dropped. `P25_P1_TDU` checks the sync error's bytes from a closed and an open
  line, `IO_UDP_BIND` a refused bind's `ERROR on binding UDP Port: <reason>` after an open line,
  `ENGINE_TRUNK_RETUNE_REGRESSION` the replay refusal's exact bytes after an open `... MHz` line (the first,
  unthrottled notice of the run, so no watchdog order is involved), and `CORE_STRAIGHT_KEYSTREAM_VALIDATION` the
  straight XOR load notice after an open line, its parts on one line.
- `tests/runtime/bench_console_line.c` (`dsd-neo_bench_console_line`, opt-in, built as `docs/dsp-benchmarking.md`
  describes) times `DSD_FPRINTF(stderr, ...)` and `LOG_INFO()` into the null device or a file (`--sink`): `-Z`
  fragments, short lines, logger lines, 1023-, 1024- and 2048-byte prints and four threads printing fragments, as CPU
  and elapsed time per print and throughput (process CPU: `clock()`, `GetProcessTimes()` on Windows), with the file's
  byte count (opened `"wb"`, sized with `dsd_fstat()`) checked against what the prints returned; a failed print, flush
  or stream, or a count that does not match, makes it exit 1, and its counts are parsed strictly. It builds on trees
  with and without the line state, so one run of each compares them.

### Session outputs (issue #1023)

A run opens and creates its outputs only once it has passed every start step (`docs/code_map.md`, Engine, "Session
outputs"). The checks:

- `CLI_OUTPUTS_UNTOUCHED_{STATIC,PER_CALL,RUN,TERM}` (`tests/cli_outputs_untouched_check.cmake`) run the CLI in a fresh
  folder per case, with no config (`HOME` and the config folders pointing at the case), stdin from an empty file and
  every option before any operand, and compare each fixture's bytes before and after, with no new file or folder
  allowed. `STATIC` puts `-c`, `-6`, `-w`, `-d`, `-Q`, the three text logs and `--p25-bandplan-export` ahead of each way
  a start can end before decoding (a refused option, the one-shots, a refused config, `--rtl-list`, a missing input, a
  symbol capture with a header the reader cannot use, four `-r` files that do not play); `PER_CALL` does the same with
  `-P -7` and a journal, since `-w` and `-P` exclude each other. `RUN` holds the positive controls (a live run on a
  short WAV and a playback run make everything), folder nesting both ways and in mixed spellings, each open failure
  said once with no success notice, a repeated `-d`, and the band plan export of a processed run. `TERM` (POSIX
  terminal builds) starts on a `TERM` with no terminfo entry. Each case checks its own exit status and message.
- `ENGINE_OUTPUT_ACTIVATION` drives `dsd_engine_run_with_lifecycle()` with start hooks that create and sync a call and
  post a system notice, then stop or fail: the logs keep their bytes, no folder or slot file appears and the activation
  count (`dsd_engine_test_outputs_activations()`) does not move; the same hook going on is the control. It also covers
  stale per-call retry bits, a journal failure in one run and the next session's first publish, a `-c` request that a
  run never reached, a socket-layer failure, and playback opening the outputs at the first file that plays.
  `ENGINE_RUN_SETUP` and `ENGINE_REPLAY_DECODE_CLOCK` look at the outputs from the activation observer
  (`dsd_engine_test_set_outputs_observer()`), after the start hook.
- `CORE_STAGED_TEXT` (the queue: order across logs and on a shared file, overflow and its markers),
  `ENGINE_BANDPLAN_EXPORT_GATE`, `ENGINE_SYMBOL_CAPTURE_HEADER`, `ENGINE_M17_PREPARE`, `APP_CONTROL_SYMBOL_CAPTURE`,
  `CLI_TERMINAL_START_FAILURE` and `UI_ASYNC_LIFECYCLE` (the terminal start handshake) hold the rest.

### Digital voice chain checks (issue #653)

Every decoded voice frame runs once through its slot's voice chain (high-pass, then gain) before anything consumes it,
so one call gives the same audio in every output. `CORE_VOICE_CHAIN` holds the high-pass to the closed-form bilinear
Butterworth response (-3 dB at 300 Hz, unity at Nyquist, flat within 0.05 dB from 1 kHz up) and runs a sine sweep
through the live filter; it checks that each slot filters on its own state, that the state starts over at a new call or
protocol family (and not when a call becomes known mid-stream, after a boundary reset included, nor for a borrowed
decoder's synctype), the gain laws (fixed `-g` a plain multiplier held at the -1 dBFS ceiling, unity below 0, auto
opening at the opening gain, 8 dB over the decoder's level, and holding the same ceiling, the dB readout), and that
the alert tone is a clean sine with the same samples in
both formats after sink conversion, its phase running across blocks (ID 41 ends a block partway through a cycle).
`CORE_MBE_TRANSFORM_CONTEXT`'s voice-chain case decodes P25 Phase 1, NXDN, DMR slot 2, D-STAR and X2-TDMA slot 2
frames through the real vocoder under integer and float output, the null output, a mute partway, and stereo presets,
and requires byte-identical per-call WAVs, chained frames and gain levels (the call's slot's speech AGC ran on every
frame, the other slot's on none), shared short staging equal to the WAV in
both formats, the mono mixer's playback equal to the WAV and to the converted float output within one LSB, and a
recording the high-pass changes. `CORE_MBE_FILE_IO` checks that SDRTrunk JSON
playback chains the frames it withholds (encrypted, no key) as frames the speech AGC cannot decode, and that each `-r`
file opens at the opening gain. Its other cases set unity gain with the high-pass off (`pass_through_voice_chain()`: a
gain below 0, which skips the speech AGC and its limiter), which leaves the chain a pass-through, so they still compare
synthesis against mbelib's own output.

`CORE_VOICE_LEVEL` drives each slot's speech AGC (issue #518) with deterministic quiet speech
(`test_support/speech_synth.h`) and reads the gain it holds from a DC probe frame nothing learns from. A reception
opens at the opening gain (`DSD_VOICE_LEVEL_OPEN_GAIN_DB`, +8 dB over `-g 1`) from its first sample, on both slots,
with the AGC's acquisition stage on, and a reset leaves the opening gain in the readouts. The same speech lifts the
gain at least 6 dB over the opening gain as decoded speech and leaves it at exactly the opening gain as ciphertext,
refused speech, repeats, tone frames or frames with no media; zeros, AMBE silence, comfort noise, near-silent decoded
speech and loud ciphertext leave it there too. Auto opens at the opening gain on a zeroed or an `initState()` state.
Tone frames play at no more than the start gain (`DSD_VOICE_LEVEL_START_GAIN_DB`, +4 dB over `-g 1`, the middle of
the AGC's range) from their first sample and leave the learned gain as it was. The high-pass and the AGC keep their
state across a fade the call state heals; a new transmission, another protocol family and a new TETRA talkspurt start
the AGC over, and a frame naming none keeps it; `dsd_voice_level_reset()` resets one slot or both; a crypto purge and
a rate change keep it; fixed and auto keep the estimate within a reception, and auto after a reset that followed a
fixed gain opens at the opening gain (`DSP_SPEECH_AGC` and `DSP_ANALOG_AUDIO` check that a reset returns the AGC itself
to its start gain); a slot's first decodable frame after ciphertext resets that slot's limiter only. The talker
memory: a radio's next reception opens at exactly the gain its speech settled at, and the remembered gain moves half
way to each new settled gain (within 1e-4 dB: a release build may round the test's copy of that sum and the decoder's
differently); a reception that never settled (fewer than 20 committed frames), source 0 and a fixed gain store
nothing; a source that first arrives a few frames in eases its gain in over one frame, and one named after the first
commit changes nothing; a remembered radio is kept per protocol family, shared by the two slots and stored at every
kind of reset, the 64 entries give way least recently used first, and only the active call's source counts. A radio
that moves to the other slot while its last reception there has settled and not yet been stored has that reception
stored, once, when the new slot names the radio, and opens from it, at once or eased in later
(`test_memory_other_slot_settled`); when the radio is remembered already it opens half way from its memory, and the
first slot's reset stores nothing more (`test_memory_other_slot_moves_half_way`). Later receptions on the new slot open
from the newer ones and converge on its level (`test_memory_other_slot_stored_once`), and the half step is taken once
however often the radio opens there (`test_memory_other_slot_half_step_once`). A radio named only after the new slot
has committed reopens nothing, but the store still happens then, so the memory takes the half steps in the order the
receptions ended (`test_memory_other_slot_late_source_in_order`). A change from one radio to another stores too: X's
next reception opens at what the first slot held at the frame that named X, although that slot is never reset
(`test_memory_other_slot_source_change_stores`). Another radio, the same ID in another family, or an unsettled
reception there is not used or stored when the new slot names its radio, and its own reset stores what it ended at
(`test_memory_other_slot_not_used`, `test_memory_other_slot_stores_only_what_counts`).
`ENGINE_NO_CARRIER_RESET` checks the engine's side: every carrier boundary but a stream gap starts both slots over,
the stream gap and the no-carrier pass keep them, and a TETRA stream gap inside one transmission keeps the level while
the next talker starts it over at the opening gain (a TETRA codec seam plays the speech).

What each producer tells the chain about a frame (`dsd_voice_frame_info`) is read through a test observer
(`dsd_voice_chain_set_observer_for_test()`, `src/core/audio/voice_chain_internal.h`). `CORE_VOICE_CHAIN` checks
`dsd_voice_media_of_mbe()` flag by flag (a tone flag before any concealment flag), `dsd_voice_frame_may_learn()`, and
that the observer sees each frame and its info before the chain touches them. The observer stays: the speech AGC's
state cannot tell no media from concealment, nor show a talkspurt a frame carried. `CORE_MBE_TRANSFORM_CONTEXT`
decodes real
frames through the vocoder: DMR speech, tone, AMBE silence, erasure, a C0 past correction that repeats and then mutes
(the vocoder's own status string names each), and a frame that fails to decode, on both slots; an RC4 frame with no
key is not decodable whatever the encrypted-audio mute, a clear one is under reverse mute, and a refused slot is not
admitted; P25 Phase 1 speech, tail erasure and decode failure, an encrypted call not decodable though the user's
override plays it, and YSF full rate on the P25 decoder decodable; P25 Phase 2 decodable by the crypto rule alone
(a talkgroup-muted slot stays decodable); NXDN by its cipher class; X2-TDMA by its own timeslot's encryption (not
while unknown); D-STAR and ProVoice decodable. `CORE_MBE_FILE_IO` plays `.amb` (speech, tone, silence, a recorded C0
count that repeats), `.dmb` and `.imb` records and SDRTrunk JSON (clear and encrypted with no key, speech, silence
and a repeat). `CORE_MBE_RECORD_REPLAY` (issue #1127) decodes damaged sequences live with an attached capture, plays
the capture back and compares, at the voice chain's observer, each frame's samples, media and status with the live
decode's: soft and hard D-STAR and NXDN, a scrambled NXDN call, both P25 Phase 2 slots, P25 Phase 1 (soft, hard,
RC4), YSF full rate and ProVoice. Both runs seed mbelib-neo's noise generator per frame (`mbe_setThreadRngSeed()`),
since a mute draws from it. Each trip also replays the records as an older capture holds them (the marks cleared, or
as `.imb`) and requires that to differ, so a sequence in which every frame simply plays cannot pass for coverage.
Two trips require the older form to replay the same, as controls: hard-decision NXDN, whose decode is all in its
counts, and P25 Phase 1 under RC4, where the keystream leaves the live decode no context either. X2-TDMA (each
slot's record its own frame's), a C4 error (the samples with and without the mark), a total past an IMBE frame's
cells, cut `.imc` files and the SDRTrunk writers (`CORE_MBE_FILE_IO`) have cases of their own.
When a test needs a frame the soft AMBE decoders reject, flip C0 cells 0, 2, 4 and 5 at one confidence in every cell
(the word is then level with its neighbour through the top data bit); cells 0 to 3 are the control they accept.
`YSF_DCH_DECODE` checks
V/D2's frames from stubbed mbelib results, and `YSF_MBE_CAPTURE` passes them to mbelib-neo itself (`g_mbe_real`): a
block with 9 or 27 corrected triplets must sound as the clean one, live, after a history just short of muting, and
replayed from its capture. To plant such a history, play the vocoder a frame with a large total and
`MBE_PROCESS_FLAG_C0_VALID`: an `errorRate` written into fresh parameters is cleared with them, since they do not carry
the AMBE muting threshold yet. `test_process_ysf_repeater_call_is_one_row_that_takes_the_fallback` plays a
V/D1 call through a repeater (header, frame 0 with CSD1, frame 1 with the repeaters' CSD2, terminator), syncing the
history after each frame as the frame sync does, on heap fixtures: one epoch and one row, the caller's, which takes
the fallback talkgroup. `test_process_ysf_call_takes_the_fallback_only_after_a_terminator`: a call ended by a sync
loss, and a group call that a private one follows in band, get no fallback number; the private call, ended by its
terminator, does. `test_process_ysf_call_takes_the_fallback_only_on_its_own_terminator`: a call that another
protocol's terminator ends on the slot (`dsd_call_state_end_ex()` with `DSD_CALL_END_TERMINATOR`, as a P25 TDU heard
next in Auto mode ends slot 0) gets no fallback number.
`test_process_ysf_call_takes_the_fallback_only_on_a_terminator_of_its_call_mode`: an open group call (CM 0), then a
private call's (CM 3) or a Radio ID call's (CM 1) terminator whose FICH verifies and whose DCH fails, ends the call on a
terminator, not its own, and gives no fallback number; the group call's own terminator (CM 0), its DCH failed too,
gives 4242. `test_process_ysf_faded_call_takes_no_other_callers_terminator`: a group call ended by a sync loss (its YSF
strings cleared as `noCarrier()` clears them), then a CM 0 terminator whose verified DCH names another caller, is a
terminator end but not its own; the caller's own terminator, and one whose DCH failed, are its own.
`CORE_CALL_STATE` `test_context_restore_clears_the_own_terminator_mark`: a YSF call ended on its own terminator, saved
and restored as a call context, is an EXPLICIT end with `own_terminator` 0.
Every CSD2 these tests write is the downlink callsign first, then the uplink, as the YSF spec has it
(`test_dch_csd2_tracks_uplink_and_downlink`; V/D2 frame 2 downlink, frame 3 uplink). `M17_STATE_DISPATCH` checks received Codec2 voice is decodable, admitted
speech and the stream encoder's own decoded monitor is the monitor's (`DSD_VOICE_MEDIA_TX_MONITOR`): it plays the
decoded samples as they are under a fixed `-g 3` and under auto, and leaves the receive slot's speech AGC as it
started. `TETRA_VOICE_PIPELINE` checks the 240-to-160
recut (an output frame is concealment or undecodable when either codec frame it draws on was) and the transmission
count passed as the talkspurt: kept when a talker is named, a call renamed, or the speech resumes after a short stream
gap (`tetra_forget_carrier()`, twice in a row too, a rename during the gap included); advanced for another talker, the
trail and the next grant after D-TX CEASED (granted during a gap too), direct mode speech, another direct-mode source
after a gap, and a speech-end pause, with or without a gap.

`X2TDMA_VOICE_CRYPTO` builds whole X2-TDMA voice superframes (EEEI or AIEI in the second burst) and feeds them to
`processX2TDMAvoice()` through GNU ld `--wrap` seams on the dibit reader (`get_dibit_and_analog_signal`, `skipDibit`;
Linux GCC/Clang only, like `YSF_MBE_CAPTURE`), with the real vocoder and mixers behind it. For each frame it checks
the speaker, the static or per-call WAV, MBE capture and the frame's decodability: clear to encrypted and back on
either slot, a call encrypted from its start, both slots in turn, reverse mute and the encrypted-audio override (each
with the other option both ways), and a fade the call state heals against a new transmission. A transmission's first
three frames are never decodable and play only with encrypted audio unmuted and reverse mute off; later superframes'
first three follow the slot's previous superframe. Ending a call starts the next per-call WAV segment, so the
per-call configurations stop at the first call end and the static-WAV ones check what follows.

`DECODE_IQ_VOICE_CHAIN_*` (CTest labels `iq-decode` and `voice-chain`) replay a voice fixture with `-P` through
`tests/iq_voice_chain_check.cmake` under integer output to stdout, float output (`-y`) to stdout and `-o null`, and
require byte-identical per-call WAVs from all three (compared as sorted content hashes, since their names carry a
nonce), as many float samples as integer ones, a default float output equal to `-v 0x1`'s (the digital high-pass is off
by default) and a `-v 0x9` float output that differs, and, for a mono preset's single call (`PLAYBACK_MATCH`), the
integer stdout equal to the WAV's samples. The runner removes its work folder, failing or not.

### Speech level parity (issue #518)

Digital and analog calls play at one loudness by default: the speech AGC (`<dsd-neo/dsp/speech_agc.h>`) brings
established speech to -20 dBFS active level (ITU-T P.56, `tests/test_support/p56.h`) on both. One talker checks it from
both sides. `dsd-neo_test_speech_parity_tool` (`tests/core/speech_parity_tool.c`) makes it from the synthetic speech of
`tests/test_support/speech_synth.h`: 9 s of running speech at a 115 Hz pitch with an integrated pitch phase, syllables
and real pauses (0.4-1.0 s of exact zeros between phrases), at a nominal -26 dBFS (the DVSI reference level digital
voice has at `-g 1`). Its level steps down 4 dB at 2.2 s and back up 3 dB at 6.0 s, so the gain follows a level change
on the way in and inside the measured span. It is synthetic and project-owned.

- Digital: the tool encodes the talker at test time with mbelib-neo's IMBE 4400, AMBE+2 2450 and AMBE 2400 encoders
  into the `.imb`, `.amb` and `.dmb` files `-r` plays (a clean error byte per record), so no encoded file is
  committed. `-r` plays each through the voice chain to stdout.
- Analog: the committed fixtures `speech_nfm_synth`, `speech_wfm_synth` and `speech_am_synth` carry the same talker
  (the tool's `source` command writes it at 48 kHz). Each is replayed under its band's default auto gain: `-fA`
  (narrowband), `-fA --nfm-bandwidth-hz 25000` (wideband) and `-fM`.

Established speech runs from the end of the talker's first 2 s of speech to the end of the talker: 3.78 s on. A
speech frame is a 20 ms frame no more than 10 dB under the talker's nominal level, which leaves out pauses, syllable
edges and quiet fricatives, the frames the AGC does not learn from. The P.56 level of that span is read from each
output, offset by the 0.25 s of carrier before the talker on the I/Q fixtures.

| Case | Renditions | Measured (dBFS P.56) | Bounds |
| --- | --- | --- | --- |
| `DECODE_MBE_SPEECH_LEVEL` (all builds) | IMBE, AMBE+2, AMBE 2400 | established speech -18.78, -18.88, -18.27 (spread 0.62 dB) | each within 3 dB of -20, all within 1.5 dB |
| `DECODE_IQ_SPEECH_PARITY` (radio builds) | the three above, FM narrowband, FM wideband, AM | established speech: the above, -18.12, -18.06, -18.43 (spread 0.83 dB) | each within 3 dB of -20, all six within 1.5 dB |
| `DECODE_MBE_SPEECH_LEVEL_QUIET` (all builds) | IMBE, AMBE+2, AMBE 2400, the quiet talker | 0.56 s to its end: -19.00, -21.51, -21.23 | each within 4 dB of -20 |

At the fixed reference gains the same span reads -28.26, -28.02 and -28.09 dBFS (`-g 1`), and -27.15, -21.13 and
-21.14 dBFS (`-n 50`). On 539188613, before the speech AGC, the digital renditions read -13.33, -13.84 and -13.13 and
the analog ones -23.61, -23.99 and -24.22: 11.09 dB apart (B1). The synthetic talker plays about 1.5 dB over -20: the
AGC's target is calibrated on real speech, and `DSP_SPEECH_AGC`'s synthetic talker set reads +1.7 dB (median) the same
way. The cases hold parity and the established bound, not that offset.

`DECODE_MBE_SPEECH_LEVEL_QUIET` (label `voice-chain`, `tests/speech_parity_check.cmake` with `-DQUIET=ON`) checks
that a quiet talker's short digital transmission reaches its level. The tool's `encode --quiet` writes a second talker
from the same generator: seed 0x1111, 2.5 s, nominal -46 dBFS (20 dB under the talker above), 115 Hz, and 7% pitch
jitter where the generator's default is 1%. That is a rough voice: only part of its frames pass the AGC's pitch cue,
and its runs of voiced frames are short, as a quiet or far-field talker's are on the air. `-r` plays each codec's file,
and the tool's `quiet` command measures each output from 0.5 s after the talker's first speech frame (0.56 s) to its
end. Before the digital chain had its acquisition stage (the +4 dB start and 2 dB steps), the three read -31.00,
-37.11 and -31.29 dBFS: 1.5 s in, the gain stood at +20, +14 and +20 dB where the talker needs +29 to +31. With the
generator's clean voice that old law passed too (-19.26, -18.83, -18.29), because long voiced runs let its 2 dB steps
arrive within 0.7 s; that is why the quiet talker is rough. Over six seeds at 7% jitter the 18 outputs read -19.0 to
-23.3 dBFS (the old law failed 16 of them), and around the chosen seed (jitter 6.5% and 7.5%, level -44 and
-48 dBFS, 120 Hz, 2.0 and 3.0 s) -18.95 to -22.80.

The fixtures (`SPEECH_SYNTH` in `tools/build_iq_fixtures.py`) follow the nominal talker the analog start gains came
from: on FM the talker is pre-emphasised at 75 us (the monitor's default de-emphasis undoes it) with its 99.5th
percentile at the band's rated peak deviation, 2.5 kHz (`speech_nfm_synth`) or 5 kHz (`speech_wfm_synth`); on AM it
is at 80% modulation, and the carrier cuts off past 100% on the 0.04% of samples that go there. A carrier with
complex noise 40 dB under it runs 0.25 s before the talker and 0.05 s after. They need the built tool to regenerate:

```sh
cmake --build --preset dev-debug -j --target dsd-neo_test_speech_parity_tool
python3 tools/build_iq_fixtures.py --derived-only \
    --speech-synth-gen build/dev-debug/tests/dsd-neo_test_speech_parity_tool
python3 tools/build_iq_fixtures.py --verify \
    --speech-synth-gen build/dev-debug/tests/dsd-neo_test_speech_parity_tool
```

Changing the talker (its seed, steps or length in the tool) changes the digital and analog renditions at once, so
regenerate the fixtures in the same change; `--verify --speech-synth-gen` fails until they match.

Off-air speech is too short for established speech. Each excerpt's case holds the whole output's P.56 level to +/-1 dB
of what the speech AGC measures there, and on FM the excerpt at its fixed reference gain to a level farther from
-20 dBFS (`am_airband_real` already plays within 2 dB of it at `-n 50`, and the AGC keeps it there).
The digital cases, `DECODE_IQ_SPEECH_LEVEL_*` (`tests/speech_level_check.cmake`), replay the fixture twice, at the
default auto gain and at `-g 1`. `speech_parity_tool level --toward` requires the auto level to be nearer -20 dBFS
than the `-g 1` level is, or to lie no more than 3 dB under and 6 dB over -20 dBFS, and in either case within 10 dB
of it (the startup bound at 1 s); it prints which clause a case passed by. Over, because a reception from a talker
not heard before opens at +8 dB, and until its estimate is established (20 voiced frames) a frame that plays over
-12 dBFS only brings the gain down for the frames after it, so a short excerpt of a loud talker reads up to about
6 dB over the target. The analog ones pin both levels in the analog replay host: the `-n 50` level in the smoke
cases and `DECODE_IQ_ANALOG_AM_REAL`, the auto level in `DECODE_IQ_ANALOG_PARITY_*`. Speech intervals are seconds
into the decoded output; a digital output holds only the voice that played.

| Fixture | Mode | Speech (s) | Speech intervals (s) | Reference gain (dBFS P.56) | Auto (dBFS P.56) | Case |
| --- | --- | --- | --- | --- | --- | --- |
| `dstar` | `-fd` | 1.66 | 0.0-1.66 | -17.28 (`-g 1`) | -16.39 | `DECODE_IQ_SPEECH_LEVEL_DSTAR` |
| `ysf` | `-fy` | 3.25 | 0.05-0.50, 1.25-4.05 | -37.93 | -19.68 | `DECODE_IQ_SPEECH_LEVEL_YSF` |
| `m17` | `-fz` | 1.9 | 0.0-1.45, 2.0-2.47 | -21.63 | -17.28 | `DECODE_IQ_SPEECH_LEVEL_M17` (Codec2 builds) |
| `tetra_call_real_air_72k` | `-fT` | 2.06 | 0.0-1.10 (first talker), 2.0-2.96 (the next, 10.8 dB louder) | -28.53 | -20.93 | `DECODE_IQ_SPEECH_LEVEL_TETRA` |
| `nxdn96` | `-fn` | 1.25 | 0.20-1.45 | -40.91 | -18.57 | `DECODE_IQ_SPEECH_LEVEL_NXDN96` |
| `provoice` | `-fp` | 1.27 | 0.0-0.17, 1.32-1.82, 2.02-2.62 | -39.34 | -21.24 | `DECODE_IQ_SPEECH_LEVEL_PROVOICE` |
| `p25p1_c4fm_vc` | `-f1` | 0.8 | 0.96-1.78 | -31.82 | -18.96 | `DECODE_IQ_SPEECH_LEVEL_P25P1_C4FM` |
| `p25p1_cqpsk_vc` | `-f1 -mq` | 0.3 | 0.70-1.00 | -22.44 | -15.47 | `DECODE_IQ_SPEECH_LEVEL_P25P1_CQPSK` |
| `am_airband_real` | `-fM` | 6.55 | 0.05-0.25, 0.55-2.3, 2.6-5.0, 5.5-6.5, 6.78-7.98 | -18.12 (`-n 50`) | -18.42 | `DECODE_IQ_ANALOG_AM_REAL`, `DECODE_IQ_ANALOG_PARITY_AM_REAL` |
| `nfm_ctcss_real` | `-fA` | 5.2 | 0.0-3.6, 4.4-5.98 | -31.90 | -19.01 | `DECODE_IQ_ANALOG_NFM_REAL_CTCSS_SMOKE`, `DECODE_IQ_ANALOG_PARITY_NFM_REAL` |
| `nfm_squelch_real_a` | `-fA` | 2.7 | 0.40-3.10 | -29.31 | -21.96 | `DECODE_IQ_ANALOG_NFM_REAL_SQUELCH_A_SMOKE`, `DECODE_IQ_ANALOG_PARITY_NFM_SQUELCH_A` |
| `nfm_squelch_real_b` | `-fA` | 3.3 | 0.0-3.30 | -26.71 | -18.22 | `DECODE_IQ_ANALOG_NFM_REAL_SQUELCH_B_SMOKE`, `DECODE_IQ_ANALOG_PARITY_NFM_SQUELCH_B` |

A few notes. `ysf` was measured again once issue #834's YSF receive filter and slicer fixes cleared most of its FICH and
DCH CRC errors: more of the call plays (4.6 s of output, was 4.0 s), 0.65 dB quieter at `-g 1`, and the auto level read
3.07 dB lower. The NXDN filter and slicer fixes of the same issue change `nxdn96`'s decoded voice slightly (and decode
two more SACCH fragments): 0.03 dB quieter at `-g 1`, 0.04 dB at auto.

What the auto gain does on each digital excerpt, frame by frame against `-g 1`:

- `p25p1_c4fm_vc`'s talker is 12 dB under the target. The reception opens at +8 dB, and the burst fallback takes the
  gain to about +10.3 dB after the first syllable. The next holds one run of ten voiced frames: the sixth commits the
  run and each later one commits itself, taking the gain to +16.4 dB, and a loud frame of the last syllable brings it to
  +16.05 dB. The excerpt reads 1.04 dB over the target. With mbelib-neo 2.6.12 the run's sixth frame did not pass the
  pitch cue, so its runs were five, five and four frames, nothing committed, and the excerpt read -22.57 dBFS.
- `tetra_call_real_air_72k` opens at +8 dB. Its first talker's speech is low and bursty: the burst fallback takes the
  gain to +18 dB a frame at a time before voiced commits settle it at +15. The second talker is loud: that reception
  opens at +8 dB again, and the loud-frame guard takes it to +2 to +3 dB within four frames. It settles near +3.7 dB
  and lifts to about +5.7 dB for 0.1 s once the hold eases, before its 20th commit.
- `p25p1_cqpsk_vc`'s 1.08 s of output hold one syllable of about nine frames, 2.4 dB under the target at `-g 1`. The
  gain sits at +8 dB over the low-level lead, the syllable's first loud frame plays at -10 dBFS, and the guard takes
  the gain to +6 dB for the frames after it (where that frame would play at -12 dBFS). Nothing commits in nine
  frames, and the whole output reads
  4.5 dB over the target. This is the limit "a loud talker heard for the first time plays loud until the guard
  acts", seen through a one-syllable excerpt.
- `nxdn96` and `provoice` (talkers 19-21 dB under) end within 1.7 dB of the target: the startup law weighs each
  commit's estimate, where the old 2 dB steps reached them and went a little past.
- `dstar` and `m17` (talkers within 2 dB of the target at `-g 1`): the guard cuts the +8 dB opening on the first loud
  frame, then commits pull the gain back.

What the cases can and cannot see, measured with five broken builds of the AGC on the eight excerpts and the quiet
talker. With the gain stuck at its +8 dB opening, seven of the eight windows fail (`p25p1_cqpsk_vc` by only 0.03 dB;
`tetra_call_real_air_72k`, whose two talkers pull opposite ways, stays inside), so do four toward checks (`dstar`,
`ysf`, `nxdn96`, `provoice`), and the quiet talker reads about 20 dB under the target. Without the guard four windows
fail (`dstar`, `tetra_call_real_air_72k`, `nxdn96`, `provoice`). Without the burst fallback two fail:
`tetra_call_real_air_72k` (-23.33) and `p25p1_c4fm_vc` (-24.11). The quiet talker passes without the guard and without
the burst fallback. No excerpt sees the loudest frame kept for the whole reception (no hold), a missing return to the
opening gain or the talker memory (the one fixture with two receptions has two radios): `DSP_SPEECH_AGC` and
`CORE_VOICE_LEVEL` hold those.

The analog gap noise between words is 11-17 dB under the speech, so P.56 counts it as active.

Four digital cases were measured again once the frame-sync and confirmation work of the P25 Phase 1 C4FM symbol chain
changed what they decode; the table and the notes above hold their new levels. `ysf` plays 0.2 s more of the call (4.8 s
of output). `provoice` holds its first 80 ms until the transmission is confirmed. `p25p1_c4fm_vc` now decodes its HDU
and plays 0.36 s more of the call ahead of the speech, with 25 audio errors where it had 127 (the `-g 1` level is
unchanged); the cleaner decode is what leaves its voiced runs one frame short of a commit. `dstar` no longer plays the
two superframes behind its two headers that fail their CRC (0.84 s of audio with 59 errors, where the call now has
none): the output opens on the talker's first word, at +2.72 dB over the target at `-g 1`, and the auto level reads
3.61 dB over it, within the 6 dB over the toward rule allows.

The fixtures with no speech keep their own assertions: the tone calibration (`-n 50` 1 kHz windows), `noise_floor`
(the attenuator), and the control channels and filler (no audio). The syllable-gated noise fixtures
(`nfm_ctcss_synth_*`, `nfm_dcs_synth_*`, `nfm_notone_synth`) carry band-limited noise with no pitch, not speech, and
`DECODE_IQ_ANALOG_GATED_NOISE_*` (one per fixture, `tests/speech_level_check.cmake` with `GATED`) check that the speech
AGC learns nothing from them. Each replays the fixture at the default auto gain and at `-n 50`, and the tool's
`gated-nfm` check runs the `-n 50` audio (what the AGC took in) through a speech AGC set up as the monitor's own: its
output must be the decoder's to within 4 LSB (measured 1.3), so the state it reads is the decoder's. On all nine no
frame commits and the learned gain stays at the +8.54 dB start gain. The output still runs 0-5 dB under the start gain:
that is the attenuator, which eases the noise from the first frame at 6 dB/s (no speech has been learned) and lets go in
each syllable gap, where the level falls 14 dB. The cases hold it to that rate and to 0 dB or less (it reaches -2.6 to
-5.3 dB). At the start gain the noise's loudest bursts reach the -1 dBFS ceiling, so the limiter may act in at most 20
frames (it acts in 7-15). A speech fixture fails the same check (`speech_nfm_synth`: 214
commits), and so does a mismatched output.

#### The speech AGC's calibration and acceptance

The speech AGC's target and the bounds its tests hold were set on recordings kept outside the repository: DVSI vocoder
test vectors decoded through mbelib-neo with its own erasure and tone flags, ARCTIC talkers (8 kHz, and through
synthetic FM and AM at 48 kHz), the repository's off-air NFM and AM excerpts and a low-VHF capture. Only aggregate
numbers are recorded here. Established speech is a file's output P.56 level after its first 2 s of committed speech,
on files with at least 4 s of speech and 1 s left after that; the startup error is the applied gain less the gain the
file settles at, and convergence the time until it first comes within 1.5 dB of that gain.

- Calibration. `DSD_SPEECH_AGC_FRAME_TARGET_DBFS`, -20.278 dB in the controller's own frame-level domain, put the
  median established speech of 19 calibration files (12 DVSI vectors, 7 ARCTIC talkers) at -24.00 dBFS P.56
  (+0.0004 dB) at the first target. The target moved to -20 dBFS when off-air speech proved to play far too quiet
  (below), and the frame target moved by the same 4 dB to -16.278 dB: the same files now read -0.09 dB under it, all
  but 0.03 dB of that the -1 dBFS limiter, which sits 4 dB nearer the speech.
- Validation. 135 other files with established speech: DVSI vectors, 45 of them talkers that share no content with
  the calibration set, bit-error and discontinuous-transmission vectors, held-out ARCTIC talkers, the real NFM and AM
  excerpts and the low-VHF capture. The analog chain runs the coloured-noise veto (below) at 48 kHz; with it the same
  135 files were measured again, and an extended set of 140 adds 750 us and 50 us de-emphasis decodes.

The table holds the current constants: target -20 dBFS, start gains 4 dB over the first ones (digital +4 dB over
`-g 1`, `DSD_VOICE_LEVEL_START_GAIN_DB`), a range of -12/+30 dB around the start gain, and the attenuator acting over
-32 dBFS down to -60 dB. The columns differ in how a reception starts. "Digital chain" is the digital chain as it runs
now: each file opens at +8 dB over `-g 1` (`DSD_VOICE_LEVEL_OPEN_GAIN_DB`) with the acquisition stage's startup law,
loud-frame guard (with its hold and return) and burst fallback ("Digital voice on live traffic" below), and no talker
memory, since the files carry no radio IDs. "Digital chain, 2 dB steps" is the same chain before that stage: it
opened at the start gain and stepped 2 dB for the first 20 steps. The analog chain still runs that law, and the veto
columns were measured with it. In parentheses, where it moved, the value at the first constants (target -24 dBFS,
start gains 4 dB lower, -12/+15 dB, 1 dB startup steps, -36 dBFS and -24 dB).

| Measure | Bound | Digital chain | Digital chain, 2 dB steps | With the veto (n 135) | With the veto, extended (n 143) |
| --- | --- | --- | --- | --- | --- |
| Established speech error, max | ≤ 3.0 dB | 2.15 dB | 2.15 dB (2.14) | 2.07 dB (1.99) | 2.07 dB (2.01) |
| Files within 2.0 dB | ≥ 95% | 98.6% | 98.6% (99.3%) | 99.3% (100%) | 99.3% |
| Files within 1.5 dB | ≥ 90% | 95.7% | 95.7% (94.1%) | 91.1%, 12 outside (90.4%) | 90.9%, 13 outside (90.0%) |
| Gain swing after 2 s, max | ≤ 9 dB | 8.13 dB | 8.13 dB (166 files) | | 6.6 dB |
| Files with a swing within 6.5 dB | ≥ 95% | 97.6% | 97.6% | | 99.4% |
| Startup error at +1 s, max | ≤ 10 dB, **not met** | 20.0-27.3 dB on three files, 11.5 dB on the rest | 12.20 dB (8.35) | | 10.33 dB (9.12) |
| Files within 6 dB at +1 s | ≥ 85% | 87.9% | 87.3% (90.3%) | | 89.5% (91.8%) |
| Startup error at +2 s, max | ≤ 8 dB, **not met** with the veto | 6.99 dB | 7.01 dB | | 8.17 dB (7.20) |
| Files within 4 dB at +2 s | ≥ 90% | 93.0% | 92.4% (92.9%) | | 93.2% (91.8%) |
| Convergence of files starting over 1.5 dB off, 90th percentile | 90% by 2.5 s | 1.66 s (70 files; 97.1% by 2.5 s) | 1.59 s (70 files; 94.3% by 2.5 s) | | 1.83 s (92.0% by 2.5 s) |
| Convergence, slowest | ≤ 7 s | 5.92 s | 5.92 s (6.28) | | 6.62 s |
| First gain change after the reception starts | ≥ 0.120 s | first commit 0.120 s at the earliest; the guard and the burst fallback can move the gain before it | 0.120 s at the earliest | | 0.120 s at the earliest |

Each measure counts the files it applies to: established speech the validation files whose speech the range can
reach (138 on the digital chain), swing 166 natural and FM files, startup the validation and calibration files (157),
and convergence the 70 of those that start more than 1.5 dB off (the same 70 on both digital columns). With the veto,
the measures past the first three rows were run on the extended set only, so its n 135 column is empty there.

With the 2 dB startup steps (the analog chain, and the digital chain before its acquisition stage) the startup bounds
missed are the price of those steps. A transmission whose first syllables read much quieter than its settled speech
takes a low first estimate, and the faster steps follow it further before the estimate catches up: two synthetic FM
talkers (`cref_fm_nb_awb`, `cref_fm_wb_awb`, +12.2 and +11.9 dB at +1 s, against +6.5 at 1 dB steps) and one real
low-VHF capture (+10.3 dB at +1 s, +8.2 at +2 s). Every other file stays within the bounds.

The digital chain still misses the +1 s bound. The same two FM talkers read +11.5 and +11.3 dB there, the largest
errors apart from three files (+10.7 and +10.4 when the loudest frame was kept for the whole reception). The other
misses are decided limits of the
acquisition stage. Three clean-speech files sit 20.0-27.3 dB over their settled gain one second in, before their
speech begins: the burst fallback lifts the sounds before it as it would a far-field talker. Two seconds in they are
within 2.2 dB of it. Files of loud talkers that start with a second of near-silence hold the +8 dB opening through it
and read 10.7-11.1 dB over their settled gain one second in (6.7-7.2 dB with the 2 dB steps). One bound the 2 dB
steps kept no longer holds, by design: the first gain step can leave the gain further from the gain the file settles
at than it started, by up to 4.5 dB on 90 of the 157 files, since it goes 60% of the way to a first estimate that is
still rough. Off-air digital speech, which plays 10-20 dB under the target at `-g 1`, comes most of the way to it
within its first voiced frames instead of climbing 2 dB a step.

At the first constants, with every bound met, the production code gave the prototype it was ported from the same
per-frame decisions and gains on every file, and the same output bits except on samples the limiter holds, where the prototype ran one float
step over the ceiling. The transition checks held too (shown without the veto; with it the rollback, decodability,
tone and hiss checks give the same verdicts):

- the gain law: 125,820 gain steps, none off the step rule, the first commit always on the sixth speech frame in a
  row, its ramp starting on the next sample and done one frame later;
- noise: no commit and no gain change on any noise region; after 60-120 s of white, de-emphasised or real hiss at -30
  and -40 dBFS, quieter speech commits within 0.12-0.64 s, and the hiss teaches nothing after its first 2 s;
- rollback at a close, with a pending run of 1 to 5 frames and gaps of 1, 100 and 480 samples: the output after it
  equals an independent control instance on every case;
- decodability: clear speech after 3 s of full-scale ciphertext plays 0.0 dB off at 100, 320 and 1000 ms (-11.3 dB at
  100 ms without the limiter reset);
- tone frames: a DVSI DTMF vector's flagged tones put the limiter on 0.0% of their samples (5.6% if the flag is
  ignored) and leave the gain as it was;
- cross-rate: one waveform at 8, 22.05 and 48 kHz reads within 0.22 dB (speech P.56), commits on the same first frame,
  agrees on 99.3% of commits or more and turns the same tones away on the same frames.

What these checks do not cover. The P.56 meter (`tests/test_support/p56.h`) is the project's own method B, held to
sines, steady noise, bursts and hangover by its unit test (`CORE_P56`), not the ITU reference code. The -1 dBFS ceiling
is per sample: the 8 to 48 kHz conversion after the chain reached +0.34 dBFS true peak at worst. EDACS analog voice is
measured at the IO, demodulator and chain levels (`IO_RTL_VOICE_LANE`, `DSP_FSK_VOICE_LANE`, `DSP_ANALOG_AUDIO`,
`EDACS_GRANT_TUNE_MATRIX`), not end to end, since an I/Q replay refuses the trunking tunes an EDACS call needs. The
analog new-reception rule reads the decode clock once per block and places the block's samples before that reading, so a
decoder that stalls for about a second inside a transmission looks like a gap in the input and starts the AGC over.

#### Digital voice on live traffic

Digital voice opens each transmission at an opening gain or at its radio's remembered gain, and runs the speech AGC's
acquisition stage (`dsd_speech_agc_set_acquisition()`, on for the per-slot instances in
`src/core/audio/voice_level.c`, off on the analog chain). Both were set on 45 minutes of live P25 Phase 1 and Phase 2
trunked traffic, kept outside the repository like the corpus. Only aggregate numbers are recorded here. Talkers there
needed 10 dB of gain over `-g 1` on average (standard deviation 7 dB), so the old +4 dB start opened 40% of
transmissions more than 6 dB too quiet. The constants (the guard and the burst fallback act only until the
reception's estimate is established, 20 committed frames; the startup law acts on every step):

- Opening gain. `DSD_VOICE_LEVEL_OPEN_GAIN_DB`, +8 dB over `-g 1`, from the reception's first sample. The range
  (-12/+30 dB), the tone cap and the absolute floor stay around the start gain, +4 dB.
- Startup law. Every gain step aims at P + (W - P) n^2 / (n^2 + 24), with P the gain the first step found, W the
  settled aim and n the committed frames: 60% of the way at the first commit (6 frames), 81% at 10, 94% at 20. The
  first 20 steps go straight to that aim; since the first step commits six frames at once, that is through the 25th
  committed frame of unbroken speech. After them the gain moves +0.12 / -0.20 dB per committing frame toward the same
  weighted aim, as before; the weight is 0.966 at the 21st step and rises toward 1, so that aim is the settled one to
  within a few tenths of a dB and closing. A first voiced run
  measures a talker's level with a standard deviation of 5 dB, 3.3 dB after 10 frames and 2 dB after 20; the weight
  sets that against the 7 dB spread of talkers around a fixed start.
- Loud-frame guard. A frame that plays over -12 dBFS (RMS over the frame) takes the gain at once to where that frame
  would play at -12 dBFS. The change eases in over the next frame (20 ms), so that frame still plays a little over: a
  steady -18 dBFS sine opened at +8 dB reads -10.00, -10.94 and -12.00 dBFS over its first three frames, and a later,
  louder frame plays over again before its own cut. Peaks stay held at -1 dBFS. The loudest frame is then held: a frame
  within 6 dB of it renews the hold, and after 200 ms of sound with nothing near it (10 frames at or over the absolute
  floor; silence does not count) the held level eases 1 dB a frame and comes to rest within 6 dB over the sound that
  follows. A louder frame takes the hold at once. No startup step puts the held level over -12 dBFS, and the burst
  fallback stops there too. Until the first voiced run commits, the gain returns 1 dB a frame to the gain the reception
  opened at (+8 dB, the remembered gain, or the fixed gain when `-g N` was just left), as far as the held level allows.
  A pop, a bump or one shouted syllable early in a transmission is not the talker's level: on the recording a two-frame
  pop 0.2 s into a transmission cut a remembered talker (opened at +11.8 dB) to -3.6 dB, and with the loudest frame kept
  for the whole reception the gain stayed there for 3.2 s, until its 20th voiced frame, 13-15 dB too quiet and 7.6 dB
  quieter than the 2 dB steps from +4 dB had played it. That cap held 1.14% of the recording's speech frames more than
  6 dB under their transmission's needed gain (five transmissions); with the hold, 0.26%. The cost: a loud sound that
  never forms a voiced run and pauses for more than 200 ms of quieter sound comes back up to the opening gain, so its
  next onset plays loud for a frame again. Two other ways were measured and dropped. No cap on startup steps at all gave
  the same gain on the recording but worse corpus numbers at +1 s (85.4% of files within 6 dB, 90th percentile 7.6 dB).
  Easing the burst fallback's three loudest levels as well lifted the two quietest calls by 1-4 dB, but would let a pop
  followed by steady noise raise the fallback's floor with no new burst.
- Burst fallback. The reception keeps its three loudest frames at or over -70 dBFS; they never ease. A quieter frame
  that is not silence does not enter them but is judged against the third loudest like any other. Three frames in a
  row within 6 dB of the third loudest arm a burst, and a frame 12 dB or more under it completes one. A frame of
  digital silence (under the AGC's absolute floor, -84 dBFS on digital voice) is a low frame too: it completes an
  armed burst and ends a run of high frames, and does nothing else (it does not age the held loud frame and never
  raises the gain). Frames the AGC does not learn from count as neither. Once a burst has completed, the gain rises
  1 dB on each frame of sound until the third loudest frame plays at -17 dBFS, never past the guard's held limit, and
  startup steps stay over that floor. Steady noise, a tone, a step out of silence and short blips between silences
  never complete a burst. Counting silence changes no output sample on the recording or the corpus.
- Talker memory (`voice_level.c`, not the AGC). 64 radios, by protocol family and radio ID, the least recently stored or
  applied one replaced first, for the run only. A reception whose estimate was established stores its settled gain; a
  radio heard before moves half way to it. The first frame that names a remembered radio before anything has committed
  opens the reception at its gain: at once on the reception's first frame, over one frame later (a P25 Phase 1 source
  arrives about 180 ms in). A radio is not on both slots at once, so whenever a slot newly names a radio (its first
  source, or a change of source) and the other slot holds the same radio's last reception, settled and not yet stored
  (two-slot TDMA, nothing reset between), that reception is over: it is stored then, once, and its slot stores nothing
  more when it starts over. This happens also when the ID arrives after speech has committed; only reopening the
  reception at the remembered gain needs the first naming before any commit. Stored later, at the first slot's own
  reset, the old reception's half step would come after the newer one's. On the recording nine receptions were stored
  this way (nine times a radio's transmission ended on one slot and its next began on the other with nothing reset
  between); two of those radios had no entry yet and would have opened at +8 dB where they needed +1.4 and +26.8 dB. The
  same radio's last gain predicted its next transmission to 4.3 dB rms, a fixed start to 9.4 dB.

The decoder's frames were recorded before the AGC and replayed through the old and the new code (150 transmissions of
0.6 s or more, the recording's radio IDs included, so with the talker memory; each transmission's level is the P.56
level of its speech). The production voice level, replayed over the recording's 27,918 frames, gives the measuring
code's output on every frame, and with the acquisition stage off the old decoder's:

| | 2 dB steps from +4 dB | now |
| --- | --- | --- |
| transmissions more than 6 dB under -20 dBFS | 20 | 3 |
| more than 10 dB under | 12 | 1 |
| more than 4 dB over | 3 | 5 |
| more than 6 dB over | 0 | 3 |
| speech time played more than 6 dB too quiet | 8.1% | 2.6% |
| speech time played more than 6 dB too loud | 0.7% | 1.5% |
| spread of the transmissions' levels (standard deviation) | 6.0 dB | 2.7 dB |

The same 150 transmissions' MBE captures played through the built decoder with `-r` (the files carry no radio IDs, so
no talker memory), each call's whole-output P.56 level:

| | 2 dB steps from +4 dB | now |
| --- | --- | --- |
| more than 6 dB under -20 dBFS | 19 | 7 |
| more than 10 dB under | 12 | 4 |
| more than 4 dB over | 2 | 5 |
| more than 6 dB over | 0 | 2 |
| quietest call | -47.6 dBFS | -35.4 dBFS |
| median | -19.9 dBFS | -19.3 dBFS |
| spread (standard deviation) | 6.0 dB | 3.3 dB |

The price is a few more transmissions over the target: a loud talker heard for the first time, and sounds before the
speech that the burst fallback lifts (`docs/cli.md`, "What the automatic gains cannot do"). `DSP_SPEECH_AGC` holds the
stage bit for bit on every frame (startup law, guard with its held level and return, burst fallback with digital
silence and frames that do not learn, `dsd_speech_agc_open_at()` and the settled gain) and the stage off against the
unchanged law. Its cases include a pop then quieter sound (with and without digital silence between), a loud unvoiced
talker whose cut stays, the return stopping at the first commit, a pop eased before a talker's first voiced run, the
held level coming to rest within 6 dB, the burst fallback after a pop, leaving fixed mode, a pop with the stage off,
bursts that end in digital silence (`test_acq_silence_completes_bursts`), two-frame blips between silences that never
add up to a burst, with the pauses as silence and as frames that do not learn (`test_acq_silence_ends_high_run`), and
an `open_at()` ramp started partway through a frame, which runs one frame's length from the call unless that frame's
decision moves the gain's target: a voiced frame or noise that moves nothing keeps it, a guard cut or a first step at
a commit starts a new ramp (`test_open_at_mid_frame`, `test_open_at_mid_frame_learning`; the digital chain opens
between frames, so nothing it plays changed). `CORE_VOICE_LEVEL` holds the
opening gain and the talker memory, `DECODE_MBE_SPEECH_LEVEL_QUIET` a quiet, rough-voiced talker end to end, and the
`DECODE_IQ_SPEECH_LEVEL_*` cases the off-air excerpts ("Speech level parity" above).

### Analog monitor audio checks

The `DECODE_IQ_ANALOG_*` audio cases (CTest labels `iq-decode` and `analog`, radio builds only) check what the analog
FM monitor lets a listener hear; the received-tone cases `DECODE_IQ_ANALOG_CTCSS_*` and `DECODE_IQ_ANALOG_DCS_*` carry
the same labels and match a log line, and `DECODE_IQ_ANALOG_REAL_CTCSS_*`, `DECODE_IQ_ANALOG_DCS_023N_HOST` and
`DECODE_IQ_ANALOG_DCS_023I_HOST` also read the received tone or code through this host (see
[Received tone (CTCSS) on the analog monitor](#received-tone-ctcss-on-the-analog-monitor) and
[Received code (DCS) on the analog monitor](#received-code-dcs-on-the-analog-monitor)).
`iq_decode_check.cmake` can only match log lines, and the `-6` WAV is taken before the monitor's filters, gain stage
and squelch gate, so neither can say whether the monitor produced the right audio. The
cases therefore run `dsd-neo_test_analog_replay` (`tests/engine/analog_replay.c`) as `DSD_BIN` through the unchanged
checker (the negative controls below through their own). The host runs the real engine on the arguments `dsd-neo` would
get. From its lifecycle start hook, which runs after the engine has installed its hooks and opened (no) audio output, it
switches the monitor's UDP output on and replaces the UDP analog hook with a capture. It also wraps the RTL stream read
hook, so it knows how much of the stream the decoder has consumed: muted or squelched blocks never reach the audio hook,
so the stream position is the only clock that says when audio started, or that a run with no audio ran at all. Each read
is converted to milliseconds at the output rate in force when it was made. No product code is involved.

```sh
ctest --preset dev-debug -L analog --output-on-failure
build/dev-debug/tests/dsd-neo_test_analog_replay --frontend none -fA --iq-replay \
    tests/fixtures/iq/nfm_tone_synth.iq.json -o null --analog-expect-tone-hz 1000 --analog-probe-hz 12500
```

The host removes its own `--analog-*` options (either `--opt VALUE` or `--opt=VALUE`) before the rest reach the CLI
parser; any other `--analog-*` argument goes to `dsd-neo` unchanged, so the prefix stays free for real options. Each
audio block is scored as delivered, after the voice band-pass and the gain stage (the AGC by default, or a fixed gain
with `-n N`). A block is 20 ms of an RTL stream or I/Q replay at its output rate, or 960 samples of audio input at its
rate (20 ms at 48 kHz); either reaches the sink at 48 kHz (issue #633). The host scores the audio at the sink rate and
keeps stream time at the monitor's rate. A block
at another rate arrives in writes of at most 960 samples, all at one stream position; the host takes them as one block
and scores it whole, so the spectral windows and stream times do not depend on how it was cut
(`dsd-neo_test_analog_replay --analog-selftest`, CTest `ANALOG_REPLAY_SELFTEST`, checks a block scores the same in one
write or two).

| Option | Measures |
| --- | --- |
| `--analog-expect-tone-hz HZ` | Fits a sinusoid at `HZ` to every block: `tone_dbfs`, and `tone_snr_db` as the fitted energy over everything else. It is also the reference for `dbc`. |
| `--analog-min-snr-db DB` | Lower bound on `tone_snr_db`. |
| `--analog-min-total-ms MS`, `--analog-max-total-ms MS` | Stream time the decoder consumed (`total_ms`), whether or not any audio came out. A stalled or empty replay fails the lower bound. |
| `--analog-min-captured-ms MS` | Audio the monitor delivered at all, i.e. with the gate open. A stalled or shortened replay fails it. |
| `--analog-min-audible-ms MS`, `--analog-max-audible-ms MS` | Blocks whose RMS is at or above the audible level (`--analog-audible-dbfs`, default -50 dBFS). |
| `--analog-min-first-audible-ms MS`, `--analog-max-first-audible-ms MS` | Stream time where the first audible block starts. Fails when nothing is audible. |
| `--analog-min-last-audible-ms MS`, `--analog-max-last-audible-ms MS` | Stream time where the last audible block ends (`last_audible_ms`). Fails when nothing is audible. With first-audible and audible-ms bounds that pin exact blocks, it pins a gate's closing edge and that no block between the edges is missing. |
| `--analog-min-inband-db DB` | 300-3000 Hz energy over 3400-6000 Hz energy, Hann-windowed per block. |
| `--analog-min-rms-dbfs DB`, `--analog-max-rms-dbfs DB` | RMS level of all delivered audio (`rms_dbfs`). |
| `--analog-min-p56-dbfs DB`, `--analog-max-p56-dbfs DB` | Active speech level (ITU-T P.56 method B, `tests/test_support/p56.h`) of all delivered audio at the sink rate (`p56_dbfs`, printed only with one of these bounds). |
| `--analog-max-peak-dbfs DB` | Largest delivered sample (`peak_dbfs`). |
| `--analog-max-clip N` | Samples at int16 full scale. |
| `--analog-probe-hz HZ` | Level at `HZ` (Hann-windowed Goertzel), repeatable up to 8 frequencies: `dbfs`, and `dbc` against the expected tone. |
| `--analog-probe-{min,max}-{dbc,dbfs} HZ:DB` | Bounds on a probe's level; each also adds the probe. |
| `--analog-max-tone-lock-ms MS` | Upper bound on `tone_lock_ms`, the stream time of the first received-tone lock. Fails as not measured when no tone locked. |
| `--analog-max-delivery-error-pct PCT` | How far the length of the delivered audio strays from the input its blocks span, at the sink rate (issue #633). Measured on audio input, where each block spans 960 samples at the monitor's rate; fails as not measured otherwise. |
| `--analog-raw-wav-min-rms-dbfs DB` | Lower bound on the RMS level of the run's `-6` raw WAV (issue #643), which this option has the host record: it adds `-6 FILE` for a private temporary file, reads the WAV back when live processing ends (closing it first, which the engine would only do after the stop hook), prints `ANALOG RAW WAV: frames=N rate_hz=R rms_dbfs=X peak_dbfs=Y clip=C` after the `ANALOG METRIC:` line, and removes the file at exit. Fails as not measured when the WAV holds no frames. |
| `--analog-scan-row ROW` | Enter row `ROW` of the `-C` channel map before the replay, the way the conventional scanner commits it (its class, then its own options), and print `Scan row applied: ROW <class>; width <W>; squelch <S>`, each with `(row)` when the row sets it. I/Q replay cannot retune, so one row is all a run visits (issue #526). |
| `--analog-synth-pauses SEED` | Make the NFM recording cases' capture at run time (issue #756) and replay it: five voice-like bursts with pauses of 0.3, 0.6, 1.5 and 3.0 s between them, 0.8 s of noise after the last; see [NFM recordings through pauses](#nfm-recordings-through-pauses-issue-756). The case names no `--iq-replay` of its own (the host refuses one). With `-P` the host also prints an `ANALOG CALL ROW: start=S end=E tone=T` line per analog history row after the run (`T` the row's tone as its text names it, such as `CTCSS 100.0 Hz`, or `none`). |
| `--analog-synth-burst RATE_HZ:DSP_KHZ:BASE` | Make an idle channel with one NFM burst at run time (issue #899) and replay it: 3.0 s of white noise at `RATE_HZ` (3 LSB a component), the burst from 1.0 to 2.0 s at 25 dB over the noise the channel can pass, 700 and 1300 Hz at up to 1.5 kHz deviation, and a sidecar that records `DSP_KHZ` through `BASE` half-band decimation (post 1), so the replay runs the multi-pass chain a dongle at that rate runs. `BASE` is a power of two dividing `RATE_HZ`. The case names no `--iq-replay` of its own, and the option takes no other one that makes or replaces the input. |
| `--analog-gap-join AT_MS:GAP_MS:FIXTURE:THEN_MS` | Replay the first `AT_MS` of the `--iq-replay` capture, a `GAP_MS` gap in the radio stream as a capture records a USB recovery (a `RETUNE` to the same centre, the gap's samples as a `MUTE` and a `RESET`, each `usb_recovery`), then the first `THEN_MS` of `FIXTURE`, another committed 48 kHz capture named without `.iq.json` and found by its directory entry in `tests/fixtures/iq`, never as a path (issue #667). The joined copy goes to the private directory, as the scaled copy does, and no fixture is committed. |
| `--analog-scene NAME` | Make one of the host's scenes at run time and take it as the input (issue #668): bursts of voice-band noise that never repeats, so each recording can be found in it; see [Where an NFM recording starts](#where-an-nfm-recording-starts-issue-668). The `pcm` and `udp` scenes need `--analog-pcm-tap RATE` for their rate. With `-P` and `--wav-journal` the host reads every published recording after the run and prints `ANALOG RECORDING: n=N burst=B score=S start_ms=X audio_ms=Y ms=L`. |
| `--analog-record-{min,max}-start-ms MS` | Bounds on `start_ms`, where each recording's first sample was against its burst's start (negative: before it). |
| `--analog-record-{min,max}-audio-ms MS` | Bounds on `audio_ms`, where its first sample that is not 0 was. |
| `--analog-record-min-level R` | Lower bound, 0 to 1, on how far each recording's level dips over its burst's first 300 ms: in 2.5 ms windows, the recording's RMS over the scene voice's RMS in the same window, the smallest against their median. The host prints `ANALOG LEVEL: n=N min=R`. |
| `--analog-keep-output` | Keep the session's own output settings instead of capturing the monitor (issue #668): with `-o null` the output stays muted. The host prints `ANALOG OUTPUT: audio_out=A type=T played=N` and fails unless the output is off and nothing reached it. |
| `--analog-audio-out FILE` | Write every block the monitor delivered to `FILE` as native float32 samples (full scale 1.0) at the analog sink rate, and print `ANALOG AUDIO OUT: rate_hz=R samples=N`; a file that cannot be written fails the run (issue #834). `tools/scan_quiet_reception.py` scores its NFM voice rows (a multitone's audio S/N) from it. Pinned by `DECODE_IQ_ANALOG_AUDIO_OUT` (1480 ms captured, 71040 samples at 48 kHz), `DECODE_IQ_ANALOG_AUDIO_OUT_LEVEL` (the file read back: one float32 per sample, its RMS the `ANALOG METRIC` line's `rms_dbfs` within 0.01 dB) and `DECODE_IQ_ANALOG_NEG_AUDIO_OUT_UNWRITABLE`. |
| `--analog-iq-gain-db DB` | Replay a copy of the capture with every sample scaled by `DB` about the cu8 midpoint: the same air, noise included, as a receiver with that much more (or less) gain records it. It works on the committed fixtures only (`tests/fixtures/iq`, opened by their directory entries there, never by a path from the command line or a sidecar). The copy goes to a private temporary directory the host removes at exit, and the host prints `capture scaled by +10.0 dB, N of M bytes clipped`; it stops (exit 2) when more than one byte in a thousand would clip, or when the capture is not a committed fixture. The auto squelch's `_HOT` cases use it, so a hotter receiver costs no committed fixture. |

A case that expects silence (a muted or rejected transmission) pairs `--analog-max-audible-ms 0` with
`--analog-min-total-ms`: silence alone is also what a replay that stalled or never started produces.

The tone fit and the probes work on one 20 ms block at a time: 960 samples at 48 kHz, so 50 Hz bins, a Hann
equivalent noise bandwidth of about 75 Hz and a main lobe of +/-100 Hz. Frequencies closer than about 100 Hz are not
resolved, and the host warns when a probe sits that close to the expected tone or to another probe (a probe exactly
on the tone is a deliberate cross-check and passes quietly). A probe reads the energy within that bandwidth, not a
single line: on noise it measures the noise density there, and on an FM-modulated beat mainly its carrier line, not
the beat's total power. On `nfm_ctcss_real` under `-v 0`, a 173.8 Hz probe reads -1.1 dBc against the 151.4 Hz tone,
and all of it is leakage of that tone: the 173.8 Hz neighbour sits 12.5 kHz away, where the channel filter rejects
it. Sub-audible tones 20-30 Hz apart need a longer, phase-continuous window than this host has.

When live processing ends the host prints `ANALOG METRIC:` (`rate_hz`, `total_ms`, `captured_ms`, `audible_ms`,
`first_audible_ms`, `rms_dbfs`, `p56_dbfs` with a P.56 bound, `peak_dbfs`, `clip`, `inband_db`, `tone_hz`,
`tone_dbfs`, `tone_snr_db`, and the received-tone fields `tone`, `tone_lock_ms` and `tone_lock_pct` described under
[Analog A/B](#analog-ab); `NA` where a value was not measured), on a radio input whose stream ran a dynamic squelch
`ANALOG SQUELCH: tracker_ms=MS noise_ms=MS state=NAME` (issue #899: stream time read while the floor tracker ran, AUTO
or NOISE run as AUTO, and while the noise squelch ran, and the tracker's floor state after the last such read:
`learning`, `known`, `seeded` or `provisional`), the `ANALOG RAW WAV:` line when the run recorded one, one
`ANALOG PROBE:` line per probe, and then `ANALOG AUDIO OK`, or one `ANALOG AUDIO FAIL:` line per missed bound
and exit status 1. Without bounds it only reports, which is how `tools/replay_ab.sh --metric analog` uses it. Every
bound is absolute and per case, so "narrower is cleaner" becomes two cases with their own limits, not a comparison
between runs. Measured on the commit that added them:

| Case | Fixture | Measured (default monitor filters) | Bounds |
| --- | --- | --- | --- |
| `DECODE_IQ_ANALOG_NFM_TONE` | `nfm_tone_synth` | tone SNR 27.3 dB (the speech AGC moves the gain while it turns the tone away, see below), in-band 52.3 dB, RMS -13.63 dBFS, peak -3.01 dBFS, audible 1480 of 1480 ms from 0 ms, no clipping; a 1 kHz probe reads 0.01 dBc | SNR ≥ 25, captured and audible ≥ 1400 ms, first audible ≤ 100 ms, in-band ≥ 45, RMS -14.63 to -12.63 dBFS and peak ≤ -2.5 dBFS, clip 0, 1 kHz probe within ±1 dBc |
| `DECODE_IQ_ANALOG_NFM_TONE_FIXED50` | `nfm_tone_synth`, `-n 50` | RMS -15.1 dBFS, peak -11.6 dBFS: the fixed gain's calibration (the reference signal at -12 dBFS peak, -15 dBFS RMS), with the 0.87 dB the default 75 us de-emphasis takes off 1 kHz made up at the gain stage (issue #518 B8; -15.9 before) | RMS -15.2 to -14.8 dBFS, captured ≥ 1400 ms, clip 0 |
| `DECODE_IQ_ANALOG_NFM_TONE_FIXED50_DEEMPH_OFF`, `_50`, `_NFM` | `NFM_TONE_FIXED50` under `DSD_NEO_DEEMPH=off`, `50` and `nfm` (750 us) | RMS -15.1 dBFS under each: the calibration holds whatever the de-emphasis (B9: 750 us read -28.7, 50 us -15.5) | `NFM_TONE_FIXED50`'s bounds |
| `DECODE_IQ_ANALOG_NFM_ADJACENT` | `nfm_adjacent_synth`, `-v 0 -n 50` | tone SNR 36.6 dB; 12.5 kHz probe -76.6 dBc | SNR ≥ 30, captured ≥ 1400 ms, 12.5 kHz ≤ -40 dBc |
| `DECODE_IQ_ANALOG_NFM_TONE_8K` | `nfm_tone_synth`, `-v 0 -n 50 --nfm-bandwidth-hz 8000` | tone SNR 28.0 dB (the 8 kHz channel trims the 3 kHz-deviation sidebands), in-band 40.8 dB, RMS -15.1 dBFS, 1 kHz tone -15.1 dBFS; 12.5 kHz probe -92.7 dBc | SNR ≥ 22, in-band ≥ 36, captured and audible ≥ 1400 ms, first audible ≤ 100 ms, RMS -22 to -10 dBFS, clip 0, the 1 kHz tone at -16.5 to -13.5 dBFS, and 12.5 kHz ≤ -86 dBc (the default width reads -78.4) |
| `DECODE_IQ_ANALOG_NFM_TONE_16K` | `nfm_tone_synth`, `-v 0 -n 50 --nfm-bandwidth-hz 16000` | measures the same as the default: tone SNR 36.8 dB, in-band 42.7 dB, 1 kHz tone -15.0 dBFS | `NFM_TONE_8K`'s level bounds with SNR ≥ 36, which neither other width meets, and in-band ≥ 40 |
| `DECODE_IQ_ANALOG_NFM_TONE_25K` | `nfm_tone_synth`, `-v 0 -n 50 --nfm-bandwidth-hz=25000` | tone SNR 35.0 dB (more receiver noise in the wider channel), in-band 42.6 dB, RMS -15.0 dBFS, 1 kHz tone -15.0 dBFS; 12.5 kHz probe -60.6 dBc | `NFM_TONE_8K`'s level bounds with SNR ≥ 30, in-band ≥ 36, and 12.5 kHz ≥ -70 dBc (the default width reads -78.4) |
| `DECODE_IQ_ANALOG_NFM_BW_8K` | `nfm_adjacent_synth`, `-v 0 -n 50 --nfm-bandwidth-hz 8000` | tone SNR 28.0 dB; 12.5 kHz probe -92.6 dBc | SNR ≥ 22, captured ≥ 1400 ms, 12.5 kHz ≤ -86 dBc (the default width reads -76.6) |
| `DECODE_IQ_ANALOG_NFM_BW_25K` | `nfm_adjacent_synth`, `-v 0 -n 50 --nfm-bandwidth-hz 25000` | the neighbour is in the passband: 12.5 kHz probe -19.9 dBc, tone SNR 8.2 dB (the beat counts as noise), tone level -15.0 dBFS | captured ≥ 1400 ms, 12.5 kHz ≥ -30 dBc, 1 kHz level -17 to -13 dBFS |
| `DECODE_IQ_SCAN_NFM_TONE` | `nfm_adjacent_synth` through an `nfm` map row with `--nfm-bandwidth-hz 12500` on a `-fa -v 0 -n 50` session (`--analog-scan-row 0`) | tone SNR 37.4 dB; 12.5 kHz probe -97.3 dBc (the same row without a width: 36.6 dB, -76.6 dBc) | row banner with `width 12.5 kHz (row)`, SNR ≥ 30, captured ≥ 1400 ms, 12.5 kHz ≤ -86 dBc |
| `DECODE_IQ_SCAN_AM_TONE` | `am_tone_synth` through an `am` map row with `--am-bandwidth-hz 8333` on a `-fa` session (`--analog-scan-row 0`) | tone SNR 30.1 dB, in-band 43.1 dB, RMS -16.07 dBFS, audible 1480 of 1480 ms from 0 ms, no clipping (the wider channel lets in more noise than `-fM`'s 6 kHz default, in-band 50.4 dB); the FM monitor finds no tone there, so the tone is the AM detector's | row banner with `width 8.333 kHz (row)`, SNR ≥ 25, captured and audible ≥ 1400 ms, in-band ≥ 36, `AM_TONE`'s level window, clip 0 |
| `DECODE_IQ_SCAN_AM_WIDTH` | `am_adjacent_synth` through an `am` map row with `--am-bandwidth-hz 20000` (`--analog-scan-row 1`), `-v 0 -n 50` | 8333 Hz probe +0.3 dBc (row 0's 8.333 kHz: -93.2 dBc; `-fM`'s 6 kHz default: -103.5 dBc) | row banner with `width 20 kHz (row)`, captured ≥ 1400 ms, 8333 Hz ≥ -10 dBc, which fails if the row's width does not apply |
| `DECODE_IQ_SCAN_AM_SQUELCH_STEADY_CARRIER` | `am_airband_real` through an `am` map row with `--squelch-db -20` (the carrier reads about -13 dB) | captured 7980 of 8000 ms: the carrier, measured whole, holds the gate open throughout (the pooled-mean measurement, which reads an 0 Hz carrier as A²(1 - sin 2φ)/4, let 5940 ms through, chopped; at -18 dB 4580 ms, at -16 dB 2720 ms) | captured ≥ 7800 ms |
| `DECODE_IQ_ANALOG_SILENT_STREAM_TIME` | `nfm_tone_synth` under `-fi` (monitor off) | total 1500 ms, no audio at all | audible 0 ms, total 1400 to 1600 ms |
| `DECODE_IQ_ANALOG_NFM_REAL_CTCSS_SMOKE` | `nfm_ctcss_real`, `-n 50`, audible from -40 dBFS | captured 6000 ms, audible 4360 ms, in-band 18.4 dB, RMS -31.9 dBFS, P.56 -31.90 dBFS | captured ≥ 5800, audible ≥ 3500, in-band ≥ 14, RMS ≤ -25 dBFS, P.56 -32.90 to -30.90 dBFS |
| `DECODE_IQ_ANALOG_NFM_REAL_SQUELCH_A_SMOKE` | `nfm_squelch_real_a`, `-n 50`, audible from -40 dBFS | captured 4000 ms, audible 1820 ms from 460 ms, in-band 23.7 dB, P.56 -29.31 dBFS | captured ≥ 3900, audible ≥ 1200, first audible 250 to 1000 ms, in-band ≥ 18, P.56 -30.31 to -28.31 dBFS |
| `DECODE_IQ_ANALOG_NFM_REAL_SQUELCH_B_SMOKE` | `nfm_squelch_real_b`, `-n 50`, audible from -40 dBFS | captured 4000 ms, audible 3180 ms, in-band 25.5 dB, P.56 -26.71 dBFS | captured ≥ 3900, audible ≥ 2500, in-band ≥ 20, P.56 -27.71 to -25.71 dBFS |
| `DECODE_IQ_ANALOG_PARITY_NFM_REAL` | `nfm_ctcss_real` under `-fA` (default chain) | P.56 active level -19.01 dBFS (RMS -19.11), no clipping: toward the speech AGC's -20 dBFS target from -31.90 at `-n 50` | captured ≥ 5800, P.56 -20.01 to -18.01 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_PARITY_NFM_SQUELCH_A` | `nfm_squelch_real_a` under `-fA` (default chain) | P.56 -21.96 dBFS, no clipping; -29.31 at `-n 50` | captured ≥ 3900, P.56 -22.96 to -20.96 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_PARITY_NFM_SQUELCH_B` | `nfm_squelch_real_b` under `-fA` (default chain) | P.56 -18.22 dBFS, no clipping; -26.71 at `-n 50` | captured ≥ 3900, P.56 -19.22 to -17.22 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_PARITY_NFM_REAL_DEEMPH_NFM` | `nfm_ctcss_real` under `-fA` and `DSD_NEO_DEEMPH=nfm` | P.56 -19.60 dBFS, no clipping: the coloured-noise veto leaves real speech levelled (-23.25 dBFS without it at the first constants) | captured ≥ 5800, P.56 -20.60 to -18.60 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_PARITY_AM_REAL` | `am_airband_real` under `-fM` (default chain) | P.56 -18.42 dBFS, no clipping; -18.12 at `-n 50` (already within 2 dB of the target) | captured ≥ 7800, P.56 -19.42 to -17.42 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_NOISE_FLOOR_EASED` | `noise_floor` under `-fA` (default chain, open squelch), audible from -28 dBFS | open-squelch noise, no speech: the attenuator eases it from about -8.4 dBFS RMS (the start gain, its peaks held at -1 dBFS by the limiter) toward -32 dBFS from the first frame, since nothing has been learned; audible 4140 ms, the last audible block ends at 4220 ms, -32.9 dBFS RMS from 4.5 s on (B2: the old AGC held it at -21.1 dBFS RMS throughout) | captured ≥ 9800, last audible 2000 to 4500 ms, clip 0 |
| `DECODE_IQ_ANALOG_NOISE_FLOOR_EASED_DEEMPH_NFM` | `noise_floor` under `-fA` and `DSD_NEO_DEEMPH=nfm` (750 us), audible from -26 dBFS | the same easing under the heaviest de-emphasis, about 2 dB louder (the gain stage makes up the de-emphasis): audible 3920 ms, the last audible block ends at 4060 ms. Without the analog AGC's coloured-noise veto a few percent of the noise's frames pass the pitch cue, and it plays at -10.0 dBFS RMS throughout | captured ≥ 9800, last audible 2000 to 4500 ms, clip 0 |
| `DECODE_IQ_ANALOG_NOISE_FIXED50_DEEMPH_NFM` | `noise_floor` under `-fA -n 50` and `DSD_NEO_DEEMPH=nfm` | RMS -10.92 dBFS, peak -1.00 dBFS, no clipping: a fixed gain keeps the speech AGC's limiter | captured ≥ 9800, peak ≤ -0.9 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_RAW_WAV_NFM_REAL` | `nfm_ctcss_real` under `-fA`, the `-6` raw WAV (issue #643) | raw WAV RMS -28.9 dBFS, peak -13.9 dBFS, no clipping: the monitor's 1/pi-scale samples at the level a PCM input at the reference has (before the fix: every sample 0) | raw WAV RMS ≥ -32 dBFS |
| `DECODE_IQ_ANALOG_RAW_WAV_AM_REAL` | `am_airband_real` under `-fM`, the `-6` raw WAV | raw WAV RMS -18.3 dBFS, peak -4.5 dBFS, no clipping (before the fix: -117.8 dBFS, samples of -1, 0 and 1) | raw WAV RMS ≥ -21.5 dBFS |
| `DECODE_IQ_ANALOG_SOURCE_MONITOR_FIXED` | `p25p1_c4fm_vc` under `-fs -8 -n 50` (the source monitor during digital decoding) | captured 3000 ms, peak -9.9 dBFS, no clipping (main: 141440 clipped samples, -0.03 dBFS RMS) | captured ≥ 2900, peak ≤ -6 dBFS, clip 0 |
| `DECODE_IQ_ANALOG_NO_MOD_AUTO_SWITCH` | `am_airband_real` under `-fA` (monitor path only, not AM reception) | total and captured 8000 ms, no CQPSK symbols (before the fix: total 751 ms, captured 0 to 20 ms, CQPSK warning) | captured ≥ 7800 ms, total 7800 to 8200 ms |
| `DECODE_IQ_ANALOG_REAL_CTCSS_1514` | `nfm_ctcss_real` | tone 151.4, first lock at 300 ms, locked 88.67% | tone lock ≤ 400 ms; tone 151.4 and no other tone logged |
| `DECODE_IQ_ANALOG_REAL_CTCSS_NOFALSE_SQUELCH_A`, `_B`, `_AM` | `nfm_squelch_real_a`, `nfm_squelch_real_b`, `am_airband_real` | `none` verdict, no tone, locked 0.00% | `none` logged, `tone=NA`, 0.00% locked, no tone logged |
| `DECODE_IQ_ANALOG_AM_TONE` | `am_tone_synth` under `-fM` | tone SNR 30.1 dB, in-band 50.4 dB, RMS -16.07 dBFS, peak -10.11 dBFS, audible 1480 of 1480 ms from 0 ms, no clipping; a 1 kHz probe reads 0.00 dBc | SNR ≥ 25, captured and audible ≥ 1400 ms, first audible ≤ 100 ms, in-band ≥ 40, RMS -17.07 to -15.07 dBFS and peak ≤ -9.6 dBFS, clip 0, 1 kHz probe within ±1 dBc |
| `DECODE_IQ_ANALOG_AM_TONE_FIXED50` | `am_tone_synth` under `-fM -n 50` | RMS -15.0 dBFS, peak -11.5 dBFS | RMS -16 to -14 dBFS, captured ≥ 1400 ms, clip 0 |
| `DECODE_IQ_ANALOG_AM_ADJ_6K` | `am_adjacent_synth` under `-fM -v 0 -n 50` (6 kHz default) | tone SNR 31.9 dB; 8333 Hz probe -103.5 dBc | SNR ≥ 25, captured ≥ 1400 ms, 8333 Hz ≤ -40 dBc |
| `DECODE_IQ_ANALOG_AM_ADJ_20K` | `am_adjacent_synth` under `-fM -v 0 -n 50 --am-bandwidth-hz 20000` | 8333 Hz probe +0.3 dBc (tone SNR -0.4 dB: the beat dominates) | captured ≥ 1400 ms, 8333 Hz ≥ -10 dBc |
| `DECODE_IQ_ANALOG_AM_REAL` | `am_airband_real` under `-fM -n 50`, audible from -40 dBFS | captured 8000 ms, audible 5720 ms, in-band 34.4 dB, RMS -18.6 dBFS, P.56 -18.12 dBFS, no clipping | captured ≥ 7800, audible ≥ 4500, in-band ≥ 28, RMS -24 to -13 dBFS, P.56 -19.12 to -17.12 dBFS, clip 0; no `Received tone:` logged |
| `DECODE_IQ_ANALOG_POLICY_ALLOW_MATCH` | `nfm_ctcss_synth_1000`, `--tone-allow 100.0` | first audible 280 ms (the tone locks at 300 ms, within the read that crosses it), audible 1720 of 2000 ms; `Tone filter: allowed (CTCSS 100.0 Hz)` | first audible 100 to 400 ms, audible ≥ 1600, total ≥ 1900; no `rejected` or `pending` line |
| `DECODE_IQ_ANALOG_POLICY_ALLOW_NOTONE` | `nfm_notone_synth`, `--tone-allow 100.0` | audible 0 of 2000 ms; `Tone filter: rejected (no tone)` | audible 0, total 1900 to 2100 ms; no `allowed` line |
| `DECODE_IQ_ANALOG_POLICY_BLOCK_NOTONE` | `nfm_notone_synth`, `--tone-block 100.0` | first audible 800 ms (the window's end), audible 1200 ms; `Tone filter: allowed (no tone)` | first audible 780 to 860 ms, audible ≥ 1100, total ≥ 1900; no `rejected` line |
| `DECODE_IQ_ANALOG_POLICY_BLOCK_DCS` | `nfm_dcs_synth_023n`, `--tone-block D023N` | audible 0 of 2000 ms; `Tone filter: rejected (DCS D023N / D047I)` | audible 0, total 1900 to 2100 ms; no `allowed` line |
| `DECODE_IQ_ANALOG_POLICY_ALLOW_DCS_ALIAS` | `nfm_dcs_synth_023i`, `--tone-allow D023I` | first audible 340 ms, audible 1660 ms; `Tone filter: allowed (DCS D047N / D023I)`: the listed spelling matches the signal the detector names D047N | first audible ≤ 600 ms, audible ≥ 1300, total ≥ 1900; no `rejected` line |
| `DECODE_IQ_ANALOG_REAL_CTCSS_POLICY` | `nfm_ctcss_real`, `--tone-allow 151.4` | first audible 280 ms, audible 5320 of 6000 ms: muted again over the reverse burst and tone gap at 3.7-4.0 s (`Tone filter: pending (tone lost)`) until the tone locks again | first audible 100 to 400 ms, audible ≥ 4500, total ≥ 5800; no `rejected` line |

Every `-fA` case in the table also fails if the host warns that the front end delivered CQPSK symbols instead of
monitor audio (see the `am_airband_real` note above).

The tone filter cases (`DECODE_IQ_ANALOG_POLICY_*` and `DECODE_IQ_ANALOG_REAL_CTCSS_POLICY`, issue #527) read the
filter's mute through the first-audible and audible-time metrics, and every never-audible case pairs its 0 ms bound with
stream time, so a replay that delivered nothing could not pass. Two unit tests sit under them. `DSP_ANALOG_TONE_POLICY`
drives the verdict state machine (`src/dsp/analog_tone_policy.c`) with no audio and no clock: each read is a
publication built as the tap would publish it (carrier, detector state, locked tone or code, the DCS candidate) plus the
samples and rate it covered, so the 800 ms window, its DCS extension and every transition are pinned in sample time,
the window's end to the read that crosses it at several rates and read sizes. `DSP_SYMBOL_REPLAY` covers the sink the
verdict gates: both live outputs muted together while a check runs or after a rejection, the `-6` raw WAV ungated, the
output with the filter off byte-identical to a session without one, the AM and `-8` monitors judging nothing, the
`Tone filter:` log lines, a changed policy's fresh check included, and the -Y hangtime stamp, which only traffic the
policy passes leaves (no-tone bursts shorter than the window stamp nothing). What the scanners do with a check is
engine-side. `ENGINE_NO_CARRIER_RESET` cannot run the monitor block (the DSP test seam is not linked into the engine
test), so it feeds such bursts through the real tap and sets the `-Y` hangtime anchor itself, to where the monitor's
stamp leaves it, and checks the step rule against it on the decode clock's TEST source, held at each whole second it
checks (see [Decode time in unit tests](#decode-time-in-unit-tests)): with a burst in every second of `-t`, the pass at
`-t` after the row's landing holds and the pass a second later steps, and allowed traffic holds the row through `-t`
after its last block and steps a second later. A check, or traffic whose verdict turned ALLOWED part-way through a
monitor block (at 22050 Hz, before the block's end stamps it), holds the row with `-t` run out. `ENGINE_TRUNK_SCAN`
shows the bursts, on its injected clock, restart neither the activity hold nor the idle dwell, and a check that spans
the end of an activity or operator hold arm the dwell as a quiet tick would.

The cases above can only show that bounds hold. The `DECODE_IQ_ANALOG_NEG_*` negative controls show that a missed
bound fails: they run the host through `tests/analog_replay_fail_check.cmake`, which requires its exit status (1 for
a missed bound), the named `ANALOG AUDIO FAIL:` line, an `ANALOG METRIC:` line (so the replay was scored) and no
`ANALOG AUDIO OK`, and can name a bound that must keep holding.

| Case | Run | Must fail on |
| --- | --- | --- |
| `DECODE_IQ_ANALOG_NEG_ADJACENT_UNFILTERED` | `DECODE_IQ_ANALOG_NFM_ADJACENT`'s 12.5 kHz bound with `DSD_NEO_CHANNEL_LPF=0`, options spelled `--opt=VALUE` | the probe's measured level: about -20 dBc against -40 (-76.6 with the channel filter); "not measured" does not count |
| `DECODE_IQ_ANALOG_NEG_AUDIBLE_NOT_SILENT` | the silence pattern (`--analog-max-audible-ms 0`, `--analog-min-total-ms 1400`) on `nfm_tone_synth` | audible ms, while the stream-time bound holds |
| `DECODE_IQ_ANALOG_NEG_TONE_SNR` | a 60 dB tone SNR floor on `nfm_tone_synth` (30.4 dB through the default chain) | tone SNR |
| `DECODE_IQ_ANALOG_NEG_TONE_NOT_MEASURED` | an SNR bound without `--analog-expect-tone-hz` | tone SNR "not measured" |
| `DECODE_IQ_ANALOG_NEG_BAD_BOUND` | a malformed bound value | exit status 2 before the replay starts |
| `DECODE_IQ_ANALOG_NEG_MISSING_VALUE` | a host option as the last argument, with no value | exit status 2 and "needs a value" before the replay starts |
| `DECODE_IQ_ANALOG_NEG_TONE_LOCK_MS` | a 50 ms tone-lock bound on `nfm_ctcss_synth_1000` (300 ms) | tone lock ms, on the measured value |
| `DECODE_IQ_ANALOG_NEG_TONE_LOCK_NOT_MEASURED` | a 400 ms tone-lock bound on `nfm_notone_synth`, where no tone locks | tone lock ms "not measured" |
| `DECODE_IQ_ANALOG_NEG_AM_TONE_THROUGH_FM` | `DECODE_IQ_ANALOG_AM_TONE`'s 25 dB tone SNR floor on `am_tone_synth` under `-fA` (the FM monitor) | tone SNR, measured at -21.4 dB: the AM case's tone is the AM detector's |
| `DECODE_IQ_ANALOG_NEG_PARITY_FIXED` | `DECODE_IQ_ANALOG_PARITY_NFM_REAL`'s window on `nfm_ctcss_real` at `-n 50` | P.56, measured at -31.90 dBFS against the -20.01 floor: the window holds only with the AGC |
| `DECODE_IQ_ANALOG_NEG_RAW_WAV_RMS` | a -20 dBFS raw WAV floor on `nfm_ctcss_real` under `-fA` (-28.9 dBFS) | raw WAV RMS dBFS, read back from a WAV that holds frames |
| `DECODE_IQ_ANALOG_NEG_LAST_AUDIBLE` | the level burst (`nfm_burst_synth`, `--squelch -28`) with a 520 ms last-audible bound | last audible ms, measured at 540, while the first-audible bound holds |

When a later change adds a bound or a new kind of check to the host, add a negative control beside it.

A few things about these numbers. Since issue #518 the default monitor chain is the voice band-pass (300-3400 Hz,
`-v 0x1`; its FM high-pass takes every CTCSS tone 40 dB down and a DCS signal about 32 dB) and the speech AGC (`-n 0`,
`<dsd-neo/dsp/speech_agc.h>`), which aims speech at -20 dBFS active level (ITU-T P.56, `tests/test_support/p56.h`). Each
reception starts at its band's start gain over `-n 50`: FM narrowband (`--nfm-bandwidth-hz` up to 16000, the default)
+8.54 dB, FM wideband +2.52 dB, AM +1.45 dB. The AGC learns only from what it takes for speech, so a steady tone or
receiver noise does not set its gain for long: a tone moves it for at most 240 ms before it is turned away (up to 7
commits toward the target, 2 dB each, at most 14 dB), and once a second has passed with nothing learned (from the
reception's first frame when nothing has been learned yet) the attenuator eases any non-speech toward -32 dBFS at
6 dB/s, letting go on a speech-like frame or when the level falls 6 dB under what it was easing (quieting). The 1.5 s
tone fixtures therefore measure the start gain, the turn-away and the start of the easing (-13.63 dBFS RMS on FM,
-16.07 on AM), and their tone SNR drops by the gain's movement (37.5 to 27.3 dB on FM). The old AGC took a steady tone's peaks to -10 dBFS and matched a -24.9 dBFS RMS
"digital level" that came from a control channel decoded as voice (issue #729); real speech plays 9-12 dB under digital
voice at the old defaults (issue #518 B1). The real excerpts are too short for established speech; their windows hold
each to its measured P.56 level ±1 dB, and "Speech level parity" above lists their speech and holds a synthetic talker's
established speech to digital voice's. The AGC's gain depends on the signal, so a case that measures the excerpt rather
than the AGC pins the fixed reference gain, `-n 50`, which takes 1 kHz at 3 kHz deviation, or AM at 50%, to -12 dBFS
peak (-15 dBFS RMS) live and in replay alike, whatever the FM de-emphasis (the gain stage makes up what it takes off 1
kHz, issue #518 B8/B9), and keeps the AGC's -1 dBFS limiter; the smoke cases count audible blocks from -40 dBFS there,
where the speech stands clear of the quiet carrier between words. At the fixed gain FM quieting shows as level: receiver
noise (`noise_floor` under `-fA`) measures -12.0 dBFS RMS against -31.9 dBFS for `nfm_ctcss_real`, whose speech
deviation is small (0.2-0.6 kHz RMS) against a channel CNR of roughly 20 dB; under the AGC the speech plays at -19.0
dBFS P.56 and the noise is eased to -32.9 dBFS RMS. The band-pass's 3.4 kHz low-pass takes 12.5 kHz 54 dB down, so the
cases that measure the channel filter (its width, a neighbour) run with the voice filters off and the fixed gain
(`-v 0 -n 50`). Use `-v 0` when the question is what the demodulator did: it measures a tone SNR of 36.8 dB and an
in-band ratio of 42.7 dB on `nfm_tone_synth` at the default width.

The FM de-emphasis takes the 1 kHz reference down by 0.87 dB at the default 75 us and 13.65 dB at 750 us
(`DSD_NEO_DEEMPH=nfm`). The RTL stream publishes the gain that makes it up, worked out from the coefficient and rate
the filter runs at, and the analog chain applies it at the gain stage. The monitor samples, the `-6` raw WAV and the
M17 encoder's input stay as they were. `DECODE_IQ_ANALOG_NFM_TONE_FIXED50` and its `_DEEMPH_*` variants hold this on
the replay. `IO_RTL_MONITOR_DEEMPH` runs the reference through the real demodulator, output ring and analog chain at
`-n 50` under none, 50, 75 and 750 us. It covers a 48 kHz and a 24 kHz live rate, the 78,125 Hz an Airspy forces and
a replay that decimates by 2 after the demodulator, each across an FM -> AM -> FM switch. Every case reads
-15.0 dBFS RMS +/-0.2 (measured -15.05 to -15.09), and each de-emphasis lands within 0.05 dB of none. It also changes
`DSD_NEO_DEEMPH` and `DSD_NEO_AUDIO_LPF` on the running stream, resampled as well, inside a decoder block, with audio waiting
in the ring, across an input gap and at a digital scan row: through a de-emphasis change no block may play silent or
above the reference, and an unmodulated carrier off the centre stays silent.
`DSP_DEMOD_MISC` checks the gain against the filter's own response at 8 to 78.125 kHz.

Heavy de-emphasis colours open-squelch hiss so much that its autocorrelation shows pitch-like peaks: after 750 us and
the voice band-pass, 2.9-5.2% of the hiss's frames pass the speech AGC's pitch cue. That was enough to keep releasing
the attenuator, so the hiss played at -9.7 to -13.2 dBFS RMS. The analog chain therefore runs the AGC with its
coloured-noise veto (`dsd_speech_agc_set_noise_veto()`): a frame that passes the pitch cue must also show a strict
interior autocorrelation peak of at least 0.4 in a pre-emphasised copy of the frame (x[n] - 0.9 x[n-1]). Voice keeps
its pitch peaks through the pre-emphasis; coloured hiss loses them. The digital chain leaves the veto off, so digital
output stays the same bits. The checks:

- `DSP_SPEECH_AGC` runs 10 s of hiss (white noise, a one-pole de-emphasis at 48 kHz, then the monitor's own FM
  band-pass) at -13 and -30 dBFS. After 750 us it plays at -10.05 dBFS RMS over the last 5 s without the veto (18
  frames taken for speech) and -33.61 with it (none). After 75 us, 50 us or no de-emphasis the veto finds nothing to
  turn away: the output is the same bits with and without it. Natural vowels, voiced sound at 70, 120 and 380-420 Hz,
  the steady-tone and rumble cases, and the partition test all run with the veto as well.
- `DSP_SPEECH_AGC_LONG`: after 60 s of 750 us hiss (none of it committed, -34.2 dBFS at its end) quieter speech commits
  within 0.38 s, and the same after speech, hiss, speech.
- `DSP_ANALOG_AUDIO`: 750 us hiss at -13 dBFS through the monitor chain and the EDACS voice lane eases to -30 dBFS or
  less on both (-14.73 dBFS without the veto at the first constants).
- `DECODE_IQ_ANALOG_NOISE_FLOOR_EASED_DEEMPH_NFM` and `DECODE_IQ_ANALOG_PARITY_NFM_REAL_DEEMPH_NFM` hold the replay.

The veto was measured on the corpus the AGC was tuned on (kept outside the repository), with the veto at the analog rate
(48 kHz) only, as the product runs it; the numbers are in "The speech AGC's calibration and acceptance" above. The
calibration (digital) is untouched by the veto (the frame target is -16.278 dB since the -20 dBFS target). The extended
corpus holds the 1.5 dB bound at 90.9%, a thin margin: one more 750 us file outside 1.5 dB would bring it to 90.2%. Every 8 kHz (digital) output is the
same bits as before the veto, and with the veto off every output is. The 750 us hiss cases play at -33.6 and -33.9 dBFS
(synthetic, -13 and -30 dBFS in) and -33.4 dBFS (off-air `noise_floor` under `DSD_NEO_DEEMPH=nfm`). On voiced sound at
120 Hz with 1% jitter the veto turns away a few frames (94% of frames commit at 8 and 48 kHz, 100% without it); 22.05
kHz audio follows 48 kHz within 0.216 dB at the 95th percentile (0.113 dB without it). The veto adds about 0.25 ns per
sample at 48 kHz on speech (6.02 to 6.26 ns) and nothing measurable on hiss; the digital chain pays nothing.

EDACS analog voice on an RTL input plays the FSK voice lane (issue #518 B10), not the discriminator output the release
register reads, at the FSK scale with no de-emphasis. `IO_RTL_VOICE_LANE` replays synthetic 9600 bit/s
captures (48 kHz, 60 kHz resampled to 48 kHz, 24 kHz) through the real stream, read API, resampler and ring with the
auto squelch on, the lane switched on and off part-way, across a driver overflow and a retune. The FSK samples
and flags stay bit for bit the same with the lane on, off or switched; a batch made with the lane off reads silence on
it; the lane reads the 1 kHz reference at 0.125 peak once the published gain makes up its de-emphasis, and a tone 20 dB
down reads 20 dB down; with no de-emphasis it sits at the FSK samples' positions, not one sample either side.
Each replay uses its own centre frequency: the auto squelch keeps a channel's floor for the process, so a second
replay on the same centre would start from it and set other flags. `DSP_FSK_VOICE_LANE` covers the lane in the demod
(level at 24, 48 and 72 kHz under none, 50, 75 and 750 us; the compensation the monitor's; a squelched block; the
coefficient following the rate; the resampler keeping the lane in step), and `EDACS_GRANT_TUNE_MATRIX` the call: the
lane asked for around an RTL call only, a call the talkgroup gate mutes recording at the AGC's level, and a stream with
no lane (no lane buffer, or no `read_lanes` hook) playing the FSK samples at the FSK source's level, not silence.

The 12.5 kHz probe on `nfm_adjacent_synth` reads -76.6 dBc (`-v 0 -n 50`), against -78.4 dBc on `nfm_tone_synth`,
which has no interferer: at the default channel width it measures the floor, so its bound catches a channel filter that lets the
neighbour through, not finer changes. The probe itself reads a real line at its true level: in
`DECODE_IQ_ANALOG_NFM_TONE` a probe on the 1 kHz tone agrees with the least-squares tone fit to 0.00 dB, and a -6 dB
carrier inside the passband (5 kHz up, a variant fixture that is not committed) measured -5.9 dBc at 5 kHz.

#### Analog fixtures

| Fixture | Source | Content |
| --- | --- | --- |
| `nfm_tone_synth` | synthetic, seed 5181 | 1.5 s: 1 kHz at 3 kHz peak deviation, complex noise 30 dB under the carrier across 48 kHz |
| `nfm_adjacent_synth` | synthetic, seed 5182 | the same plus an unmodulated carrier 12.5 kHz up at -6 dB |
| `nfm_ctcss_real` | sigidwiki `IQ_CTCSS_example_482768kHz_IQ.zip` (s16, 156.25 kHz) | 6 s from 10 s: the channel 12.255 kHz above the recording centre, speech throughout; its neighbour (CTCSS 173.8 Hz) is kept 12.5 kHz below |
| `nfm_squelch_real_a` | sigidwiki `Unknown_NFM_squelch_IQ.zip`, `855111kHz_IQ.wav` (s16, 39.0625 kHz) | 4 s from 0.3 s: speech, then carrier only; 150 bit/s sub-audible data, not CTCSS or DCS |
| `nfm_squelch_real_b` | the same zip, `855361kHz_IQ.wav` | 4 s from 0.5 s: speech, then carrier only; the same data signalling |
| `am_airband_real` | sigidwiki `AM_IQ.zip` (u8, 64 kHz) | 8 s from 22 s: AM airband voice on a continuous carrier |
| `am_tone_synth` | synthetic, seed 5241 | 1.5 s: 1 kHz at 50% AM depth on a 0 Hz carrier, complex noise 30 dB under the carrier across 48 kHz (#524) |
| `am_adjacent_synth` | synthetic, seed 5242 | the same plus an unmodulated carrier 8.333 kHz up at -6 dB (the next 8.33 kHz airband channel) |
| `nfm_ctcss_synth_1000` | synthetic, seed 5221000 | 2 s: voice-band audio at up to 4 kHz deviation plus CTCSS 100.0 Hz at 600 Hz deviation, receiver noise at baseband (#522) |
| `nfm_ctcss_synth_670` | synthetic, seed 5220670 | the same with CTCSS 67.0 Hz |
| `nfm_ctcss_synth_1506` | synthetic, seed 5221506 | the same with 150.6 Hz: a transmitter 0.4 % high on CTCSS 150.0 Hz, within its encoder's 0.5 % (#643) |
| `nfm_ctcss_synth_drop` | synthetic, seed 5221001 | 2.5 s: CTCSS 100.0 Hz that stops at 1.2 s while the carrier and voice carry on |
| `nfm_notone_synth` | synthetic, seed 5220000 | 2 s: the same voice and noise with no tone |
| `nfm_dcs_synth_023n` | synthetic, seed 5230023 | 2 s: the same voice and noise plus DCS D023N at 600 Hz deviation, NRZ low-passed below 300 Hz (#523) |
| `nfm_dcs_synth_023i` | synthetic, seed 5231023 | the same with D023 in inverted polarity, the signal of D047N |
| `nfm_dcs_synth_noisy` | synthetic, seed 5232023 | the same with D023N's word two bits wrong in every repetition: no code |
| `nfm_dcs_synth_drop` | synthetic, seed 5233023 | 2 s: D023N that stops at 1.2 s, with no turn-off tone, while the carrier and voice carry on |
| `nfm_burst_synth` | synthetic, seed 5311 | 0.75 s: complex noise at 3 LSB a component, the 1 kHz test tone at 3 kHz deviation keyed from 0.30 to 0.55 s (2 ms ramps) 16 dB over the noise across 48 kHz, unnormalised so a +10 dB copy stays within the cu8 rails (auto squelch; the #667 kerchunk case) |
| `am_burst_synth` | synthetic, seed 5312 | the same with 1 kHz at 50% AM depth on a carrier 12 dB over the noise |
| `speech_nfm_synth` | synthetic, seed 5301, talker from `dsd-neo_test_speech_parity_tool` | 9.3 s: the speech level parity talker (9 s) pre-emphasised at 75 us, 99.5th percentile at 2.5 kHz deviation, keyed 0.25 s before and held 0.05 s after, complex noise 40 dB under the carrier ("Speech level parity") |
| `speech_wfm_synth` | synthetic, seed 5302, the same talker | the same at 5 kHz deviation, for a 25 kHz channel |
| `speech_am_synth` | synthetic, seed 5303, the same talker | the same at 80% AM depth, the carrier cut off past 100% |

`tools/build_iq_fixtures.py` pins each zip's SHA-256, reads the WAV members sample-exact (u8 centred on 127.5),
shifts each wanted carrier to 0 Hz by an offset measured over the excerpt (`ANALOG_EXCERPTS` documents each), and
resamples to 48 kHz in the frequency domain. The synthetics regenerate offline and byte for byte with
`python3 tools/build_iq_fixtures.py --derived-only`; the excerpts need the network:
`python3 tools/build_iq_fixtures.py --only nfm_ctcss_real` (and so on).

The whole analog effort (issue #518) stays within 5 MB of new fixture bytes. The six #518 fixtures take 2.4 MB, the
`nxdn48_attenuated` replay that #521 committed 0.58 MB and the four received-tone synthetics of #522 0.82 MB
(`nfm_ctcss_synth_drop` runs 2.5 s: after its tone stops at 1.2 s it still has to lose the tone and reach the no-tone
verdict), 3.8 MB in all, which leaves about 1.2 MB. A 48 kHz cu8 fixture takes 96 kB a second, so keep each later
synthetic fixture to 2 s (192 kB) or less. The two AM synthetics of #524 (1.5 s each) take 0.29 MB and the four DCS
synthetics of #523 0.77 MB (the no-code case reuses `nfm_notone_synth`), 4.86 MB in all, which leaves 0.14 MB. The
auto squelch's two burst synthetics (0.75 s each) take 0.14 MB (4,992,000 bytes in all), which spends the budget: its
hotter-receiver twins add nothing, since the analog replay host scales a copy at run time (`--analog-iq-gain-db`), and
its noise and real-carrier cases reuse `noise_floor` and the excerpts. The noise squelch's replay cases add none either:
they reuse the same bursts, copies and excerpts. The NFM recording cases of issue #756 add none: the host makes their
capture at run time (`--analog-synth-pauses`). The speech level parity fixtures go past the budget: the three
`speech_*_synth` take 2,678,400 bytes (9.3 s each: the talker reaches 2 s of speech at 3.8 s, and 5.2 s of established
speech follow; at 8 s the established level came within 0.5 dB of its bound), 7,670,400 bytes in all. A pull request
that adds analog fixtures states the running total.

#### Auto squelch classifier (design gate)

The floor-relative squelch (`--squelch auto[+N]`, issue #518) learns a channel's noise floor from windows it classes as
noise, so it needs a classifier that tells "noise only" from "carrier present" on the channel-filtered complex baseband
the demodulator sees, at every channel plan the analog monitor runs. `tools/squelch_model.py` (numpy/scipy, offline;
CI does not run it) decided its design before any C was written. It builds the plans from the repository itself:
`tools/squelch_model_taps.cpp`, compiled against a configured build tree's static libraries, prints the taps
`full_demod()` designs and the half-band taps, and a numpy port of `dsd_firdes_low_pass()` cross-checks every designed
plan. 420 combinations of NFM 8-25 kHz, unset NFM (with `DSD_NEO_CHANNEL_LPF` unset, `=1` and `=0`) and AM 5-20 kHz
over 30 rate chains (the RTL DSP bandwidths, the rates Airspy, Airspy Mini and SDDC devices force, and I/Q replay with
and without post-decimation) leave 253 that run and 196 distinct filters. Signals: channel-filtered complex Gaussian
noise, FM (dead carrier, tones, real speech from the NFM excerpts) at half and full rated deviation, AM (dead carrier,
tones, real airband speech) at 30, 60 and 100% depth, each at 0, +/-1 and +/-2.5 kHz offset, at 0 to 20 dB CNR. The
targets per window are: noise read as carrier at most 1e-4, a 6 dB carrier missed at most 1%, a carrier of 6 dB or more
read as noise (it would raise the floor) at most 1e-4, noise left undecided at most 25%.

The planned classifier (20 ms windows; envelope CV^2 and phase coherence C at a lag from the taps' autocorrelation;
fixed thresholds) met every target on 162 of the 196 filters: narrow plans (under about 400 effective samples per
window) missed 1-5% of 6 dB carriers, among them the fading real capture and AM with full-depth tones, and the
unfiltered NFM default at the 4 kHz RTL rate read noise as carrier 3.4-3.9 times in 10,000. The scheme the auto
squelch uses passes 195: 40 ms windows; coherence measured against its expected value on noise, beta = (pi/4)
rho_n(L) 2F1(1/2, 1/2; 2; rho_n(L)^2), with rho_n the autocorrelation of the noise that reaches the classifier (that
run took white noise through the last half-band stage and the channel taps; the decoder's plan, and the tool since
issue #899, carry it through the whole chain, which matters from two passes on); and both features normalised by the
window's effective sample count N_eff = N / sum rho_n(m)^2,
X = (CV^2 - 1) sqrt(N_eff) and Y = |mean(u_k conj(u_{k-L})) - beta| sqrt(N_eff). A window is a carrier when X <= -7.0
or Y >= 3.3, and noise when X >= -3.8 and Y <= 2.1. Worst cases over the 195: noise read as carrier 1.0e-4 per window
(about 10 events, so about +/-32%), a 6 dB carrier missed 1.1%, no carrier of 6 dB or more read as noise (0.4% at
3 dB), noise left undecided at most 3.7%. The one plan that misses its target, unset NFM with `DSD_NEO_CHANNEL_LPF=1`
forcing the legacy filter on at the 8 kHz RTL rate, misses 1.1% of 6 dB carriers; it is accepted as marginal. The
model does not cover spurs or adjacent channels: a steady tone inside the channel is a carrier to the coherence test,
and with these thresholds a birdie from -12 dB (widest plans) to -3.6 dB (narrowest) against the noise reads as one.
`python3 tools/squelch_model.py` wrote that report (`build/squelch_model/report.md`) in about 25 minutes on 8 workers
with the one-stage noise model; it now runs the chain model below, and `--quick` takes a few minutes. The 72 kHz RTL
DSP bandwidth, selectable since TETRA needs it, came after that run, and the model then planned it too (an SDDC at
2 MS/s then ran 125 kHz): `--quick` counted 448 combinations, 270 that ran and 210 carrier plans, and the scheme the
squelch uses (`norm/40ms/cdb` in the report) passed all 210, as it passed all 196 of a `--quick` run without 72 kHz.

That run modelled every chain as one half-band stage at twice the channel rate. The decoder's RTL-SDR chains run 4 to 8
passes, so the tool now takes each chain's production identity (issue #899): the capture rate, the passes, the replay
reader's resampler (a port of `iq_resampler.c`'s design) and the complex rate the plan and the tracker run at. RTL-SDR
rows use the planner's capture rate and passes for each DSP bandwidth. I/Q replay rows use the recorded base
decimation's passes, and reader rows the general plan (8 to 16 kHz, 40 to 32 kHz then one pass, 250 to 192 kHz then two,
48,001 to 48,000 Hz, 112 to 64 kHz then two, 12 and 16 to 48 kHz). A post-decimated row is its base row's chain. Noise
and carriers are made at the chain's source rate and run through ports of its stages. Each half-band stage is centred as
`simd_hb_decim2_complex()` centres it: output q on input 2q, made once the look-ahead is in. Behind a periodic reader
the centring decides which of the reader's phases the passes keep; the earlier causal port kept another phase at 112 to
64 kHz then two passes (unfiltered noise gain 0.19805232 against the decoder's 0.19804155). Every stage keeps its
history, and the reader's phase and the windows' fractional boundaries carry across chunks. A reader row's noise
covariance comes from impulses streamed through the ported chain in pushes of 2^20 source samples. Its workspace stays
bounded, about 250 MB: 864,058 Hz read at 576 kHz to 72 kHz (32,752 input phases, 201 taps) takes 8 s. The largest
supported period, 3,199,970 Hz read at 2,048 kHz to 4 kHz (2,093,568 input phases), takes about 2 to 3.5 hours at under
400 MB. CNR is set at the channel output. Wanted variants on a reader row must also fit the band the source carries.
Every row is classified with the plan `full_demod()` installs (the tap harness prints it per chain, a reader row's
through the reader and its C model). The tool's own plan matches it within 4.2e-9 on all 146 plans without a reader,
from the half-band recursion. On the 75 reader plans it matches within 3.6e-9, from its port of the reader, choosing the
averaged or the full periodic design on the C model's bound. At 8 to 16 kHz unfiltered both give beta 0.5418 and N_eff
317.8, where a plan without the reader has 0 and 640 (Y bias 13.7). The full run below classified the reader rows with
the tool's plan, before the decoder had one, and through the causal half-band port; the reader rows were rerun after
both changes (below). Fixed-grid device rows (Airspy, Airspy Mini, RX-888/SDDC) step after their passes. The tool has no
port of the live step, so they stay out of this gate and of the EDACS and M17 encoder gate below, listed as scoped out.
What covers them is `DSP_SQUELCH_STEP_MODEL_MATRIX`'s stepped rows: the real step through `full_demod()` at the
post-half-band rates of 2.5 and 3 MS/s at every selectable DSP bandwidth, held to the floor, noise squelch and
window-statistics bounds.

**Frozen-threshold confirmation (issue #899).** `python3 tools/squelch_model.py --frozen` keeps the shipped thresholds
and decides every 40 ms window as `src/dsp/squelch_floor.c` does before anything is counted: two 20 ms sub-windows
ending at floor(k fs / 50) samples from the stream's start, no coherence term for a stream's first L samples, and the
3 dB unsteady-halves rule. It reports each target per plan with its events, its windows and a 95 % Clopper-Pearson
interval, lists the accepted marginal plans apart (`ACCEPTED_MARGINAL`), and exits 1 on a missed target no entry
accepts. The run covered 188
distinct plans on 21 chains (8 RTL-SDR, 9 replay, 4 reader). Each plan had 100,000 noise windows (200,000 sub-windows in
four streams) and the carrier set above; it took 103 minutes on 8 workers.

| Target (bound) | Plans over the bound | Worst plan | Pooled |
| --- | --- | --- | --- |
| Noise read as carrier (1e-4) | 2 | 1.3e-4 (13 / 100,000; 95 % upper 2.2e-4): unset NFM, `DSD_NEO_CHANNEL_LPF=0`, 125 kHz replay | 7.6e-6 (109 / 14,400,000 over the 144 distinct filters) |
| 6 dB carrier missed (1 %) | 1 | 2.16 % (12 / 555): unset NFM, `DSD_NEO_CHANNEL_LPF=1`, rtl-8k | 6.3e-5 (34 / 537,875) |
| Carrier of 6 dB or more read as noise (1e-4) | 0 | none in any plan (at most 5,025 windows a plan at each CNR, so no plan alone resolves 1e-4) | 0 (0 / 1,613,625 decisions: 537,875 windows, each at 6, 10 and 20 dB; at each CNR 0 / 537,875, 95 % upper 6.9e-6) |
| Noise left undecided (25 %) | 0 | 3.65 %: unset NFM, `DSD_NEO_CHANNEL_LPF=0`, 125 kHz replay | 1.29 % (over the 144 filters) |

The noise rows pool each filter once: plans that share their taps (AM and NFM at one width on one chain) read the same
noise decisions. They carry no interval, because every filter on a chain reads the same source noise, so the windows of
different filters are not independent trials. The carrier rows pool every plan, each from its own seeded signals and
noise, with their 95 % interval. The "6 dB or more" row mixes the same carrier and noise windows at 6, 10 and 20 dB, so
its three decisions per window are not independent trials either. Its interval is given at each CNR (0 / 537,875 windows
each), not over the grouped 1,613,625, which would have given an upper end of 2.3e-6. (Pooling by plan had counted the
shared filters twice: 6.8e-6, 127 / 18,800,000, and 1.27 %.)

Three plans miss a bound. The thresholds stay as shipped, and these plans are accepted as known marginals. Each entry
in the tool covers one plan and one bound. Its allowance sits just above the 95 % interval's upper end, so another
plan, another bound of the same plan, or a worse rate still fails:

| Plan | Bound | Measured (events / windows; 95 % interval) | Accepted up to | Why |
| --- | --- | --- | --- | --- |
| Unset NFM, `DSD_NEO_CHANNEL_LPF=1`, rtl-8k (legacy WIDE, 23 taps) | 6 dB carrier missed, 1 % | 2.16 % (12 / 555; 1.1 % to 3.7 %) | 3.8 % | The channel LPF forced on at 8 kHz, where the legacy design is all the channel there is; the design run accepted it at 1.1 %. Every miss is on the real captures (`nfm_squelch_real_b` 11 %, `nfm_squelch_real_a` 1 %). |
| Unset NFM, `DSD_NEO_CHANNEL_LPF=0`, 48 kHz replay (and its post-decimated rows) | Noise read as carrier, 1e-4 | 1.1e-4 (11 / 100,000; 5.5e-5 to 2.0e-4) | 2.0e-4 | An unfiltered chain with no pass. This issue leaves its plan bit for bit, and the design run already put its tail at 1.0e-4. |
| Unset NFM, `DSD_NEO_CHANNEL_LPF=0`, 125 kHz replay | Noise read as carrier, 1e-4 | 1.3e-4 (13 / 100,000; 6.9e-5 to 2.2e-4) | 2.3e-4 | As above. |

Outside the real captures no family (dead carrier, FM and AM tones, FM and AM speech) and no offset misses a 6 dB
window; the real captures miss 34 of 167,300 pooled. The reader rows pass every target. `--quick` (5,000 noise
windows, short carriers) runs in about 2 minutes; the full report is `build/squelch_model_frozen/report.md`.

**Reader rows rerun.** The decoder's half-band centring changes which reader phases the passes keep, so the reader rows
were rerun alone with the same seeds (`--frozen --chains reader`, 9 minutes on 8 workers), the new reader chains with
them (16 to 48 kHz in a run of its own: 12 plans, all pass): 75 distinct plans on 7 reader chains, 100,000 noise windows
each. All 75 meet every target. The worst are noise read as carrier 7e-5 (7 / 100,000, unset NFM with
`DSD_NEO_CHANNEL_LPF=0` at 250 to 192 kHz), a 6 dB carrier missed 0.12 % (2 / 1,710, the same unfiltered plan at 12 to
48 kHz), noise undecided 3.3 % and no carrier read as noise. The rows with no pass (8 to 16 kHz and 48,001 Hz) reproduce
the full run's counts exactly. The rows with passes moved within sampling error: noise read as carrier 6 to 10 events in
900,000 windows at 40 kHz, and 5 to 9 in 1,200,000 at 250 kHz. A chain without a reader is stationary at every stage, so
the centring only delays it. Its noise has the same distribution at either phase, and its plan streamed at the old and
the new centring agrees within 5.4e-15 (rtl-12k, -16k, -24k and -48k, filtered and not). The deterministic carriers and
the real captures shift by one input sample against the output grid, which is not a whole-output delay. Two targeted
full reruns measured that effect on the chains whose accepted plans sit closest to their bounds. `--frozen --chains
rtl-8k`: 3 of the 4 plans meet every target, and the fourth, the forced legacy filter, is accepted as before: its 6 dB
miss reads 1.62 % (9 / 555; 2.16 % before), inside its 3.8 % allowance and its only miss. The EDACS/M17 gate's `--chains
rtl-12k`: PROVOICE `LPF=1` holds 600 ms, inside its 620 ms, and WIDE `LPF=1` reads 360 ms (its entry below). Neither
plan misses a second bound, and the others move within sampling error. So the full run's verdicts on the rows without a
reader stand. `--noise-windows` splits the requested 40 ms decisions over the `--segments` streams by quotient and
remainder and leaves the empty streams out, so a run measures the windows it reports.

#### Auto squelch on EDACS analog voice and the M17 encoder (design gate)

Issue #625 runs the same tracker, thresholds unchanged, on two more paths: the 9600 bit/s two-level FSK path EDACS
analog voice reads, and the M17 encoder's monitor. Neither path's channel plans were in the run above.
`tools/squelch_paths_model.py` (numpy/scipy, offline; CI does not run it) checks them before any C reads the gate. It
imports `tools/squelch_model.py`'s chains, noise and carriers, and takes each plan's taps and classifier constants
from C: `tools/squelch_model_taps.cpp` runs the FSK path or the encoder's monitor on the chain through `full_demod()`
and prints the plan the tracker installs. It classifies exactly as `src/dsp/squelch_floor.c` does, with the same
40 ms windows, thresholds and 3 dB halves rule.

The plans and signals:
- **EDACS:** every plan its FSK path runs at post-decimation 1 and a channel rate of 12 kHz or more (under it a symbol
  gets fewer than 1.25 samples and EDACS never decodes its control channel):
  - PROVOICE, designed within the 288-tap cap, or on the 63-tap fallback above about 102.7 kHz (an SDDC's 125 kHz);
  - no channel filter (`rate_in` under 20 kHz, or `DSD_NEO_CHANNEL_LPF=0`);
  - WIDE, where a live switch leaves that label in force.
- **EDACS signals:**
  - FM tones and real speech at 2.5, 4, 4.5 and 5 kHz peak deviation (NPSPAC to 25 kHz EDACS), counted as wanted
    within 1 kHz of the channel centre, past the PROVOICE filter's 6.25 kHz edge too;
  - speech plus a 150 bit/s sub-audible LSD at 750 Hz deviation, and a dead carrier with it;
  - 9600 bit/s data and dotting at 2.5-4.5 kHz, held to the floor-pollution target only.

  The LSD and data deviations are assumptions. Like the run above, this does not cover adjacent channels.
- **Encoder:** the legacy WIDE profile plan, or no filter, on every chain, with the monitor's NFM carriers.

The four per-window targets are #627's. Three timing checks run the C tracker itself (`squelch_model_taps track`):
- the longest closed run in a call, from its first sample: the closed window the tracker's first decision takes is
  included. It is measured while learning (landing mid-carrier at 6, 10 and 20 dB CNR) and with a known floor at
  margins 3, 10 and 30 (the carrier 3 dB over the opening level);
- a carrier under the opening level, which must stay closed;
- the delay from a carrier drop to the first closed flag, at 40 phases across a window.

Each closed run is held to the path's hold. For EDACS that is four triplets less 85 ms at 48 kHz, about 155 ms at every
channel rate: EDACS converts what it reads to 48 kHz (issue #633). For the encoder it is the VOX's 440 ms.

| Path | Plans | Noise read as carrier | 6 dB carrier missed | Carrier read as noise | Noise undecided | Longest closed run in a call (learning / known) | Closing delay (learning / known) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| EDACS | 57 of 57 pass | 9e-5 at worst | 0.02 % | none | 3.8 % | 40 / 60 ms | 78 / 39 ms |
| M17 encoder | 64 of 64, one accepted | 9e-5 | 1.26 % (the accepted plan) | none | 3.8 % | 40 / 60 ms | 78 / 39 ms |

Rerun after issue #806, when the digital profiles started designing within 288 taps (201 taps at 72 kHz, 219 at
78,125 Hz, 263 at 93,750 Hz, where the 63-tap fallback ran before). The harness also gained the complex rate the
channel filter designs at; without it every plan it printed was the fallback.

- **Accepted plan:** the encoder's legacy WIDE filter forced on by `DSD_NEO_CHANNEL_LPF=1` at an SDDC's 7.8 kHz channel
  misses 1.26 % of 6 dB carriers. The run above accepted the analog monitor's forced 8 kHz plan at 1.1 %, and this
  plan's longest closed run is one window, far under the VOX's 440 ms hang. That run relaxed only that target for that
  plan, up to 1.5 %. The SDDC chain steps after its passes, so the rerun below scopes it out and the entry is gone.
- **The bound:** the 78 ms worst closing delay is what EDACS budgets as `DSD_SQUELCH_CLOSE_DELAY_MS` (85 ms) in its
  release hold. While the floor is learned, a window holding the drop can still read CARRIER, so the next one closes it.
- **The floor:** the 40 ms a call's first decision takes and the 60 ms of a carrier's onset over a known floor are what
  EDACS's 80 ms minimum hold (`EDACS_ANALOG_GATE_MIN_HOLD_MS`, two windows) stays clear of. At 48 kHz, which EDACS runs
  at whatever rate it reads, four triplets less the bound (155 ms) stay above it.
- **The noise squelch:** NOISE on the encoder's monitor runs the noise squelch where its plan has a band.
  `tools/noise_squelch_model.py --encoder-only` runs the encoder plans no NFM plan shares. Before issue #806 those were
  the 63-tap fallbacks at 62.5, 78.1 and 93.75 kHz, and all three passed the chosen design (worst wanted-modulation 1st
  percentile 62.4 dB against the gate's 36, no false open on noise). Now WIDE designs there, bit for bit the 16 kHz NFM
  plan, so the NFM run covers them and `--encoder-only` finds no plan of its own. EDACS runs NOISE as auto, so its
  plans need no noise-model run.
- **Reproducing:** `python3 tools/squelch_paths_model.py` wrote that report (`build/squelch_paths_model/report.md`) in
  about 20 minutes on 14 workers with the one-stage noise model.

**Rerun on the decoder's chains (issue #899).** The paths now run on `tools/squelch_model.py`'s chain model: the
RTL-SDR bandwidths at their capture rates through their 4 to 8 passes, the replay and reader chains, noise and
carriers made at the source rate through the chain, and the plan `full_demod()` installs on each path. Stepped chains
are scoped out. Each plan had 100,000 noise windows, with the frozen classification of the run above. Every
non-reader plan matches the tool's own within 2e-9; since the decoder models the reader, the 20 reader plans do too
(within 2.5e-9), and the gate now classifies them with the decoder's plan. The run took 69 minutes on 16 workers.

| Path | Plans | Noise read as carrier | 6 dB carrier missed | Carrier read as noise | Noise undecided | Longest closed run in a call (learning / known) | Closing delay (learning / known) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| EDACS | 45 of 45 pass, 3 accepted | 1.4e-4 at worst (1.0e-4 on the others) | 0.72 % | none | 3.8 % | 600 / 40 ms (40 / 40 ms on the others) | 77 / 39 ms |
| M17 encoder | 46 of 46 pass, 3 accepted | 1.7e-4 (1.0e-4) | 1.26 % (0.54 %) | none | 3.8 % | 80 / 40 ms | 78 / 39 ms |

Six plans miss a bound. The thresholds stay as shipped, and the tool's `ACCEPTED_MARGINAL` accepts these plans as known
marginals, one plan and one bound each. A rate's allowance sits just above its 95 % interval's upper end; a closed run's
sits one 20 ms sub-window above the run measured. The gate exits 0 and prints each accepted plan and why; another plan,
another bound or a worse value still fails it.

| Plan | Bound | Measured | Accepted up to | Why |
| --- | --- | --- | --- | --- |
| EDACS, rtl-12k, PROVOICE, `DSD_NEO_CHANNEL_LPF=1` | Longest closed run while learning, under the 155 ms hold | 600 ms (a 300 Hz tone at 5 kHz deviation, 1 kHz off centre, 6 dB) | 620 ms | The channel LPF forced on at 12 kHz: the real 7-pass cascade and the filter truncate that carrier hard (the design run tested it without the cascade). EDACS presets run 24 kHz, and the default 12 kHz chain, channel LPF off, passes. |
| EDACS, rtl-12k, WIDE after a live switch, `DSD_NEO_CHANNEL_LPF=1` | As above | 360 ms (the same carrier; 240 ms before the rerun below) | 380 ms | As above, a plan only the override makes. The targeted rerun (`--chains rtl-12k`) was the first full run with fresh timing noise for every case and the decoder's half-band centring. It measured 360 ms, still the only bound this plan misses, and the allowance follows it by one sub-window. |
| M17 encoder, rtl-8k, legacy WIDE, `DSD_NEO_CHANNEL_LPF=1` | 6 dB carrier missed, 1 % | 1.26 % (7 / 555; 0.51 % to 2.58 %) | 2.6 % | The forced 8 kHz legacy filter, as on the analog monitor above. |
| EDACS, 125 kHz replay, no channel filter (`DSD_NEO_CHANNEL_LPF=0`) | Noise read as carrier, 1e-4 | 1.4e-4 (14 / 100,000; 7.7e-5 to 2.3e-4) | 2.4e-4 | An unfiltered chain with no pass, whose plan this issue leaves bit for bit; its tail sits near 1e-4. |
| M17 encoder, 125 kHz replay, no channel filter | As above | 1.4e-4 (14 / 100,000; 7.7e-5 to 2.3e-4) | 2.4e-4 | As above. |
| M17 encoder, 96 kHz replay (post-decimated by 2), no channel filter | As above | 1.7e-4 (17 / 100,000; 9.9e-5 to 2.7e-4) | 2.8e-4 | As above; the same plan read 5e-5 in the analog run. |

The stepped chains stay out of this gate, as out of the analog one; `DSP_SQUELCH_STEP_MODEL_MATRIX`'s stepped rows cover
them.

`python3 tools/squelch_paths_model.py` writes the report; the saved run's verdicts were re-evaluated against the lists
(all 91 plans pass, 6 accepted). `--quick` takes about 10 minutes, mostly in the C tracker
of the timing checks.

**Reader rows rerun.** After the half-band centring fix the reader rows were rerun alone with the same seeds (`--chains
reader`, 15 minutes on 8 workers), the new reader chains with them (16 to 48 kHz in a run of its own): 21 EDACS and 14
encoder plans on 7 reader chains. All 35 pass, none through an accepted entry. Every decoder plan matches the model's
within 2.5e-9. The worst figures are noise read as carrier 6e-5, a 6 dB carrier missed 0.23 %, no carrier read as noise,
and noise undecided 3.2 %. The longest closed run in a call is 40 ms learning and 40 ms known, and the closing delay 78
/ 39 ms. The rows with no pass reproduce the full run's counts. The rows with passes moved within sampling error: noise
read as carrier 1 to 3 events in 100,000 at 40 kHz, where the full run had 3 to 5, and 6 at 250 kHz with no filter,
where it had 2.

#### Auto squelch on EDACS analog voice and the M17 encoder (regression cases)

| Case | What it pins |
| --- | --- |
| `EDACS_GRANT_TUNE_MATRIX` analog-call release cases | An analog group grant plays a call on a fake RTL stream. Under AUTO and NOISE it ends on the gate at or before the level squelch's twin. That holds at drop phases 0, 0.25, 0.5 and 0.99 of a triplet, closing delays of 0, half and all of the bound, and 24 and 48 kHz. A 24 kHz stream runs at 48 kHz too (issue #633): a triplet reads 1440 samples, and the gate's flags follow the converted samples. The tail after the gate closed is silence. On main the call ran to the read cap. |
| `EDACS_GRANT_TUNE_MATRIX` disturbance cases | A 20 or 40 ms open burst in the tail restarts the hold; a 20 or 40 ms closed blip inside the call never ends it. A stream whose status says no gate runs ends nothing on its flags (the watchdog's case). |
| `EDACS_GRANT_TUNE_MATRIX` real-tracker case | Flags the C tracker made on a carrier dropping at every 2 ms phase of its windows, while learning, end the call within the time of the same call under the level squelch, at 48 kHz and on an unresampled 125 kHz replay, which EDACS converts to 48 kHz (issue #633). The call's first, closed window does not end it. |
| `M17_STATE_DISPATCH` VOX cases | `encodeM17STR()` on a fake RTL stream with both reader hooks and positive power: open flags for 3 reads, then closed. VOX unkeys at read 19 under AUTO and NOISE (11 closed reads, then the LICH boundary). The RF, decoded from the symbol capture, carries the EOS bit on the 19th and last stream frame only, then the EOT marker, with no dead air after it; IP sends its EOTX. Codec2 hears silence once the gate closed. Open flags hold it keyed; a level twin unkeys at 19 too. A manual unkey while VOX still hears a carrier ends that stream with its dead air, and VOX keys a second, well-formed transmission with its own LSF and its own monitored call (two EOS frames and two EOTX on IP). |
| `M17_STATE_DISPATCH` end-of-stream cases | A keyed exit, a keyed input end, and a manual unkey followed by the input ending each end the stream once, with the EOS frame, the EOT marker and 25 frames of dead air in the decoded RF. On a local output (the audio writes and drains recorded through linker wraps, GNU and Clang off Apple) the end drains after the marker and again after the dead air, and the packet encoder's end does too, its last frame published before the first drain; a VOX unkey drains nothing then, but the input ending right after it drains once before the output closes. An encoder that never keyed sends no end. |
| `M17_STATE_DISPATCH` reader case | Closed samples fade to exact silence, and a read is heard while any sample is. LEVEL ignores the flags; with no gate running the flags are not read. |
| `IO_RTL_DEMOD_CONFIG`, `IO_RTL_ANALOG_OPEN` | A real `-fZ` session (default frame flags, `-mq`, `DSD_NEO_CQPSK=1`) opens FM with de-emphasis on the WIDE channel and runs the tracker there. A CQPSK toggle each way and a published DMR profile change neither. |
| `DSP_SQUELCH_AUTO_DEMOD` | The 9600/2 FSK path runs the tracker: PROVOICE at 24 and 48 kHz, no filter at 12 and 16 kHz. Its flags match a reference tracker, NOISE gives the same flags, and the FSK output is unchanged. Other FSK profiles run none. The encoder's monitor runs it; the gate closes within `DSD_SQUELCH_CLOSE_DELAY_MS` at every window phase (72 ms at worst there). |
| `DECODE_IQ_M17_ENCODER_VOX_SQL_{AUTO,NOISE}_NOISE_FLOOR`, `_LEVEL_KEYS` | Ten seconds of receiver noise never key `-fZ` VOX under auto or noise (each keyed on the first frame before); a level the noise clears keys it. |
| `APP_CONTROL_SQUELCH_VIEW`, `RUNTIME_SQUELCH`, `ENGINE_RUN_SETUP` | The readouts (`EDACS analog calls`, the encoder's tracker reading, `off: no radio input` on audio input), the policy helpers, and the startup notices. |

#### Auto squelch restarts, floor key and noise plans (issue #899, regression cases)

| Case | What it pins |
| --- | --- |
| `DSP_SQUELCH_FLOOR` stream-restart case | `dsd_squelch_floor_stream_restart()` at 24 kHz on a 12.5 kHz channel: a KNOWN floor whose gate a carrier left open, and a LEARNING tracker open on a carrier window, flag nothing open on the idle noise after it (before the fix 480 and 960 samples); idle noise 13 dB over the kept floor opens nothing (before the fix the 20-40 ms sub-window), nor does a first window whose second half is 13 dB up (UNDECIDED: the hold stays) followed by that louder noise. Four NOISE windows, the restart, one louder NOISE window stay LEARNING with one learning window; a seed two windows into its confirmation needs three more; a shift's run of windows 14 dB up starts over; a window of exact zeros keeps the hold. A carrier from the restart's first sample opens at the end of the first window (40 ms, 20 ms later than mid-stream) and stays open; one keyed at any 2 ms step of the first window opens by the second window's end (80 ms at worst) and stays open. |
| `DSP_SQUELCH_AUTO_DEMOD` stream-restart case | The same restarts through `full_demod()` after `dsd_demod_reset_filter_state()`: no open flag on idle noise after Stop on a carrier, on louder idle noise, or after a restart while learning; no floor from windows on both sides of the restart; a carrier right after it opens within 60 ms (40 ms measured) and stays open. |
| `DSP_SQUELCH_FLOOR` hold-and-context case | A restart on A, then a move to B (cached) before a window classified: B is SEEDED without the hold, and a carrier there opens at the first sub-window (20 ms; before the fix the hold survived the move). |
| `DSP_SQUELCH_AUTO_DEMOD` hold-and-context case | Through `full_demod()`: learn A, visit B, a new stream (`squelch_new_stream`) on A: idle noise 13 dB over A's cached floor opens nothing (before the fix 480 samples). A restart on A, then a retune to cached B: a carrier opens within 30 ms (before the fix 960 outputs, 40 ms). A move to a cached floor with no gap holds nothing. A reopen on A, one level block, then Auto: still no idle noise opens (before the fix 480 samples); a reopen on B, a level block and a retune to cached A (`dsd_demod_squelch_note_retune()`) opens a carrier within 30 ms. `IO_RTL_DEMOD_CONFIG` checks every open sets `squelch_new_stream`; `IO_RTL_RETUNE_PREPARE` checks a retune to another centre drops it and a same-centre rate change keeps it, and that a reset of any other reason (a PPM correction, a replayed gap) drops it on another centre and keeps it on the same one, as the open's own reset keeps it. `IO_RTL_CAPTURE_WRITES` `ppm_carrying_retune_open_mark` lands a controller retune carrying a pending PPM correction on the fake dongle: another centre drops the mark (before the fix it was kept, labelled a PPM correction), the same centre keeps it. |
| `EDACS_GRANT_TUNE_MATRIX` restart cases | An analog call granted right after a warm restart, on the real tracker's flags at 48 kHz (a floor, the gate open on a carrier as the old stream ended, `dsd_squelch_floor_stream_restart()`): on an idle channel nothing plays or stamps and the gate ends the call no later than the level squelch; a carrier that goes on through the restart is not ended by the closed start, plays, and ends after it drops, no later than the level squelch. With the gate left open across the restart (the bug) the idle call opens 960 samples and stamps. |
| `M17_STATE_DISPATCH` VOX restart cases | The encoder's VOX on the real tracker's flags at 8 kHz after the same warm restart: an idle channel keys nothing and sends nothing; a carrier going on through it keys by the second read, holds through the carrier and unkeys after it, one transmission with its EOS frame and EOT marker. With the gate left open (the bug) the idle channel keys a 14-frame transmission. |
| `IO_RTL_SQUELCH_DEVICE_KEY` | The floor's device key: `rtl:`, `rtltcp:` and `airspy:` specs that differ only in start frequency, `sql` field, volume or empty fields at the end share it; the device index, host, port, Airspy serial, gain, PPM, DSP bandwidth and bias keep it apart; the bare `rtl`, `rtltcp`, `rtltcp:host:port` and `airspy:serial=...` forms, SoapySDR, I/Q replay and other specs hash whole, as before. |
| `DSP_NOISE_SQUELCH_DEMOD` alternating-widths case | NOISE at 48 kHz over four NFM widths, three rounds: four plans designed, then each taken back bit for bit (on main one design per visit); a fifth width puts out the width run longest ago; an 8 kHz width (no band) keeps nothing and puts nothing out. |

#### The app's default squelch, end to end (issue #899)

The app passes its Settings default as `--squelch-analog-default` with every radio session, and the decoder runs it on
each analog channel while no squelch is set (`docs/cli.md` "Analog default squelch").

`UI_QT_LISTENER_SQUELCH_*` (`tests/ui/test_ui_qt_listener_squelch.cpp`, one case per process) score what a listener
hears from a session the app starts. Each case builds the argv with the app's own builder (`SessionArgsBuilder`, or
`ScanListStarter` for a scan list), starts it through `dsd_runtime_bootstrap()` as the decoder host does, and runs the
real engine over a capture made at run time from the committed fixtures: 3 s of `noise_floor`, all 9.3 s of
`speech_nfm_synth` (a carrier from its first sample, the talker from 0.25 s), then 2 s of `noise_floor`. The input is an
I/Q replay, but the app's `-i rtl:...` spec is read as the engine reads it when the radio opens
(`dsd_rtl_input_spec_apply()`), so its squelch field (always `0`) and volume field stay in force. The monitor's audio is
taken from the UDP analog hook, as `dsd-neo_test_analog_replay` takes it, and each block counts as audible above -40
dBFS RMS, on the stream time the decoder has read.

| Case | What it pins |
| --- | --- |
| `_SAVED_NFM` | An NFM saved system with no squelch of its own, recording each call (`-P`): the decoder runs `noise+10`; nothing plays on the idle channel, the transmission plays from 3320 ms (its talker starts at 3250 ms), 5160 ms of it audible, and nothing plays after it ends. The transmission is one recording (9660 ms) and the idle channel none, and the speech level over the first 500 ms that play is the level 2-6 s on (-20.3 and -20.7 dBFS; within 6 dB), so muted noise trained no gain. |
| `_SAVED_NFM_OFF` | The control: with Settings' squelch Off the same session plays 2980 of the first 3000 ms (the hiss), so the scoring hears what the default removes, and analog calls are paused (no recording). |
| `_EXPLORE_LIVE_NFM` | Explore starts on Auto decode with the squelch off; NFM is picked 1 s in through the real `CommandBridge` and app-control queue, and another UI command goes 200 ms of stream time later. The switch carries the default (one command; the receiver is told before the switch's channel request), and the listener hears what `_SAVED_NFM` hears (0 ms audible idle). On the route this replaced (the switch and the app's follow-up as two commands), the same 200 ms between them played 400 ms of idle hiss. |
| `_SCAN_ROW` | A scan list's NFM row as `ScanListStarter` writes it (no squelch of its own), read by the row parser the scan loader uses and committed as the coordinator commits a row: the decoder runs the default for it, so the same audio, and the scanners' hold signal (`dsd_scan_analog_carrier_open()`) never up on the idle channel, up through the transmission, and down again once it has ended. |
| `_SCAN_ROW_OFF` | The control: with Settings' squelch Off the row runs no squelch, the idle channel plays its hiss and holds the scan. |

These cases do not step a scan between rows (an I/Q replay cannot retune; `ENGINE_TRUNK_SCAN_SCAN_LIST` steps the
generated rows through the real coordinator), and they do not replay a switch back to a digital decode
(`UI_QT_SESSION_ARGS_PARSE` checks the squelch is then exactly off).

Other issue #899 cases:

| Case | What it pins |
| --- | --- |
| `RUNTIME_SQUELCH_ANALOG_DEFAULT` | The analog default in and out of force: the -fA/-fM monitor of a radio input takes it, a digital decoder, audio input and the M17 encoder put the session's own back exactly; every explicit source ends it (a live edit, an Off or a value equal to the default as much as another; a spec's `sql` field other than `0`; a config's squelch keys); a scan row's own squelch overrides only that row; a suspended scope moves nothing until its resume; the scope's configured squelch and a save never hold the default; a save while it stands (a live radio input, an I/Q replay's retained `source = "rtl"` `[input]`, audio input) writes no squelch key and its reload, the spec it builds applied as the start does, still runs it with Off beneath it (no squelch, as the startup -110 dB is), while one after an explicit Off or `auto+12` writes `rtl_sql = 0` (with the mode and margin) and its reload ends it, and without the option `rtl_sql = 0` is written as before; a config's `[mode]` and a decode change under a suspended scope reach it; the AM notice at each start of noise as auto. |
| `RUNTIME_CLI_PARSE`, `RUNTIME_CLI_COMPACT` | `--squelch-analog-default` in both spellings, `--squelch` before or after it ending it, `off` (any spelling), a level and bad margins refused without repeating the text; the option's arity, and which options that take the next argument do without it (`--config`, `--validate-config`). |
| `APP_COMMAND_QUEUE` default case | A live `DECODE_MODE_SET` to NFM puts the default in the options, and the switch's family request starts the monitor closed (rounds 6 and 7: the receiver, here the shared stand-in for its gate, `tests/test_support/channel_gate_fake.c`, starts it closed; the decoder writes noise +10 after the command), and keeps the switch's message; AM keeps it, P25 hands back Off; a switch refused at the check or at its landing leaves Off; an explicit Off ends it; a refused edit ends nothing; an input change to a WAV file takes it out. |
| `DECODE_IQ_ANALOG_SQL_DEFAULT_*`, `DECODE_IQ_SCAN_SQL_DEFAULT_ROW` | What the monitor plays under the option: the NFM burst gates exactly as under `--squelch noise`, noise never opens it, `--squelch off` ends it, AM runs it as auto with the notice, and a `-Y` nfm row with no squelch of its own on a DMR session runs it. The `_6PASS` cases and `_AUTO_8K_READER_16K` replay `--analog-synth-burst` captures (issue #899 follow-up): on six half-band passes at 16 kHz unfiltered (auto, and noise, which runs as auto there) and at 24 kHz with a 12.5 kHz NFM filter, and through the replay reader (8 kHz resampled to an explicit 16 kHz), the gate stays shut on the idle noise, opens inside the burst and closes within a bounded delay after it (first and last audible time and audible duration), and the `ANALOG SQUELCH:` line shows the floor tracker ran (never the noise squelch, so noise ran as auto) and ended `known`; `_16K_6PASS_EXPLICIT_OFF` shows the made noise plays with the squelch off and no dynamic squelch ran. |
| `UI_QT_SESSION_ARGS` | Every radio start (RTL-SDR, rtl_tcp, Airspy; NFM, AM, Auto and digital decodes; Explore, saved and search starts) passes the Settings default as `--squelch-analog-default`, its spec's squelch field `0`; audio, network and file sources pass none; a saved squelch goes last as `--squelch`; an Advanced `--squelch` or default of its own comes after it. A bare `--`, or an option missing its value at the end of an Advanced field (by the CLI's own tables: `--api-bind`, `--tetra-key` and `--api` need one, `--config` does not), is a typed start error. |
| `UI_QT_SESSION_ARGS_PARSE` squelch cases | Live decode switches through the real bridge, queue and engine options, one command each: Explore Auto to NFM or AM brings the default in (AM keeps the configured Noise, which it runs as Auto), P25, DMR or TETRA leaves it exactly off; a refused switch, a squelch the user set, one a saved system or the Advanced arguments name, and one set from outside the app (an Off, the default's own value, a level) are never touched; a recreated bridge needs nothing to take back. A generated scan list's NFM row carries no squelch and the parsed session holds the default. |
| `UI_QT_SCAN_LIST_TARGETS`, `ENGINE_TRUNK_SCAN_SCAN_LIST` | Each generated row's squelch: saved Noise on an AM row as Auto, a saved dynamic squelch on a digital row as `off`, saved levels as whole dB, and none on a row with none of its own. The generated lists load through the real parser and coordinator and rotate once and back: on audio input each row runs its own or the session's; on a test radio (an RTL input whose retunes a rigctl peer makes) the plain analog rows run the default, the receiver hears each row's setting, and the readout marks the default. |
| `UI_QT_PERSISTENCE`, `UI_QT_BACKUP_MODEL` | The `radio/squelch` preference: `noise+10` when absent or damaged, repaired on the next write, kept in backups; a restore of a backup without it brings back the default. `clearRadioSetting()` removes only the named key. |
| `APP_COMMAND_QUEUE` request-answer case, `UI_QT_METRICS_MODEL`, `tst_radio_persistence.qml`, `tst_radio_squelch_auto.qml` | A tagged squelch setting is answered in `dsd_state` once handled, with whether it was applied or refused, and the drain's state publication carries both with the scan scope's configured squelch (a default edit beneath a -Y row's own squelch is answered as applied, a refused request for the setting already in force as refused). The Radio sheet saves a request only on its answer: applied, the setting it asked for (a restore's level, a default edit beneath a row's own squelch at once, before the fix held until the row ended); refused, nothing (before the fix a refusal equal to the setting in force was saved); never from an older snapshot. A failed clear or squelch save shows under Auto and Noise too, apart from the level-only warning (the audio sheet no longer says changes are saved); the cleared note promises nothing about the next start; clearing a held saved Auto on audio input hands the keyboard to dB; the Radio sheet marks the app's default `default` on its status line and in its spoken reading. |
| `UI_MENU_ACTIONS` this-channel prefill case | The terminal "This channel" squelch prompt opens a row that follows a session level on its nearest whole dB from -120 to -1, which the prompt takes back: -65.5 dB opens as -66, -0.25 dB as -1 and -130 dB as -120 (before the fix -65, 0 and -130, which the prompt refused). |
| `ENGINE_CHANNEL_SCAN` analog-default case | The real -Y coordinator, its staging included, on an NFM radio session with the default, against the shared stand-in for the receiver's gate (`tests/test_support/channel_gate_fake.c`: the receiver's rules, a closed start on a new analog channel, the digital gate on the digital family, a write applying to the channel on air): each row's retune is marked a new channel; the receiver keeps the row on air's gate until it lands, starts an nfm or am row closed there, runs a dmr row's landing on the digital gate (the session's off, never the nfm row's noise default, round 7), and opens it at the row's commit on the row's gate (nfm noise +10, an am row's own off, a dmr row's off, nfm again); a settle while a row's tune is outstanding writes nothing; a pending nfm tune stays closed from its landing to its commit; a failed tune lands nothing and the receiver stays on the nfm row under its noise. Before the round-1 fix the am and dmr rows kept noise. |
| `APP_COMMAND_QUEUE` stream-open case | The RTL-SDR row back from PCM opens its stream with noise +10 in the options (before the fix: mode 0, the default synced after the open); a config with only `[mode] decode=analog` starts the monitor closed at its analog request, which the decoder opens on the default, and `decode=dmr` lands the digital request on Off (rounds 6 and 7). The switch to PCM runs the default's policy as its command does (an idle drain runs none, round 7). |
| `ENGINE_TRUNK_SCAN_RUNNING_RECEIVER` (Qt builds with the radio pipeline, POSIX; in the android-ci Qt UI job) | The app's generated mixed list (a DMR and an NFM frequency row from `scan_list_targets()`, started with `session_args_scan_build_lists()` and the Settings default, so `--squelch-analog-default noise+10`) run by the real engine and trunk-scan coordinator on a running rtl_tcp receiver: `tests/test_support/rtl_tcp_fixture_server.{h,cpp}` plays committed fixtures for the frequency the stream tunes (held up to the 1.536 MHz rate, placed at the stream's fs/4 offset, restarted at every retune). Per visit, from the decoder's reads and the speaker hooks: the DMR row decodes voice with no dynamic squelch and no sample flagged closed; each NFM visit, the second after the DMR row too, runs the noise squelch, flags the receiver noise it lands on closed (at least 0.4 s of the 0.8 s lead) with none of it played, and plays the speech after it. The NFM row's own dwell is 3.5 s (the list's 1 s): the session's first landing on an analog row brings its first samples 0.8 to 2 s late in a Debug build (the demodulator designs the noise squelch's plan, tens of ms when optimized; later landings take it from the cache and play in about 0.15 s), which a shorter dwell lets expire before the speech. About 30 s of real time. A receiver that delivers no samples, or a scan that never leaves its first row, fails on any host. The scan's dwell runs on the real clock, so a host too slow for it gets a CTest skip (77) with the visits printed, not a verdict: before the session the case times a noise squelch plan design for a 48 kHz channel (the median of three) (the work a first analog landing waits for, which takes 8 to 13 times as long in the running session), and skips when it takes over 200 ms (104 ms in a Debug build here, about 400 ms under ASan/UBSan, where the first NFM landing gets no samples within its 3.5 s dwell). The measure is independent of the receiver and the scan, so a broken rotation is not taken for a slow host: with the coordinator never advancing the case fails on "the scan never left its first row" (before, its real-time share over the finished visits came out 0% and it skipped). A share over the whole run would not do either: under ASan it still read 81% (the stalled visit costs one dwell), and a row that never delivers would lower it as a slow host does. A receiver that keeps the DMR row's Off on the NFM row (no push at the target switch), or rows that never take the default, hold the scan on the NFM row's noise, and the case fails for want of a second visit. Round 7: the receiver counts where each FM monitor block is produced the samples a closed start mutes (`rtl_stream_squelch_status::closed_samples`, for the latest one; round 8: every block that took its closed gate counts, one the demod thread finishes after the opening write included, and only the analog monitor is counted) and the samples produced open with no dynamic squelch judging them (`unjudged_samples`), so samples still buffered at a read are judged by the gate that produced them, not by the status at the read. No FM monitor sample is produced open without the noise squelch over the whole run (the DMR row's Off never reaches the NFM row; red when the receiver runs the digital gate on the analog family), and each NFM visit's closed start mutes at most 250 ms of produced audio. Measured here: each closed start lasts about 100 ms of wall time after an rtl_tcp retune (100.7 to 100.8 ms) and mutes 0 produced samples (0 ms of produced audio), since the retune's first samples are produced after the decoder's write; with the write held back 400 ms (a test-only delay) it mutes 18102 samples (377 ms), so the count is live. |
| `ENGINE_TRUNK_SCAN_RUNNING_RECEIVER_LEVEL` (same host, `--saved-digital-under-level`) | The same rotation with the digital row from a saved DMR system whose saved squelch is `auto+12` (the generator writes the row's `--squelch off`, B13) and an Advanced `--squelch -1`, which ends the analog default. The DMR row runs its own off on every read and decodes voice; the plain NFM row runs the session's -1 dB level on every read, the default not in force, no dynamic squelch, and nothing plays (speech included). Without the generator's `off` the DMR row inherits -1 dB and decodes nothing. About 20 s. It designs no noise plan, so the plan-design skip does not apply to it (review round 6): it runs and judges on every host. |
| `UI_MENU_SERVICES` suspended-scope recovery case | A failed change's recovery (`svc_rtl_restart_recovery_locked()`) under a suspended -Y scope reopens the stream (closed on the analog family, round 6) and marks the decoder's write due once (`dsd_engine_receiver_gate_due()`, rounds 6 and 7), which resolves to the row's gate from the profile restored: an nfm row with no squelch of its own on a DMR session to the analog default (Noise +10), one with its own level to that level, the default's standing in the options the session's throughout; the options hold the configured Off again for the resume. A change that ended the default under the suspended scope resolves the inheriting row to the session's Off, the own-level row to its level (round 3). |
| `ENGINE_SIGNAL_SEARCH` restore-default case | Stop on an NFM session running the analog default: the session comes back on a new channel the restore retune is marked as, and its live family request goes out under the decoder's gate hold (round 7), the holds balanced, and the session's gate resolves to Noise +10 once its settings are back, which the decoder writes once the retune and request have landed. Before the T10 fix the family request found the scope's Off pushed and the default came back only at the next drain. |
| `UI_MENU_AIRSPY_CONFIG_SQUELCH_DEFAULT` | A failed Airspy config (a reopen for the bias tee or the sample rate rolled back, or a frequency the rigctl peer refuses with the Airspy running on): without squelch keys the default stands as before over the session's Off; with them it stays ended over that Off, and the Airspy that runs then runs that Off. A config with 852 MHz and `rtl_sql = -1` over the inherited noise +10 reopens the Airspy, whose start opens on -1 dB with nothing tuned or pushed (issue #1174); an `[input]` with only `rtl_sql` (no source) sets the running Airspy's squelch from it, Off or -50 dB, and the receiver hears it. The receiver is the shared stand-in: with rigctl tuning the peer the -1 dB is written for the channel the receiver is on; with a manual tune accepted and in flight, a config that names no frequency applies, the decoder writes nothing while the timed-out tune is followed, the receiver keeps noise +10, starts the retune's channel closed where it lands and runs -1 dB from the drain after the engine's poll of the tune (`dsd_engine_manual_tune_poll()`); when that retune fails late the drain after the poll writes -1 dB for the channel the receiver stayed on; and when a second tune is refused at once while the first is in flight, the first's late landing still ends on -1 dB, never muted. |
| `UI_MENU_SERVICES` shadowed-edit case | Round 5: under a row on air with its own -40 dB, a configured -20 dB edit by level and by setting settles the receiver (the engine resolves each channel, a landed -Y row included); here it runs the row's -40 dB. Red on c1deb8d91: the edit, shadowed, handed the receiver nothing. |
| `UI_MENU_AIRSPY_CONFIG_TUNING` | An Airspy config with a new frequency reopens the device on it, whatever a live tune would have met, and the start opens on its `rtl_sql` (-55 dB); a failed start puts the old frequency back (issue #1174). |
| `UI_CONFIG_LIVE_RADIO` Airspy cases | Over a stream fake that counts opens, native control writes and tunes (issue #1174): a new frequency, gain or bias tee reopens once and writes nothing live, and a failed start puts back every receive-side value, the save's text included, and says why; squelch and volume alone stay live; a config that names a frequency waits for an unanswered tune; the frequency is compared with the receiver's; a scan keeps its row; the rigctl peer is tuned first; an unreadable frequency is ignored; unconfirmed controls reopen for any config; a gain the mode does not use reopens nothing and is kept; an Airspy is asked for no `rtl_ppm`, and an RTL-SDR's gain waits beside it. No Airspy hardware is used. |
| `UI_CONFIG_LIVE_RADIO` RTL-SDR, rtl_tcp and rigctl cases | A config that repeats the opening `[input]` stays on the tuned channel, takes a gain back in one restart and undoes no other live edit; keys it omits keep their values; under a scan an input it opens, a stopped one included, opens on the row; the rigctl peer goes first whichever radio ran, goes back to the frequency it had confirmed, is asked again once its answer was lost, and one that moved, or may have, leaves the carrier; a receiver that replaces an I/Q replay or raw stream asks it too (issue #1174). |
| `ENGINE_CHANNEL_SCAN` gate-that-can-land case | A typed list on an NFM radio session with the default (nfm rows noise +10, dmr rows off): a pending step or go-to whose tune fails late, and a deferral at the tune, leave the receiver on the nfm row under its noise; a retry dropped because its row changed in place after its landing leaves the landing closed while the restage is outstanding, then, with nothing outstanding, the decoder writes the gate of the row still on air (noise), so nothing stays muted (round 7); a go-to refused (or deferred) before either backend moved, over a pending go-to of an nfm row, leaves that go-to's landing closed until its commit opens it on the row's noise; a stream that reopens on the row's frequency while a go-to of a dmr row is pending opens closed and stays closed while the go-to is outstanding, and the reopen's restage lands on the digital gate and commits the row's own. Round 7 (P1): a stream that reopens while a go-to from an nfm row with its own -40 dB to an nfm row with the default is pending, on the incoming row's frequency, stays closed (never -40 dB there) until the restaged row commits on noise +10. |
| `ENGINE_CHANNEL_SCAN` pending-across-commands case | Review rounds 4 to 7: with a dmr row on air and a go-to of an nfm row pending, a command that changes nothing suspends and resumes the scope: the receiver keeps the dmr row's off until the retune lands, then runs the nfm row closed, through a resume before the decoder polled the landing (the go-to still outstanding), until the row's commit opens it on noise +10. Then a live Off edit over a pending nfm go-to ends the default and a second go-to refused before anything moved reinstates it: its landing runs closed and the commit opens it on Off, the gate resolved then. |
| `ENGINE_CHANNEL_SCAN` writes-wait-for-the-tune case | Review rounds 5 to 7: with the dmr row on air and a go-to of an nfm row with its own -40 dB pending, a configured -20 dB edit writes nothing while the go-to is outstanding (the dmr row keeps off); the nfm landing runs closed, never -20 dB, until the row commits on -40 dB. With the nfm row 0 landed and not committed, an edit of the outgoing dmr row (-45 dB) never reaches the receiver, which stays closed until the row commits on the configured -20 dB it inherits; configured edits between a landing and its commit leave the landing closed and the commit writes the gate resolved then (-40 dB kept by a row with its own, -30 dB taken by one that inherits). |
| `ENGINE_CHANNEL_SCAN` round-9 cases | A typed go-to of an nfm row that lands with a stale profile (the row edited while its tune was pending) owes its commit; the list then replaced without that row drops the retry, and no settle writes the outgoing dmr row's Off onto the new frequency: the receiver stays closed until the next row commits (red before: opened on Off). A dmr row with its own -40 dB rotating to a dmr row with none, session Off: the second row's landing runs Off from its first block, before its commit (red before: -40 dB). The dropped-retry step of the tune-that-can-land case now expects the receiver closed until the next commit (it expected the nfm row 0's noise before). |
| `ENGINE_CHANNEL_SCAN` idle-settle case | Rounds 5 to 7: on a dmr row (a digital session), 100 idle settles write nothing and read nothing of the receiver; a settle after a change writes; on an nfm row 100 idle settles write nothing and read only whether a closed start waits (one lock-free load each); a closed start nobody waited for (a tune that landed late) is written at the next settle, so no channel stays muted. Mutation-red without the closed-start check. |
| `APP_COMMAND_QUEUE` idle-drain case | Rounds 5 to 7: 1000 empty drains on a DMR radio session resolve no gate (`dsd_scan_mode_channel_squelch()` wrapped and counted), write none, read nothing of the receiver and run no analog-default policy (`dsd_squelch_analog_default_sync()` wrapped and counted, round 7, P2); a command then re-resolves and leaves the receiver on the session's gate. Before round 5 every drain resolved the gates and took the retune-profile lock (1000 of each); before round 7 every drain ran the default's policy (mutation-red). Round 12: with a write due and a receive request the receiver holds pending across 50 drains, no drain looks the session's squelch up (`dsd_squelch_channel_gate()` wrapped and counted) until the request settles, when the next drain looks it up and makes the due write (red when the lookup is moved above the outstanding check: 50 lookups). Round 13: the command that follows must raise the resolve count taken after that settled drain (red when the command settles nothing; the old `> 0` check passed it). Round 16: the wrapped counts run in the count-only `APP_COMMAND_QUEUE_COST` entry; `APP_COMMAND_QUEUE` keeps the drains, writes and reads. |
| `IO_RTL_RETUNE_PREPARE` closed-start case | Round 7, "closed start, no IDs", on the real receiver (`rtl_stream_test_channel_gate()`): an NFM retune marked a new channel leaves the channel on air its gate while outstanding, and its landing through the controller's finalize or an external backend starts closed (a level no power reaches, `rtl_stream_gate_closed_start()` reporting it) whatever the profile's family did there (superseded by a live family request, or refused for a width the rate cannot run: the tuner moved); the decoder's write opens it; a profile cleared before it was taken changes nothing, nor does a retune nobody marked; a profile for the mark alone starts it closed and lands nothing else (the family, symbol rate, timing and a queued live analog request as they were). A live family request into the analog family starts closed at the demod thread's take, one onto another analog kind (AM) too, a width change on the same kind keeps the gate; one into the digital family runs the digital gate the decoder gave (-40 dB, never the analog noise +10: round 7, P2), as does a write that finds the receiver digital and an unmarked retune (a hunt) that lands the digital family from an analog channel; one refused as it is asked for changes nothing. A marked retune that retires a queued analog request starts closed, and the symbol-only request after the write keeps that gate. An analog open starts closed with the closed-start count and duration started over (round 7, P3), and the decoder's write opens it and counts one closed start. Mutation-red with the digital landing keeping the analog gate, a write ignoring the family, or the open keeping the last duration. Round 9 (each red before its fix): an AM channel's closed-start blocks before a delayed write and its open blocks under Off are counted (`got=0` before); a block produced on a marked landing's closed start, after the channel ran noise +10, is muted and publishes no dynamic squelch (it read as the tracker running before); the public squelch setters run through the gate (Off by a setter, then the decoder's noise +10 write runs; a setter ends a closed start, counted); a digital row's own -40 dB runs on its channel but not on the next digital row's marked landing, which runs the session's Off, an unmarked grant retune keeps -40 dB, and 50 symbol requests on the digital family (a P25 Phase 1 CQPSK re-push) take the gate's lock 0 times (50 before); an open the decoder resolved the gate for runs it with no closed start, and the next open starts closed. The gate write race's landings each wait for a write, so the case runs on one core (`taskset -c 0`; 1 in 20 runs found no write before). Round 12: on the digital family, 50 polls of the squelch status the telemetry reads read nothing of the setting the receiver runs (a read count in the internal test hooks), and one `rtl_stream_get_squelch_running()` after them reads it once (red when the status reads the running setting and drops it: 50). Round 13: what is counted is every load of the gate word (a counting wrapper in the internal test hooks), so an inline load in the status fails too (red: 50). |
| `ENGINE_CHANNEL_SCAN` leave-to-a-digital-session case | Review rounds 6 and 7: leaving a committed nfm -Y row (noise +10) on a DMR session whose squelch is Off writes nothing (no Off run on the analog row) while the leave's digital family request is unsettled; its landing runs the digital gate (Off), and the decoder writes the session's gate once the request has settled. Mutation-red without the leave's gate hold, or without unsettled receive requests in the outstanding set. |
| `ENGINE_CHANNEL_SCAN` stalled-family case | Review rounds 6 and 7: nine live family switches that replace one another while the demod thread takes none: the decoder keeps no record of them and writes nothing while any is unsettled (an edit meanwhile leaves the receiver on noise +10); once the receiver has settled them, a -30 dB edit made meanwhile reaches it. Before round 6 an eight-entry history evicted the channel on air and later edits wrote nothing. |
| `ENGINE_TRUNK_SCAN` NFM-to-DMR rotation case | Review rounds 6 and 7 (heap fixtures for this case only): with the stand-in receiver, an nfm target on the analog default (noise +10) rotates to a DMR target (Off): the decoder writes nothing while the switch runs or its retune is outstanding (`dsd_engine_receiver_gate_hold()`, `dsd_engine_trunk_scan_retune_pending()`), so the analog receiver never runs Off; the DMR landing runs the digital gate and the decoder writes Off once the retune is observed. Mutation-red without the switch's hold. |
| `APP_COMMAND_QUEUE` same-input config case | Review rounds 6 and 7: a config that keeps the running SoapySDR input, sets no squelch key and turns the NFM session (noise +10) to DMR never runs Off on the analog family (the decoder writes nothing in the middle of a command); the digital family request lands, and the receiver runs Off on the digital family. |
| `APP_COMMAND_QUEUE` refused-family case | Review rounds 6 and 7 (heap fixtures for this case only): a switch from the DMR session onto the NFM monitor, refused where it lands (the stand-in holds the request unsettled until the demod thread takes or refuses it): the decoder writes nothing meanwhile, so the DMR receiver never runs the refused monitor's noise +10 and keeps the session's gate; a squelch edit after the refusal reaches it. |
| `APP_COMMAND_QUEUE` overlapping-requests case | Review round 7 (P1, P2), on a DMR session (its own level) with the default: NFM selected, then a tune before the demod thread takes the family, landing first on the digital family or after NFM (closed again); NFM pending, then a tune refused at once; DMR -> NFM -> DMR with NFM taken while DMR is queued (nothing written meanwhile); a control-channel hunt that retires a queued NFM -> P25 request (its digital landing runs the session's level, never noise +10). Each ends opened on the gate of the channel the receiver runs (noise +10 on the analog family, the session's level on the digital one), never running the session's level on the analog family or the default on the digital one, and an edit after the hunt reaches the receiver. These need the round-7 model (no channel identities), so they have no form on the earlier channel-tagged design; mutation-red without unsettled receive requests in the decoder's outstanding set. |
| `ENGINE_MANUAL_TUNE_PENDING` late-success case | A timed-out tune is awaited (`dsd_engine_manual_tune_awaited()`, in the gate's outstanding set, issue #899 round 7) until its completion is polled, and the poll that settles it marks a gate write due. |
| `IO_RTL_TCP_FIXTURE_SERVER_STOP` | Review round 7 (P3): the in-process rtl_tcp fixture server's `stop()` returns within 2 s (3 ms here) while a client stays connected at 2.4 MS/s and reads nothing: the accepted socket is nonblocking, so the bounded send wait sees the stop. Mutation-red (a blocking accepted socket, as before): `stop()` hangs until the 20 s CTest timeout. Round 8: `stop()` is timed only once the server reports a send that found the socket full (`RtlTcpFixtureServer::wait_for_backpressure()`, 20 s deadline), not after a fixed sleep, so a server that had not stalled yet cannot pass it (mutation-red: with the signal never raised the case fails at its deadline). The server sets `SO_NOSIGPIPE` on accepted sockets where `send()` has no `MSG_NOSIGNAL`. |
| `RUNTIME_SCAN_MODE` suspended-leave case | Review round 6: a command suspends the scope of an nfm row with its own -40 dB, edits the session's squelch to -25 dB and leaves the scan: the leave resolves the session's gate from the options the command left (-25 dB). Red without the fix: the stale configured copy (-80 dB). |
| `ENGINE_TRUNK_RETUNE_REGRESSION` scan-tune new-channel check | `dsd_engine_scan_tune_to_freq()` marks the retune a new channel when asked (rounds 6 and 7) over the profile its preparation queued, bound to the row's frequency, and unmarks it once the tune returned without taking the profile; nothing when not asked. |
| `APP_COMMAND_QUEUE` config-under-a-row case | A DMR session with the default, an inheriting nfm -Y row on air, a config apply with the scope suspended: a same-device SoapySDR `[input]` without squelch keys leaves the running receiver on noise +10 and tells it nothing; with `rtl_sql=-60` the default ends and the receiver and the row run -60 dB; another SoapySDR device reopens the stream (closed on the analog family only, rounds 6 and 7; the row's landing on the analog family modelled before the apply) and the receiver ends on the row's noise +10, never the configured Off. |
| `APP_COMMAND_QUEUE` reopen-gate case | Review round 4: a -Y row that declares no mode on a DMR session, and a config that sets `[mode] decode = analog` and reopens the SoapySDR device with the scanner kept: the new stream opens on the analog monitor and noise +10 (before the fix: Off, the default only at the resume). A config that reopens the device and turns the scanner off opens it for the DMR session on Off, not on the outgoing nfm row's own -40 dB (before the fix: -40 dB). Round 12: whether the analog reopen started closed is read right after its start, not at its create, so a reopen started resolved and open fails though the decoder's write corrects the gate before the end (red under that mutation; the create-time reading passed it). |
| `APP_COMMAND_QUEUE` FM-to-AM refusal publication case | An FM-to-AM switch refused where it landed on an NFM session with the default: the empty drain that puts Analog back publishes FM with noise +10 marked as the default, as the live options hold it (before the fix the published options read Off, not the default). |
| `ENGINE_RUN_SETUP` banner case | The SoapySDR tuning notice of an NFM start with the default reads `SQ=noise+10dB (default)`, a digital start's `SQ=off` (before the fix: `SQ=off` for both). |
| `UI_QT_LISTENER_SQUELCH_*` startup checks | The fixture sets no squelch: the channel's squelch is read at the lifecycle's start and the receiver's dynamic squelch status at the first block read, so a startup path that resolved the default after the open fails (the old fixture, which synced itself, passed). Round 9: at the lifecycle's start (the stream started, the audio output, rigctl and the frontends' start done, the main loop not yet run) the receiver must run the resolved gate, not a closed start (red before the fix in every analog case: `closed start (1)`); and the samples the first read returned must have been produced under it, read from the receiver's production counts (no closed start, no sample a closed start muted, under a noise setting none produced open without it, under Off on the monitor all produced open), apart from the status at that read. `_OPENING_NFM` and `_OPENING_NFM_OFF` replay the transmission from the capture's first sample (then 2 s of noise) on the NFM saved system: it plays from 320 ms (its talker starts at 250 ms). The replay is decoder-paced, so it produces nothing before the decoder's first read: the closed start shows at the lifecycle's start, not as muted samples here. Round 10: at the lifecycle's start, before the decoder's first settle, the setting the receiver's next block takes (`rtl_stream_get_squelch_running()`) must be the channel's own (noise +10 under the default, Off under Off), so swapping the analog and digital gates at the engine's startup handoff fails every noise case; the opening cases count audible time inside the transmission only (its carrier from the capture's first sample), not the noise after it; `_SECOND_SESSION_NFM` stops a first session with a receive request its stream never took (queued in the stop hook, still pending there), then starts the NFM session in the same process: no closed start (red before the stop settled such requests: `closed start (1)`). |
| `ENGINE_SCAN_TIMING` owed-commit cases | Review rounds 11 and 12: a -Y DMR row's tune lands stale and its restaged tune fails, so the scan owes a commit with nothing in flight (frames held, gate closed), while the row keeps syncing every second (`-t 2`, cap and voice-only off) and the engine's real `noCarrier()` decides. The recovery step comes 2 s after the failure, held or not, never before; the `-Y` timing publication counts down to that step (`Retune retry`, the deadline equal to the step's decode time and unmoved by the syncs; red before: a hangtime deadline 7003, then 7004, against a step at 7002). When the recovery step stages no tune, onto a zero-frequency placeholder or a row whose preparation fails (`dsd_scan_mode_prepare()` wrapped), two passes at the step's decode time take one step, the next comes a full `-t` later and the publication counts down to it (red before: the row after the placeholder tuned on the second pass; the failing row was retried on every pass). Round 13: with the carrier quiet (last sync 7000 s) a preparation failing at 7002 is not retried at 7003, though the hangtime rule has run out, but at the published 7004 (red before: retried at every pass from 7003); a 10 s recovery whose `-t` is edited to 1 s one second in reads 9 s left of 10 (red before: of 1); a healthy digital pass (a typed DMR row syncing, nothing owed, avoided or capped) makes one decode clock read and one scan extension lookup in the real `noCarrier()` (`dsd_decode_now_mono_s()` and `dsd_state_ext_get()` wrapped; red with a separate clock read for the recovery, or a lookup while none is armed: 2). Round 14: the pass's `-Y` timing tick makes no call for the owed recovery's window (wrapped; red when the tick skips the armed flag: 1), no clock read and one scan lookup. These counts, and the idle-drain case's resolve, default-policy and session-lookup counts, are checked by the count-only `ENGINE_SCAN_TIMING_COST` and `APP_COMMAND_QUEUE_COST` entries (disabled with every `--wrap` test in a test build that may use LTO, above); `ENGINE_SCAN_TIMING` runs the pass and its tick for their behaviour. |
| `APP_COMMAND_QUEUE` restart-session case | Review rounds 10 to 12: a stream restart under a pending tune (`DSD_APP_CMD_RTL_RESTART`) opens on the session's own squelch, Off and again at -55 dB (the outgoing DMR row runs its own -40 dB), exactly, at the open and at the next row's landing before its commit (red at -55 dB when the service resolves the start with the blocked resolver, whose zeroed session reads as Off). |

#### M17 voice output (issue #658, regression cases)

| Case | What it pins |
| --- | --- |
| `M17_STATE_DISPATCH` output-format case | Both payloads (two 160-sample codec frames at 3200, one 320-sample frame at 1600) play as two 160-frame blocks in each format: s16 or f32, mono or stereo, on UDP and, through the `dsd_audio_write` wrap (GNU and Clang off Apple), on a local stream. The wrap copies frames x channels samples as a backend reads them, so under ASan a short buffer is a report; on a two-channel stream both channels carry the decoded frame at full level. Every f32 sample equals the chained s16 sample / 32768, and the device receives those same s16 samples under `-y`. `-g 3` triples the samples `-g 1` passes through in both formats. The existing UDP, mute and stamp cases now count 1600's two blocks and stage into initialised output buffers. |
| `CORE_AUDIO2_HELPERS` decoded-PCM case | `dsd_audio_play_decoded_pcm16()` against gates stubbed to mute: a forced talkgroup mute, a blocked record policy and a stale NXDN cipher with no key never mute a settled frame in any format, channel count or sink; a stale X2 slot cannot select slot 2 for M17; a 330-sample buffer runs the slot 0 chain and short staging exactly twice; the slot 1 switch and the mute still apply; the static WAV records what slot 1 plays in both formats and the per-call WAV every frame; a state with no output history plays nothing; the public mixers keep the policy verdict; `dsd_audio_play_decoded_pcm16_record()` with record 0 still plays but writes neither WAV. |
| `RUNTIME_CLI_PARSE` encoder-rate cases | `-fZ` opens the digital output at 8 kHz mono; `-fB` and `-fP` keep 48 kHz. Explicit `-8` survives every supported manual selector in either argument order, including after an analog preset. |
| `M17_STATE_DISPATCH` IP bounds cases | Every truncated stream/control prefix uses an exact-sized allocation and leaves state untouched; a valid MPKT shorter than a stream frame reads only its own header. A sender-shaped 52-byte text-metadata packet retains its final nonzero application byte, with only the two CRC bytes excluded from the payload. ASan checks those bounds. |
| `DECODE_IQ_M17_VOICE_OUTPUT` (Codec2 builds) | The M17 fixture on stdout: `-fz` whole s16 frames, `-fz -y` twice its bytes, `-fa` twice, `-fa -y` four times; `-g 1` and `-g 50` differ. |

#### M17 encoder microphone level (issue #518 B17, regression cases)

| Case | What it pins |
| --- | --- |
| `M17_STATE_DISPATCH` microphone cases | `encodeM17STR()` over a scripted UDP microphone (40 ms reads of a 1 kHz tone and noise, keyed by the TX toggle between reads), at 3200 and 1600 bit/s, the fake Codec2 logging each frame's level. A settled tone reaches Codec2 at the AGC's target (-10 dBFS peak). Loud room noise while unkeyed leaves the next transmission at the level the last ended on (before this fix it came out 12 dB low). A 120 ms transmission 12 dB louder leaves the next one exactly 12 dB lower, and one longer than 250 ms whose gain rose over its end leaves the next one 0.8 dB on (one read's release); a rollback at each key-up plays the first at full level and the second 4.2 dB down. A second encoder session on the same decoder state opens at the reference gain, as the first did, not at the 18 dB boost the first learned. |
| `M17_STATE_DISPATCH` VOX key-state case | The VOX on a -40 dBFS level squelch, over transmissions, short gaps that hold it keyed and long ones that unkey it: `m17encoder_tx` as each read starts matches, read for read and at both rates, the sequence the encoder produced before the microphone learned its key state (a second VOX count per read unkeys it 18 reads early). The read that keys it plays its tone at the target from its first frame, which a key state one read late does not (+1.8 dB). |
| `M17_ENCODER_CODEC2` (Codec2 builds) | The same encoder with real Codec2 at 3200 and 1600 bit/s, over a steady vowel with loud room noise, a 120 ms transmission and a long one between key-ups. A replay of the input through the microphone chain with the script's key state, encoded by the test's own Codec2, matches every frame sent bit for bit, so its levels are the encoder's input: the settled vowel peaks at -10 dBFS, and the key-up levels hold as in the microphone cases. The raw decoded output (the sent bits through the test's own decoder) stays within 3 dB of the input and follows its level changes within 3 dB: Codec2 sends each frame's energy in steps of about 1.6 dB, decodes this vowel up to 2.4 dB off its input and tracks a level change up to 1.9 dB off (at 1600). The encoder's monitor, at a fixed `-g 3`, plays within 0.2 dB of the raw decoded output over the run and within 1 dB on each vowel read past a key-up (a monitor that took `-g 3` is 9.5 dB off). Samples, and noise or key-up reads, are not compared read for read: Codec2's unvoiced phases come from one process-wide generator, which the monitor's decoder and the test's draw from at different times. The limits hold, with the measured worst cases above, on the system libcodec2 1.2.0 and on dsd-neo's pinned Codec2 fork (the one Windows and macOS build) compiled with GCC -O3, with Clang and FMA contraction, and with -ffast-math. The test runs wherever Codec2 is found, so on the Linux, macOS and Windows ctest jobs (Windows finds the DLL through the `win-msvc-debug` test preset's PATH). |
| `DSP_ANALOG_VOICE` hold case | `dsd_voice_agc_process_held()` at 8 and 48 kHz: loud and quiet held input moves no gain and stays within the target, nothing rolls back after a short or a long run, and playing again goes on from the held envelope and its hold time. |
| `CORE_VOICE_LEVEL` encoder monitor case | `DSD_VOICE_MEDIA_TX_MONITOR` frames play at unity under auto and `-g 3`, are held at the -1 dBFS ceiling, and leave a taught slot's speech AGC field for field as it was (what it learned, its gains and limiter, and how far its frame and pitch state ran). |

#### Auto squelch replay cases

The `DECODE_IQ_ANALOG_SQL_AUTO_*` cases replay `nfm_burst_synth` and `am_burst_synth` (noise, a carrier from 0.30 to
0.55 s, noise) under `--squelch auto` and hold each to one set of bounds: first audible block at 300-360 ms, 240-320
ms audible at -40 dBFS, stream time 700-800 ms, no clipping. Both measure 320 ms and 280 ms through FM and AM: the
floor is learned from the opening windows, the gate opens 20 ms into the carrier and closes within a window of its end.

| Case | What it pins |
| --- | --- |
| `_NFM_BURST`, `_AM_BURST` | The gate's edges on a burst after learned noise. |
| `_NFM_BURST_HOT`, `_AM_BURST_HOT` | The same capture 10 dB hotter (`--analog-iq-gain-db 10`, 0 bytes clipped), the same bounds and measurements: the setting follows the floor, not the receiver. |
| `_NFM_MARGIN`, `_AM_MARGIN_HOT` | Each carrier stands about 20 dB over its channel's noise (it still opens at `auto+20` and not at `auto+21`, `+22` on AM); under `auto+30` nothing is audible at either level. |
| `_NOISE_FLOOR`, `_AM_NOISE_FLOOR` | Ten seconds of receiver noise (`noise_floor`) never open it. Its 16 LSB noise cannot be scaled 10 dB without clipping, so it has no hot twin. |
| `_NFM_REAL_CARRIER`, `_AM_REAL_CARRIER` | A carrier is never learned as floor: `nfm_ctcss_real` and `am_airband_real` hold their carrier throughout and play whole after the first 40 ms window (5940 of 6000 ms, 7940 of 8000), within 60 ms of their audible time with the squelch off. |
| `DECODE_IQ_SCAN_SQL_AUTO_ROW` | A `-Y` row's own `--squelch auto` on a digital (`-fa`) session gates the burst as `-fA` does. |
| `DECODE_IQ_ANALOG_NEG_SQL_LEVEL_HOT` | The burst bounds under a fixed `-35 dB` on the hot copy fail: that level sits 2.5 dB over the burst's noise at its own level and 7.5 dB under the hot copy's, which opens on noise from the first block (740 ms audible). |
| `DECODE_IQ_ANALOG_NEG_IQ_GAIN_CLIPS` | A gain that would clip the copy stops the host (exit 2). |
| `DECODE_IQ_ANALOG_SQL_AUTO_{NFM,AM}_DETERMINISM` | Fast, jittered and realtime replays hand the sink the same gated audio (the replay sink's hash, 14 writes of 960). GNU `--wrap` builds only, like the other sink cases; the monitor reads one sample at a time, so there is no short-read leg, and 280 ms of audio cannot back up a stalled sink. |

What each case can catch was checked by mutation. A tracker that never learns a floor passes the burst cases (while
learning, the gate opens on carrier windows only, which is what lets a scan land mid-transmission) and fails both
margin cases. A sink that ignores the per-sample flags fails every FM case and both determinism cases; the AM cases
still pass, because the AM detector writes silence for a closed sample itself (`am_demod_flagged()`: its output,
the envelope over the held carrier, means nothing without a carrier), so on AM they pin the detector's handling of
the flags instead.

The floor plan's model of the whole half-band cascade and the reader's resampler (issue #899) was A/B'd on a real
multi-pass capture too: `tools/replay_ab.sh --metric analog` on a 269 s off-air recording read at 16 kHz through six
passes, against `main` over 4 realizations (the determinism control read +0.00 on every metric), played 3.3 s from the
transmission 120.7 s in, where `main` played 267 s of idle noise from 40 ms.

#### Level squelch replay cases

The level squelch (`--squelch <dB>`, a row's `--squelch-db`) gates each demod block whole on its channel power, and a
replay's demod block is one capture chunk. With a fixed 64 KiB chunk that was 683 ms of a 48 kHz capture: both chunks of
the 0.75 s burst started on noise, so a level that kept that noise out never played the carrier, and on a 2 s version a
fixed `-20 dB` played from 683 ms to the end (issue #626). A chunk is now at most one live transfer, 256 samples
(5.33 ms) here, the block a live default chain hands the demod, so the level gate opens and closes within one such block
of the carrier's edges, as on air. The monitor then keeps or drops each 20 ms block by the power at its last sample,
live and in a replay alike, so the sink's edges fall on its blocks; the cases pin those blocks exactly.

| Case | What it pins |
| --- | --- |
| `IO_RTL_REPLAY_CHUNKING` | The gate itself: on `nfm_burst_synth` under -28 dB exactly one run of blocks opens, the first starting 131 samples before the carrier's key plus the channel filter's 67-sample delay and the last ending 157 samples after its unkey plus that delay, both within one 256-sample block. Noise blocks read -37.8 to -36.4 dB, carrier blocks -16.8 to -16.6 dB. On 64 KiB chunks no block opens. |
| `DECODE_IQ_ANALOG_SQL_LEVEL_NFM_BURST`, `_AM_BURST` | `-fA --squelch -28` and `-fM --squelch -30` (AM noise opens at about -40 dB, its carrier blocks read about -20), audible from -45 dBFS: first audible 280 ms (the first open block starts 1.3 ms before the carrier as the channel filter sees it; on AM it reads -42 to -40 dBFS at the AM start gain), last audible 540 ms (the 540-560 ms block ends closed and is dropped), 260 ms audible, the whole span, so no block between is missing. On 64 KiB chunks nothing is audible. |
| `DECODE_IQ_SCAN_SQL_LEVEL_ROW` | The issue's case: a `-Y` row's own `--squelch-db -28` on a `-fa` session gates the burst the same way. |
| `DECODE_IQ_ANALOG_SQL_LEVEL_{NFM,AM}_DETERMINISM` | Fast, jittered and realtime replays hand the sink the same gated audio (13 writes of 960). |
| `DECODE_IQ_ANALOG_NEG_LAST_AUDIBLE` | The last-audible bound fails on its measured value: 540 ms against a 520 ms limit. |

`DECODE_IQ_ANALOG_NEG_SQL_LEVEL_HOT` still fails as before: on the hot copy every block's noise sits over -35 dB, so the
gate opens from the first block and plays the whole replay (740 ms).

#### Noise squelch design gate

The NFM noise squelch (`--squelch noise[+N]`, issue #518) opens when the FM discriminator's output above the voice band
quiets by N dB. The question before any C was written: does a quieting statistic read about 0 dB on noise at any level,
follow the carrier-to-noise ratio, and stay well above the highest threshold while a strong carrier carries wanted
modulation, at every plan the FM monitor runs? `tools/noise_squelch_model.py` (numpy/scipy, offline; CI does not run it)
answers it on `tools/squelch_model.py`'s tap harness and rate chains, with `dsd_fm_demod()`'s discriminator modelled
exactly. The design run whose results follow covered 365 distinct plans on the one-stage chains of that time
(historical; the tool no longer enumerates them):

- 119 plans from the 171 NFM combinations the harness then ran: every width, the unset default and every rate chain.
- 246 plans at custom widths: 11.0-12.4 kHz in 100 Hz steps and 13-25 kHz in 1 kHz steps, on every chain at 24 kHz or
  above.

Since issue #899 its chains are the shared chain identities, and the tool now enumerates 374 distinct plans:

- 231 on the chains without a reader: the 128 NFM combinations collapse to 85 plans, and 146 more at the custom widths.
- 143 on the seven reader chains (a replay or network source through the reader's resampler): the 54 NFM combinations
  collapse to 43 plans, and 100 more at the custom widths on the four 48 kHz reader chains.

It leaves out the stepped chains: it does not port the live step, and `DSP_SQUELCH_STEP_MODEL` holds their noise plans.
A reader row runs the shared chain model (`tools/squelch_chain_model.py`): the noise and every signal are made at the
source rate and run through the reader and the half-bands as the decoder centres them. A wanted signal is made as a
recording carries it, faster and low-passed to just under the source's Nyquist. The calibration is the C core's: the
reader's magnitude is folded into the cascade FIR, and the measurement band ends 800 Hz under the reader's pass edge,
the same guard as under the channel's edge (the reader's transition truncates a wanted signal's outer FM sidebands as a
channel filter's edge does). A wanted signal whose band (offset, deviation and highest audio frequency) passes the
reader's pass edge is measured as "edge", outside the gate. Where that edge is narrower than the channel, each tone's
offsets are taken against it too (its edge and half way, either side), so a passing plan covers wanted signals up to the
reader's edge as well as the channel's. `DSP_SQUELCH_READER` (`tests/dsp/test_dsp_squelch_reader.cpp`) checks the
reader's noise plan in C, on the 16 and 12 to 48 kHz chains below among others. `--chains TEXT` runs only the plans of
the chains whose name holds the text.

The shipped candidate is scored against the decoder's own calibration references: the tap harness's `noise` mode prints
the plan `squelch_noise_design()` makes for each chain (its band, held to the tool's, and every band-pass's p_ref from
the C core's 2 s calibration). The measurement windows keep the tool's independent noise, and the other candidates keep
the tool's own 2 s draw, which differs from the decoder's by at most 0.79 dB in a band-pass. The current full run of all
374 plans (46 minutes on 8 workers) passes every plan with a band. The 231 plans without a reader have 180 with a band,
and all pass: wanted 1st percentile 37.0 dB at worst (a 565 Hz tone at its Carson edge, 11.7 kHz at 39062 Hz), speech
39.0 dB, noise reaching N = 3 in at most 6.7e-5 of evaluations. The reader rows:

| Reader chain | Plans | With a band | Worst wanted p1 | Worst noise false-open at N = 3 | Calibration |
| --- | --- | --- | --- | --- | --- |
| 8 to 16 kHz (reader edge 3.6 kHz) | 5 | none: all run as auto | | | |
| 12 to 48 kHz (edge 5.4 kHz, band at most 3.8-4.6 kHz) | 32 | none: all run as auto | | | |
| 16 to 48 kHz (edge 7.2 kHz, band at most 3.8-6.4 kHz) | 32 | 28, all pass | 36.4 dB | 3.3e-5 | 0.36 dB |
| 40 to 32 kHz, one pass | 5 | 2, both pass | 43.2 dB | 0 | 0.29 dB |
| 112 to 64 kHz, two passes | 5 | 2, both pass | 41.1 dB | 0 | 0.19 dB |
| 250 to 192 kHz, two passes | 32 | 28, all pass | 38.5 dB | 3.3e-5 | 0.46 dB |
| 48,001 Hz at L/M 1/1 to 48 kHz | 32 | 28, all pass | 37.2 dB | 6.7e-5 | 0.43 dB |

All 88 reader plans with a band pass the gate. The worst at 16 to 48 kHz, 36.4 dB, is a 480 Hz tone 2220 Hz off centre
on a 15 kHz channel, an offset taken against the reader's edge. At 16 to 48 kHz the guarded reader edge, not the
channel's, ends the band for NFM 16 kHz and wider and with no channel filter (3800-6400 Hz). NFM 12.5 kHz keeps its own
channel guard (3800-5650 Hz). At 12 to 48 kHz NFM 12.5 kHz and no channel filter run as auto, as every 12 kHz row does.
The calibration column is the decoder's references' largest distance from the long-run reference through the real chain,
in any band-pass of the shipped candidate. Noise's loudest window is 3.38 dB on 16 to 48 kHz and 3.64 dB at worst
(48,001 Hz). Before the guard, the band ended at the reader's edge, and 12 to 48 kHz kept a 3800-5400 Hz band on 28
plans. Twelve of them held a wanted tone to 33.1-35.7 dB: tones whose band fits the source's 5400 Hz still have outer
sidebands that the reader's 5400-6600 Hz transition cuts.

Each chain's decimation runs ahead of its channel filter: a cascade of half-band stages, the 31-tap one first and
15-tap ones after, and the 15-tap stage droops inside the band. The model runs everything through the cascade as the
chain does: the noise, the calibration and every wanted signal, made at twice the channel rate. The stages before the
last are one 63-tap FIR sampled from their composite response, then the last stage runs as it is; the C core calibrates
the same way. For each plan the model runs:

- 600 s of noise.
- A tone sweep at the width's rated deviation, centred and at every offset the tone's own Carson bandwidth leaves in the
  channel (its edge and half way, either side). Tones run from 300 Hz in 5 Hz steps up to 800 Hz, where a tone's
  harmonics crowd the band, then in 25 Hz steps to 3000 Hz.
- Real NFM speech: the three excerpts' audio at rated deviation.
- CNR sweeps, and the real excerpts as recorded.
- Stress cases outside the gate: a carrier 1 kHz off centre past its Carson bandwidth, and 1.5 times rated deviation.

The gate: wanted modulation keeps its 1st-percentile Q at least 6 dB above N = 30, and noise reaches N = 3 in at most
1e-4 of the 20 ms evaluations.

A single band above voice fails the gate. The channel filter truncates a strong tone's FM sidebands, so its 2nd and 3rd
harmonics land in the band as lines, and they cap Q at 11-26 dB:

- `single`, worst 11.2 dB.
- A single band at the top of B, [hi - 1200 Hz, hi], `high1200`: 14.6 dB.

Cutting the band ([3.8 kHz, the taps' -1 dB point less 800 Hz], under 0.45 fs) into sub-bands and taking the
best-quieted one finds a sub-band clear of the lines. But the best of many noisy readings sits above 0 dB on noise: the
`sW-max` candidates let noise reach N = 3 in 1-30% of evaluations. So every guarded candidate takes
Q = max(Q_sum, Q_max - G dB), Q_sum from the sub-bands' summed powers (the whole band, as tight on noise as one
band-pass). How the band is cut decides the wanted side:

| Candidate | Plans passing (of 289 with a band) | Worst wanted p1 | Why |
| --- | --- | --- | --- |
| 500 Hz sub-bands, at most 9 (`s500-guard4`) | 40 | 26.1 dB | too few on narrow channels: at 11.2 kHz two sub-bands, and a harmonic on their boundary leaves neither clear (27.3 dB there) |
| 300 Hz, at most 15 (`s300-guard4`) | 250 | 33.3 dB | a tone whose harmonics fall near the boundaries leaves no sub-band clear: 39 plans fail, at 11.7-13 kHz and 23 kHz |
| 250 Hz, at most 18 (`s250-guard5`) | 288 | 35.9 dB | a 585 Hz tone on an 11.8 kHz channel; with a 4 dB guard noise reaches N = 3 in 1.3e-4 of evaluations |
| 300 Hz and a set staggered half a sub-band between them (`s300x-guard4`) | 289 | 37.0 dB | the design |

The staggered set puts a line that sits on a boundary of one set inside a band-pass of the other. Q_max takes the best
of all 2K - 1 band-passes; Q_sum stays on the K sub-bands. Its 4 dB guard leaves the most wanted margin: 5 dB also
passes every plan (36.1 dB at worst) and 6 dB fails two, and both only lower noise's loudest window, at the same
false-open rate. With `s300x-guard4`:

- All 289 plans with a band pass. Wanted modulation keeps 37.0 dB at worst (a 590 Hz tone at its Carson edge on
  11.8 kHz at 39062 Hz), and speech keeps 38.6 dB.
- Noise reaches N = 3 in at most two 20 ms evaluations in 29,970 (6.7e-5) and never N = 4. Its loudest window over
  600 s is 3.85 dB.
- The 76 plans with no band run the auto squelch:
  - every 8 and 10 kHz NFM width;
  - every chain at a DSP rate under 12 kHz;
  - the legacy WIDE filters (`DSD_NEO_CHANNEL_LPF=1`) at 11.7 and 12 kHz;
  - no channel filter behind a half-band cascade at a channel rate (before any post-decimation) of 16 kHz or less (the
    width unset on rtl-12k, rtl-16k, an Airspy Mini at 11718 Hz and an SDDC at 15625 Hz, or `DSD_NEO_CHANNEL_LPF=0`):
    the cascade's roll-off is then the channel's only edge and truncates a wide signal into the band (27-34 dB before
    the rule; the unfiltered plans above, from 19.5 kHz, pass, and a replay with no cascade keeps its band);
  - the custom widths 11.0 and 11.1 kHz;
  - 11.2 kHz on the chains whose taps reach their -1 dB point at 5790 Hz, 10 Hz short of the 5.8 kHz that 1200 Hz of
    band needs.

| Figure (289 plans) | Result |
| --- | --- |
| Calibration, 2 s through the cascade, channel taps and discriminator | within 0.65 dB of the 600 s reference in every band-pass (1.97 dB skipping the cascade) |
| Noise holding an open gate (Q at or over the close threshold) | 2.3e-2 of evaluations at N = 3 (close under 1.5 dB), 6.7e-5 at N = 6, none at N = 10 |
| A receiver's slope (one pole at the channel edge) | noise's median Q -4.82..+1.08 dB |
| Median Q at 0, 10, 20 and 30 dB CNR (1 kHz tone) | 0.9-3.8, 8.2-24.8, 19.1-35.2 and 28.0-45.0 dB: wider channels read more quieting at the same in-channel CNR |
| The real excerpts as recorded (receiver noise and neighbours included) | the two squelch captures keep 21 dB at the 1st percentile through every plan of 12.5 kHz or wider. `nfm_ctcss_real` reads 20.0-23.9 dB (median) through 12.5-23 kHz plans, 12.5-21.0 dB through 24 kHz ones and 1.4-21.0 dB through 25 kHz and wider: its neighbour 12.5 kHz away falls inside those channels, as it falls in their audio |
| Stress cases (outside the gate) | a carrier 1 kHz past its Carson edge, or at 1.5 times rated deviation, can close the gate (1st percentile down to 3.2 dB): its own sidebands fall in the band as noise does |

`python3 tools/noise_squelch_model.py` reproduces the report (`build/noise_squelch_model/noise_squelch_report.md`, and
`noise_squelch_results.json` beside it) in about an hour on 6 workers; `--quick` (30 s of noise per plan, shorter
tones) is a smoke run. The C core is held to the model's design by two suites:

- `DSP_NFM_NOISE_SQUELCH`:
  - The band rule, the unfiltered-cascade rule included.
  - The band-passes' response against the closed-form Butterworth band-pass.
  - The calibration against 60 s of noise, and against noise through the six real stages of an rtl-16k chain (0.25 dB
    per band-pass; a plan of the last stage alone is 1.0 dB off).
  - Noise never opening at N = 3 on six plans, quieting independent of the input level, the hysteresis, and block-cut
    bit identity.
- `DSP_NFM_NOISE_SQUELCH_SWEEP` (the same binary with `--sweep`, 600 s timeout): full-deviation tones on the model's
  grid, centred and at their Carson edges, never closing the gate at N = 30. It runs 11.2 kHz at 48 kHz, the gate's
  weakest plan (11.8 kHz at 39062 Hz), 12.4 kHz at 39062 Hz and 13 kHz at 46875 Hz behind their chains' cascades,
  and 25 kHz. Its lowest Q is 37.1 dB, and it fails without the staggered set.

#### Noise squelch replay cases

The `DECODE_IQ_ANALOG_SQL_NOISE_*` cases replay the same burst under `--squelch noise`, held to bounds of their own:
first audible block at 330-380 ms, 200-270 ms audible. The burst measures 340 ms and 240 ms at both levels: the gate
opens on the first full 40 ms window of carrier and closes within a window of its end. Auto's 320 and 280 ms miss
those bounds, so a noise setting run as auto fails them.

| Case | What it pins |
| --- | --- |
| `_NFM_BURST`, `_NFM_BURST_HOT` | The gate's edges, and the same measurements 10 dB hotter: quieting does not follow the level. |
| `_NFM_MARGIN`, `_NFM_MARGIN_HOT` | The burst quiets the band by about 22 dB (it opens at `noise+20`, not at `+25`); under `noise+30` nothing is audible at either level. |
| `_NOISE_FLOOR` | Ten seconds of `noise_floor` never open it at the lowest N (`noise+3`). |
| `_NFM_REAL_CARRIER` | `nfm_ctcss_real` plays whole after the first window (4320 of the 4360 ms audible with the squelch off). |
| `_NARROW_AS_AUTO` | An 8 kHz channel has no band above voice: the auto squelch runs the setting, and the burst measures as under `--squelch auto`. |
| `_AM_AS_AUTO`, `_AM_AS_AUTO_EQUALS` | `-fM --squelch noise` (and `--squelch=noise+10`) runs the auto squelch with the same N and says so at startup: the AM burst measures as under `--squelch auto` (issue #899 D4; it stopped the start). |
| `DECODE_IQ_SCAN_SQL_NOISE_ROW` | A `-Y` nfm row's own `--squelch noise` gates the burst as `-fA` does. |
| `DECODE_IQ_ANALOG_SQL_NOISE_NFM_DETERMINISM` | Fast, jittered and realtime replays hand the sink the same gated audio (GNU `--wrap` builds). |

#### PCM noise squelch design gate

On audio input (issue #628) the FM discriminator ran outside DSD-neo, so the noise squelch has no channel taps to
calibrate against and must learn what noise alone puts above the voice band from the input. The questions before any C
was written: can a learned reference gate as the radio squelch does on every source chain such audio comes through, and
can the squelch tell a source that low-passed its audio (nothing above voice) from one that did not?
`tools/pcm_noise_squelch_model.py` (numpy/scipy, offline; CI does not run it) answers them on top of
`tools/noise_squelch_model.py`'s discriminator and `tools/squelch_model.py`'s noise and filters. Its file comment states
the learner in full. Two facts make a learned reference work:

- The discriminator sees phase only, so the noise above voice does not depend on the RF noise level: it belongs to the
  source chain (gain, filters, channel width), the same on every channel. Going from a 12.5 to a 25 kHz channel raises it
  4 dB.
- A carrier can only quiet that band, so noise is the loudest it reads on a fixed chain. A reference learned from a
  carrier is too low and only mutes. The one dangerous error is a reference above the true noise, and the stale rule
  (ruling 4) bounds how long one can hold the gate open. Kurtosis does not separate noise from a carrier (both read
  about 3), so no single window classifies.

Source chains (28): SDR-program taps (12.5, 16 and 25 kHz channel FIRs, de-emphasis none, 50, 75 and 750 us, at 48,
44.1, 24, 16, 12, 96 and 8-9.6 kHz), `rtl_fm` (boxcar decimation, with and without `-E deemp`, at 48, 24 and 12 kHz), a
hardware discriminator tap (a +/-7.5 kHz IF, AC coupling, a sound card), floors and above-band tones (5 and 6.1 kHz)
added after the source's filters, and sources that low-passed their audio (steep FIRs at 3.0, 3.4 and 4.0 kHz, one
amplified until it clips, and a gentle Butterworth whose verdict may go either way). Rates under 48 kHz that divide it
reach the monitor through the production staging interpolator (`src/dsp/pcm_input_staging.c`), modelled tap for tap.
Each source runs 600 s of noise, the radio gate's tone grid at the source's rated deviation (centred and at its Carson
edges), remodulated NFM speech, CNR sweeps, and scenarios: keyed transmissions, starting mid-carrier and on dead air, a
continuous carrier, volume steps of +/-6, 12 and 20 dB in noise and under a carrier, of 12 and 30 dB across a pause and
in a carrier's last 60 ms, and of 3 dB at N = 3, a 200 Hz-deviation tone fading through 30, 20 and 12 dB CNR, a carrier
relaying noise and then speech, an AGC and slow drift, clipping, impulses, a neighbour inside a wide source filter,
stream pauses, zero padding, and the passband moving between 12.5 and 25 kHz.

The gate: a reference within 0.3 s of noise; noise reaching N = 3 in at most 1e-4 of evaluations once learned; wanted
modulation keeping its 1st-percentile Q at least 6 dB over N = 30 where the source's floor leaves that much room;
quieting rising with CNR and level-independent within 0.2 dB unclipped; every false open on noise at most 1 s, and
none while learning; the low-passed sources reading no band and never reporting quieting.

The band: 3.8 kHz to the lower of 6.5 kHz and 0.45 times the input's native rate, in 200 Hz sub-bands with two
staggered sets between them, Q = max(Q_sum, Q_max - 6 dB). The radio squelch ends its band at the channel edge, but
noise alone shows no edge here: through every source chain the noise is flat to within about 1 dB a sub-band across the
band, so the top is fixed. 300 Hz sub-bands pass 14 of 26 sources (harmonics on the boundaries again), 250 Hz 23, and
200 Hz with a 5 dB guard 24 and with a 6 dB guard and two staggered sets 25. Over the learner grid on that band
(steady window count, transition step, gain tolerance, no-band ratio, no-band time; a quick run on ten representative
sources) all 162 combinations pass every source, so the chosen one, in the middle of the grid, has room on every side.

| Figure (full run, 28 sources, about 52 minutes on 7 workers) | Result |
| --- | --- |
| Sources with a band | 26; the 8 and 9.6 kHz inputs have no room (`no room above voice`) |
| Reference learned | 0.14-0.16 s into noise on every source with a band |
| Noise reaching N = 3 | at most 3.3e-5 of evaluations (the 750 us chain and the 5 kHz tone chain), never on the rest |
| Wanted modulation, 1st percentile | 33.5-78.9 dB on the sources with a band (33.5 dB: the hardware tap at 48 kHz, ruling 6); `rtl_fm` 61-79 dB |
| Worst false open on noise, every scenario | 0.44-0.68 s on the unfiltered sources, the 0.4 s that noise turned down holds before it lowers the reference (ruling 8; 0.68 s: `rtl_fm` at 24 kHz turned down 30 dB in a carrier's last 60 ms); 1.00 s on the gentle 3 kHz Butterworth source, whose verdict may go either way; the clipping 3.4 kHz source's 5.08 s is the stale bound (ruling 4) |
| Carrier relaying noise, then speech | the speech loses at most 3.2% (`relay-speech`, ruling 10) |
| Low-passed sources | the 3.0 kHz FIR, and the 3.4 kHz FIR with de-emphasis and at 16 kHz, read no band and report no quieting; of the three that may go either way, the 4.0 kHz FIR reads no band, and the gentle Butterworth and the clipping 3.4 kHz source keep a band (clipping puts harmonics there) and pass |

Rulings on the cases the gate left open:

1. The band's top is fixed at 6.5 kHz, as above.
2. The 10 kHz channel source is exempt from the check that a dead and a modulated carrier read alike: its channel edge
   sits inside the band, where a carrier quiets the noise past the edge to nothing.
3. No-band evidence is spectral, never a timeout: a steady stretch whose voice band is steady too and more than 30 dB a
   Hz over the band, for 1 s. A session that starts on a steady tone carrier can read no band and play it until the
   first noise.
4. A clipping source flattens the band as a carrier does. The stale rule (a gate held open 5 s on one steady stretch
   with 90% of its windows voice-steady is learned again) replaces any clip detection: it bounds a too-high reference to
   5 s, and so mutes a dead or steady-tone carrier after 5 s. It takes the stretch as a held step (ruling 10), so that
   carrier's later speech brings the reference back, and the noise after speech that refuted a rightly taken stretch
   (a source turned down out of clipping, its audio low-pass switched on) takes the stretch back. The hot 3.4 kHz
   source's 5.08 s worst false open is that bound.
5. An AGC and impulse dropouts are diagnostic, not gated: they cost quieting, not false opens.
6. The hardware tap at 48 kHz passes at 33.5 dB, 2.5 dB short of 36: its sound card's floor leaves no more room.
7. An input rate with no room is logged by the squelch at first use; the engine adds no note of its own.
8. A louder steady stretch replaces the reference only when it comes up within 4 dB of it: a live weather broadcast
   (below), whose synthesized speech steps its energy above voice up under the carrier, played half of each segment
   while any louder stretch replaced the reference. Noise at a lower gain (the source turned down in noise, during a
   transmission or across a pause) reads under the reference but keeps noise's spectrum against it: the voice band
   within 1.5 dB and each of its four parts (400-800, 800-1300, 1300-1900 and 1900-2600 Hz) within 2.5 dB moved as far
   as the band, the band's move being its sub-bands' median, and the sub-bands tilted by at most 2.5 dB end to end, the
   tilt a least-squares line across the sub-bands within 3 dB of the move (a spur added after the volume stands out of
   one or two). A stretch's runs more than 1.5 dB under the reference gather that evidence at their level; once 0.4 s of
   them hold it in three runs of four with the voice band steady, moved 1.5 dB or more on average, the reference steps
   by their mean move. A gain step straight out of noise needs the same evidence through its 0.2 s hold. Measured over
   nine chains, noise 6 to 30 dB down keeps that spectrum in 93-100% of its runs; a carrier's own noise leaves the
   400-800 Hz part 14-20 dB under the band's move, and a tone or speech fills some parts and not others, so of 363 dead,
   tone and speech carriers under the reference (3 to 30 dB CNR, at the rated deviation and at 100-800 Hz) none kept it
   in more than 6.3% of its runs. Rules tried on the way failed elsewhere: the voice-to-band ratio alone, and with the
   sub-bands' shape, let a lightly modulated carrier that weakens pull the reference down (350 Hz deviation at 48 kHz;
   200 Hz on `rtl_fm`'s 12 kHz band, 23 dB, muting the rest of the carrier); keeping out a pause in speech by asking the
   stretch to rise from the one before it left noise turned down across a pause, or in a carrier's last 60 ms, open
   until the stale rule (5.1 s, `pause-volume` and `unkey-volume`); a gain step judged on the whole voice band took a
   speech carrier on 48 kHz `rtl_fm` for one (76% muted); a limit on the sub-bands' spread, and a tilt fitted to all of
   them or to their pairwise slopes, kept noise 30 dB down from passing on the sources with a 5 or 6.1 kHz line added
   after their volume (2.94 s open); fixed 0.4 s trials, tried afresh after each failure, let a carrier that matched
   noise in 70% of its runs through within a second; and steps of 4 dB or more left noise turned down 3 dB open at N = 3
   until the stale rule (5.1 s).
9. A window of exact zeros ends the stretch, as a restart does: bursts separated by padding no longer add their open
   time up to a stale reading.
10. A carrier that relays noise (a repeater passing a weak user's hiss: 300-3000 Hz noise on the carrier) at just the
    level where it matches the source's own noise in every part of the spectrum is noise to every measure the squelch
    has, and can step the reference down, muting that noise. The step is held, not trusted: the user's speech on the
    same carrier, wherever it sits under the gate's threshold against the stepped reference (less than N dB under it, so
    a carrier that strengthens a little is caught too), shows a carrier there (eight of ten runs with the voice band
    louder than noise's by twice the tolerances, or more than 1.5 dB above the reference without noise's spectrum, two
    of them at least with the voice band moving against the band above it), and the reference from before the first held
    step comes back, through a pause and a passband switch (the cache keeps the held step) too. That threshold is read
    on band power, not the gate's state: under a source AGC a carrier fades toward the reference, and counting only
    while the gate is shut (its hysteresis included) refuted too late and muted up to 0.44 s more of its speech. The
    stretch steps down again only after 0.6 s of clean evidence, doubled at each refutation. Weak traffic on noise
    genuinely turned down (6 dB CNR at `noise+10` after a 20 dB step) shows the same: nothing tells a weak carrier over
    lower noise from a stronger one over relayed noise taken for noise, and refuting only at the stepped reference
    itself muted the whole of a carrier 2 dB stronger than the relay before it. So the refuted step is kept as well, and
    noise that comes back with its spectrum takes it back: 0.8 s of runs since the last modulation against it, whatever
    stretch they fall in, three in four with its spectrum and the voice band steady against the band above it; it comes
    back at their recent step, so a source whose volume also moved meanwhile, or keeps moving, is no exception (a 2 dB
    drop had left that noise open the stale rule's 5 s, and a volume pumping 2 dB at 1 or 2 Hz, starting a stretch at
    every swing, all 12 s; it closes in 1.0-1.2 s now), and a take-back ends the stretch's refutations. Weak traffic
    plays, and the noise after it steps the reference down again in about 0.5 s, as noise turned down always does. Where
    nothing steps down again the take-back closes the noise: after the stale rule took a switched-on audio low-pass, the
    noise after each transmission had stayed open until that rule took it again 5 s later, and now closes after 0.9 s. A
    carrier's own shorter pauses (a relay's noise between its speech, a dead carrier between its bursts) take nothing
    back. A 0.2 s take-back muted the first 160 ms burst on a dead carrier the stale rule took; a longer one only in the
    stretch whose carrier refuted the step was lost when the bursts faded 6 dB into stretches of their own, muting the
    rest; and forbidding a take-back in that stretch left the noise after carriers 2 dB over noise, which shares their
    stretch (under the 4 dB a new one needs), open 2.5 and 4.8 s after the third and fourth. With 0.8 s everywhere that
    noise is open 0.64-0.86 s, and every burst plays, faded or not, while the pauses are shorter than that; a pause of
    0.8 s or more takes the step back as noise would, and the speech after it loses the 0.2 s a refutation needs (all of
    a 160 ms burst). The relay's later pauses step down again only after 0.6 s of them. Its next speech may be lighter
    (500 Hz deviation after 1 kHz), and against the relay's own noise in the voice band such speech reads clearly louder
    in only some of its runs, too few to refute the step again: a whole transmission was muted (none of 3 s, 6.9 of 12
    s). So a reference a refutation brought back is proven, and a step held over it, stepped down again or taken back,
    is contested: eight of ten runs under the threshold whose voice band is louder than noise's by more than the shape
    tolerances alone (not twice them), and moves against the band above it, refute it, and that speech plays (2.8 of 3
    s, 11.8 of 12 s, and 2.8 s after a gap). Counting every run without noise's spectrum instead let noise whose own
    spectrum changed (an 800 Hz high-pass switched on) refute a contested step and play 4.8 s; counting a voice band
    only louder let 25 us de-emphasis switched on do the same (5.0 s); and counting a voice band that moves on its own
    let that de-emphasized noise under a volume pumping 2 dB at 10 Hz play 12.3 of 16 s. A filter changes the spectrum
    steadily, and a moving volume moves the voice band and the band above it alike: against the band above it, all three
    stay shut, as does a dead carrier. A filter that quiets the band by N dB on its own (75 us de-emphasis, a 3 kHz
    low-pass, switched on) opens for the stale rule's 5 s, contested or not (ruling 4). A weak carrier with no louder
    voice (dead, or speech at 0 dB CNR) refutes nothing, and neither does a steady tone carrier or a steady line in the
    voice band: a 1 kHz line at -50 dBFS added to noise after a genuine step read clearly louder in one voice part run
    after run, and played 4.8 s, until refutation asked for the voice band to move against the band above it in two runs
    of ten (asking it of every run instead cost the hardware tap's AGC scenario 11.6% of its speech). Modulation against
    a refuted step starts the take-back's evidence over in any run, one the learner otherwise passes over (a level still
    being confirmed) included: light, faded bursts that never continue a stretch had let the pauses between them add up
    to a take-back and muted the bursts after it. Known limits, which no measure of the audio removes: audio added after
    the discriminator reads as the modulation of a carrier relaying noise. A steady line a little louder (-48 dBFS)
    moves the voice band just enough, now and then, to refute a genuine step and plays the stale rule's 5 s; a tone
    keyed on and off in the voice band moves it as speech does and keeps the gate open on noise as long as it keeps
    switching. And light speech (250 Hz deviation) after the stale rule took a dead carrier moves the voice band too
    little at first to refute that, and loses its first 2.9 s. The gate bounds the speech after relayed noise to 15%
    dropout (`relay-speech`), and the harder cases in `DSP_PCM_NOISE_SQUELCH` lose 0.2-0.6 s of it. No spectral test
    told the two apart: the band under voice (100-350 Hz) reads -6.4 to +2.9 dB against noise's move for a relay without
    CTCSS, depending on the CNR, a CTCSS tone fills it, and hum after the volume lifts it; the window-to-window
    correlation of the voice and above-band powers reads about the same for both (-0.2 for noise, 0 for a relay).

Live check (an RTL-SDR running `rtl_fm -M fm` with no squelch, de-emphasis or low-pass, recorded at 48, 24 and
12 kHz): 8 s of an empty channel, 8 s of a NOAA weather radio broadcast and 8 s of the empty channel again, fed to
`dsd-neo -i - -fA --squelch noise+10`, play 7.98-8.00 s at every rate and nothing of the noise; 40 s of the broadcast
after 3 s of noise play whole; 30 s of the empty channel piped live never open at `noise+3`. Started on the broadcast
with no noise first, the gate opens only in snatches (6 of 40 s in the model), the documented cost of starting on a
carrier.

`python3 tools/pcm_noise_squelch_model.py` reproduces the report (`build/pcm_noise_squelch_model/
pcm_noise_squelch_report.md`, and `pcm_noise_squelch_results.json` beside it); `--quick` is a smoke run, `--only`
narrows the sources and `--grid` runs the learner grid on one band. `TOOLS_PCM_NOISE_SQUELCH_MODEL_REPORT` checks the
report on canned results, an all-no-room run included. The C core (`src/dsp/pcm_noise_squelch.c`) is held to the
model by two suites:

- `DSP_PCM_NOISE_SQUELCH`: the band rule, the band-passes' response, the threshold clamp, no room, noise learning and
  never opening at N = 3, a carrier opening and confirming the reference, quieting following CNR, level independence, a
  volume step in noise, under a steady carrier, during speech (a tone with a 3 Hz syllabic envelope), across a pause, in
  a carrier's last 60 ms, with a spur added after the volume at 3.9, 5, 6.1 and 6.4 kHz, and of 2-4 dB at N = 3; a
  carrier that weakens (30, 20 and 12 dB CNR, dead and modulated at 100-1200 Hz and the rated deviation, on a 48 kHz
  source and on `rtl_fm`'s 12 kHz band, two seeds each); a light tone keyed straight out of noise, which is no gain
  step; a carrier relaying noise on both sources, whose speech refutes the step it caused, after two held steps, across
  a passband switched away and back, across a gap, and on a carrier that strengthens; a dead carrier the stale rule
  took, whose speech brings the reference back; weak carriers that refute no genuine step; weak traffic that refutes one
  (after a 20 dB volume step, across volume changes both ways, and speech after a switched-on 3 kHz Butterworth low-pass
  the stale rule took, with the volume 2 dB lower meanwhile or not), whose noise after takes the step back; lighter
  speech after a relay stepped down again (3 and 12 s, and across a gap), and 160 ms bursts on a dead carrier the stale
  rule took, which refute a contested step, faded 6 dB or not; carriers 2 dB over noise turned down, whose noise after
  takes the step back within 1 s, and an 800 Hz high-pass or 25 us de-emphasis switched on after a contested step, under
  a pumping volume or not, and a steady 1 kHz line after a genuine or a contested step, which refute nothing; a volume
  pumping at 1 and 2 Hz after the low-pass case's refutation, whose noise is taken back within 1.5 s; light, faded
  bursts between a stale dead carrier's pauses, whose modulation guards the refuted step though no stretch reads it;
  modulation that steps up under a carrier (a 4.5 kHz line after each pause), bursts separated by exact zeros, starting
  on a carrier, a low-passed source reading no band, exact zeros, the per-passband cache (its eight entries, the oldest
  evicted, as in the model) and the stale rule, and block-cut bit identity. The pause, unkey, edge-spur, small-step,
  relayed-noise, held-step, weak-carrier, take-back, contested-step, voice-band-line and gain-step cases, and the
  weakening carrier at 100 Hz deviation, each fail on the learner as it stood before the rule they pin.
- `DSP_PCM_NOISE_SQUELCH_SWEEP` (`--sweep`): full-deviation tones on 12.5 and 25 kHz sources, centred and at their
  Carson edges, never closing the gate at N = 30 (lowest Q 42.8 dB).

`DSP_SYMBOL_REPLAY` holds the decoder integration: every monitor sample gated by its own flag on WAV and UDP input; the
squelch held closed, learning nothing, while the tap skips a UDP backlog; the rigctl peer's passband, its first known
value and a live change of it, as a boundary that re-keys the reference, while a busy read changes nothing and one the
client no longer knows (a lost reply) learns afresh without storing what it learns; and a
no-band decision inside a monitor block, at three offsets, leaving the samples before it shut and ramping in the rest.
`APP_CONTROL_SCAN_ROW_EDIT` refuses a scan row's own auto squelch on audio input.

#### PCM noise squelch replay cases

The `DECODE_PCM_*` cases run the noise squelch on audio input end to end, in every build (they need no radio support).
`dsd-neo_test_analog_replay --analog-pcm-tap RATE` turns the case's committed capture into the audio a scanner's
discriminator tap, or an SDR program with its audio filtering off, would send: a 16 kHz channel filter and a polar
discriminator, resampled to RATE (decimated for a divisor of the capture's 48 kHz, interpolated with the host's own
windowed sinc for any other rate), written as a 16-bit mono WAV into the host's private temporary directory and run as
`-i` in place of `--iq-replay` (`--analog-pcm-gain-db` scales it, `--analog-pcm-lowpass-hz` low-passes it first, as an
SDR program's audio filter would). Stream time is the WAV's read position, so the bounds read as on a replay. No
fixture is committed for them.

| Case | What it pins |
| --- | --- |
| `_TAP_BURST`, `_TAP_BURST_HOT` | `nfm_burst_synth` gates as on a radio input: first audible block at 330-380 ms (340 measured), 200-290 ms audible (260), at the tap's level and 10 dB louder. |
| `_TAP_BURST_16K`, `_TAP_BURST_12K` | The same through the staged rates; 12 kHz keeps 3.8-5.4 kHz of band. `_TAP_BURST` and `_16K` also hold the delivered audio within 0.5% of the input it spans. |
| `_TAP_BURST_44K`, `DECODE_PCM_ANALOG_TAP_44K` | A rate that does not divide 48 kHz (issue #633): the monitor runs at 44.1 kHz and its audio reaches the 48 kHz sink converted, within 0.5% of the input it spans (8.1% short before the fix). The squelch measures the same (261 ms audible); its first audible block starts at 326.5 ms, since a 44.1 kHz block lasts 21.8 ms, so its floor is 315 ms. `DECODE_PCM_ANALOG_NEG_DELIVERY_EXACT` (radio builds) shows the bound fires. |
| `_TAP_MARGIN` | The burst quiets the band by about 22 dB: under `noise+30` nothing plays. |
| `_TAP_FLOOR` | Ten seconds of `noise_floor` never open it at `noise+3`. |
| `_TAP_LOWPASSED` | The same noise low-passed at 3 kHz has no band: the notice comes, the gate stays closed for about a second (1080 ms to the first audible block), then plays as with the squelch off. |
| `_TAP_NO_ROOM` | An 8 kHz input has no room above voice: the notice comes and it plays from the start. |
| `_TAP_STARTS_ON_CARRIER` | `nfm_ctcss_real` is carrier throughout: the reference learned from it is too low and nothing plays (the documented cost of starting on a carrier). |
| `DECODE_PCM_ANALOG_SQL_AUTO_OFF` | `--squelch auto` on audio input warns at startup and plays. |
| `DECODE_PCM_SCAN_SQL_NOISE_ROW`, `_AM_ROW_OFF` | A `-Y` nfm row's own `--squelch noise` gates as `-fA` does; an am row that inherits a noise default plays (off on AM audio). |

With the PCM noise squelch disabled, every case but the two where it is meant to be off fails.

#### NFM recordings through pauses (issue #756)

These cases run a per-call NFM recording (`-P -7 <dir> --wav-journal <file>`) through the real engine and check what
the run leaves on disk, through `tests/analog_recording_check.cmake` and the analog replay host. No fixture is
committed. The host makes the capture at run time (`--analog-synth-pauses 756`) the way `tools/build_iq_fixtures.py`
makes `nfm_burst_synth`: complex noise at 3 LSB a component, 0.5 s of it first, then five 0.5 s bursts with pauses of
0.3, 0.6, 1.5 and 3.0 s between them and 0.8 s of noise after the last. Each burst is the carrier 16 dB over the noise,
keyed with 2 ms ramps and carrying 700 and 1300 Hz at up to 3 kHz deviation, swelling at 3 Hz. 9.2 s in all.

For each run the checker requires the expected number of recordings in the folder and no `TEMP_` file. The journal must
have one `publish` line per recording: NFM, pending its row, not failed, naming a file in the folder. Each one needs a
`link` line, and there may be no `unlink` or `error` line. The host must print one `ANALOG CALL ROW` per recording.
Each `publish` line's `duration_ms`, in publication order, must be within one 20 ms block of the case's expected length
(`DURATIONS_MS`), so the recordings keep time.

These cases run at the default pre-roll of 200 ms (issue #668). It adds to each new recording once, up to the audio
heard since the last call ended, and never to a burst that a held call resumes with: after the 0.3 s pause, or after a
hold that ran out 100 ms before the next burst, only 100 ms are there to add. The `_NO_PREROLL` cases run the same
captures with `--analog-record-preroll-ms 0` and keep the lengths measured before the pre-roll. Their recordings are the
same, byte for byte, as main's before issue #668 (checked against the same host built on main, last after the final
fix wave). At pre-roll 0 the scenes of the next section match main byte for byte too (`synth-pauses` at max gaps 200,
1000 and 3500 on the tap and 1000 on I/Q; `onsets` on I/Q under `noise+6` and `auto`, and as the 48 kHz and 44.1 kHz
tap; `onsets-ctcss` on I/Q and both taps; `onsets-late`, `level-onsets`, `level-blip` and `udp-tap-pause`), except
where a bug fix changes them by design: `ctcss-short` on I/Q and both taps (B1: the hangover-only recordings are gone;
the one left is main's last, byte for byte), `level-ctcss-short` at 8192 Hz (B1 drops its two short recordings; B6
starts the 0.6 s burst's recording at the verdict, with the audio before it neither recorded nor fed to the AGC, then
ramps it in over 5 ms, so the recording is 23,321 frames where main's was 28,125) and `udp-pause` (B7: the block the
pause cut begins nothing, so the recording starts one block later, from a fresh conversion).

| Case | What it pins |
| --- | --- |
| `DECODE_PCM_ANALOG_RECORD_GAP_200`, `_500`, `_1000`, `_2000`, `_3500` | The discriminator tap as audio input under `--squelch noise+6`, every build: `--analog-record-max-gap-ms` 200 (off) gives 5 recordings, 500 gives 4, 1000 gives 3, 2000 gives 2 and 3500 gives 1. Expected lengths in the journal are the values measured on a dev-debug build, each held to within 20 ms, so a build whose squelch decides one block earlier or later still passes: a burst alone is 900 or 880 ms (the 200 ms pre-roll, the 0.5 s burst and the 200 ms hangover), 800 after a pause that left 100 ms to add; joined, 1700 ms (500), 2800 (1000), 4780 (2000) and 8300 (3500). |
| the same five with `_NO_PREROLL` | No pre-roll: a burst alone is 700 or 680 ms; joined, 1500 ms (500), 2600 (1000), 4580 (2000) and 8100 (3500). |
| the `_1000`, `_2000` and `_3500` cases | The input ends 740 ms after the last audible audio (`total_ms - last_audible_ms`, held under the max gap by `HELD_AT_END_MS`), so the last call is still held then: the engine's normal teardown publishes it, and its row commits and links it. With `dsd_engine_analog_call_end()` skipping a held call, these three cases and `_PACED` fail and the other two pass. |
| `DECODE_IQ_ANALOG_RECORD_GAP_PACED` | The same capture replayed as I/Q at max gap 1000 (radio builds), once `--iq-replay-rate fast` and once `realtime`. The paced leg must take at least 8 s. Both give 3 recordings with identical payloads, in publication order. Their journal `start`, `duration_ms`, `epoch` and linked `row` values and their rows' start and end match: the hold decides on samples, never a clock. The lengths are held to 2780, 880 and 880 ms, as measured, within 20 ms. |
| `DECODE_IQ_ANALOG_STREAM_GAP_NEW_TONE`, `_NO_TONE`, `_SHORT_BURSTS` | A gap in the radio stream (issue #667 A3; radio builds), fast and paced: 1 s of `nfm_ctcss_synth_1000`, a recorded 2 s USB recovery (`--analog-gap-join`), then 2 s of `nfm_ctcss_synth_670` or `nfm_notone_synth`. The call before the gap is a row and a recording of its own (980 ms) on CTCSS 100.0 Hz, and the one after it a call with its own tone, 67.0 Hz or none (1960 ms; `ROWS_EXPECTED` matches the rows' `tone=`). Two 350 ms receptions of `nfm_ctcss_synth_1000`, one each side of the gap, leave no row and no recording. |
| `DECODE_IQ_ANALOG_RECORD_GAP_NO_PREROLL` | The I/Q capture once, without the pre-roll: 2580, 680 and 680 ms. |

The largest silence one resume writes (a 10 s hold that is all tone check, 480000 samples) is timed by `CORE_RECEIVE`,
which prints `a 10 s pause written as silence in N ms`. That is about 0.5 ms in `dev-debug` with the temporary
directory on tmpfs, and about 1.6 ms on btrfs: well under one 20 ms block.

#### Analog calls on a radio input need a squelch (issue #667 D2)

On a radio input an analog reception becomes a call (a row, a `-J` line, a per-call recording) only under a squelch
above the -110 dB startup default, a dynamic squelch, or a tone allow list on NFM. So every end-to-end case that
replays I/Q under `-fA` or `-fM` and expects analog rows or recordings sets a squelch, and cases whose payloads are
compared set the same one: `tests/receive_iq_check.py` adds `ANALOG_SQUELCH` (`--squelch -60`, a level its fixtures'
signals clear, so the payloads match those of the open squelch they ran at before) to every `-fA` replay, and the
`DECODE_*_ANALOG_RECORD_GAP_*` cases run `--squelch noise+6`. Its `nfm-default-squelch` and `am-default-squelch` cases
pin the pause itself: at the default, no row, no recording, and the notice once, with `--tone-allow` among the remedies
on NFM only. Audio input (`DECODE_PCM_*`, PCM taps) is never paused and needs nothing.

#### Analog rows in the event history (issue #667)

The three `_ROW` cases replay a committed fixture through `iq_decode_check.cmake` with `-J` and check the analog rows
it publishes. `EVENT_EXPECTED` must match the event history, and `EVENT_COUNT_REGEX` must match it exactly
`EVENT_COUNT` times (the script refuses either count option without the other, and both without `EVENT_EXPECTED`).
Here the count regex is ` ANALOG`, so a case expecting a row pins that it is the only one. A `.` stands for each `;`
of a row, which an `add_test` argument would split at. The kerchunk case runs the analog replay host through
`analog_recording_check.cmake`, and the alert case runs `tests/analog_alert_output_check.py`.

| Case | What it pins |
| --- | --- |
| `DECODE_IQ_ANALOG_CTCSS_1000_ROW` | `nfm_ctcss_synth_1000` under `-fA --squelch -60`: one row, `ANALOG NFM; FREQ: 851.375000 MHz; CTCSS 100.0 Hz;` |
| `DECODE_IQ_ANALOG_DCS_023N_ROW` | `nfm_dcs_synth_023n`, the same: one row, `... DCS D023N / D047I;` (both spellings, normal first) |
| `DECODE_IQ_ANALOG_AM_ROW` | `am_tone_synth` under `-fM --squelch -60`: one row, `ANALOG AM; FREQ: 851.375000 MHz;`, no tone token |
| `DECODE_IQ_ANALOG_KERCHUNK_NO_ROW` | `nfm_burst_synth` under `-fA --squelch -28` with `-P`, through the analog replay host and `analog_recording_check.cmake`: in the same run the host holds the monitor to the bounds of `DECODE_IQ_ANALOG_SQL_LEVEL_NFM_BURST` (250-270 ms audible, first audible at 270-290 ms), so the burst did open the squelch, and the run leaves no recording, no journal line and no analog history row. 260 ms of signal and the 200 ms hangover are 460 ms, under the 500 ms minimum. With the squelch at -5 dB, which the burst never opens, the case fails on its audible bounds. |
| `DECODE_IQ_ANALOG_NO_CALL_ALERT` | `tests/analog_alert_output_check.py` (POSIX, Python): `nfm_ctcss_synth_1000` with one analog row in `-J`, replayed to `-o -` with and without `-a`, writes the same stdout bytes, and to `-o udp:127.0.0.1:<base>` sends every byte to `<base>+2` and none to `<base>`, with and without `-a` (A1). The script drains both ports on a thread while the replay runs, so the receive buffer never drops a datagram. |

Before issue #667 each case failed: the row cases on the old row text (`ANALOG NFM; FREQ: 851.375000 MHz;`
with no tone; no AM row at all), the kerchunk on its row, and the alert case with 3840 bytes more on stdout and 3840
bytes on the digital port. The row counts of the real capture (`nfm_ctcss_real`: two rows, both `CTCSS 151.4 Hz;`) and
of the AM excerpt (`am_airband_real`: one row) are in `DECODE_IQ_RECEIVE_POLICY`.

No fixture is added: the kerchunk is `nfm_burst_synth`, whose carrier is keyed for 250 ms, so the analog fixture budget
above stays at 4,992,000 bytes.

#### Where an NFM recording starts (issue #668)

These cases check where a per-call NFM recording starts against the transmission it holds, through the same checker
and the real engine, with no fixture committed. The host makes a scene at run time (`--analog-scene`): bursts of
Gaussian noise band-limited to 300-2500 Hz (four second-order sections), made from a fixed seed, so no stretch of it
repeats. A burst's start is where its carrier comes on. The scenes:

| Scene | What it is |
| --- | --- |
| `onsets`, `onsets-ctcss` | Four 1 s bursts 2 s apart, each starting at another point of a 20 ms block, as I/Q the way `--analog-synth-pauses` makes it (the carrier 16 dB over 3 LSB of noise, 3 kHz deviation), or its discriminator tap with `--analog-pcm-tap`. `-ctcss` adds a 100.0 Hz tone at 600 Hz deviation and takes the voice to 2.5 kHz. |
| `ctcss-short` | The same with the tone: bursts of 0.26, 0.28 and 0.30 s, then one of 0.6 s. |
| `onsets-late` | Five 0.6 s bursts 3.2 s apart, from 4.6355 s, each 0.5 ms later against the 3.2 s step than the one before. 3.2 s is 160 of the noise squelch's 20 ms windows at 44.1 kHz and a whole number of 960-sample blocks, so as the 44.1 kHz tap the squelch opens a few samples before a block ends for every burst. |
| `level-onsets` | Three 1 s bursts as a radio that squelches itself sends them: the voice at -20 dBFS RMS, -60 dBFS of noise between bursts, at `--analog-pcm-tap`'s rate. |
| `level-ctcss-short` | The same with the tone left in (-26 dBFS): bursts of 0.10 to 0.22 s in steps of 0.02 s, then one of 0.6 s. |
| `level-blip` | One 40 ms burst from 45 ms into the tenth 960-sample block at 8192 Hz. |
| `udp-tap-pause` | The `onsets` kind's discriminator tap at 48 kHz sent live the same way: noise, a 1 s burst that runs to the sender's 1 s stop, then noise alone. |
| `udp-pause` | Sent live to `-i udp` at 8192 Hz in 20 ms datagrams, paced in real time: nine 960-sample blocks of the floor, 200 samples of an old source's burst (part of the tenth block), then the sender stops for a second and a new source's 1 s burst follows. The old burst is no burst of its own to the checker: a recording that holds it starts before the new one. |

The two udp scenes run the analog tap's clock, on which it tells a paused input and sets the stale deadline that
`dsd_engine_analog_call_due()` and the scanners read, on the scene's own time (`dsd_analog_rx_test_set_clock()`; the
host builds `analog_rx.c` in with `DSD_NEO_TEST_HOOKS`): the samples the decoder has read, and in a silence the sender
makes (its stop, the end) the real time since the decoder found the input empty there, up to the silence's length. A
decoder held up mid-burst (a loaded host, a sanitizer build) therefore never reads as a stream pause, while the
sender's 1 s stop still does. Before that, a stall of 0.7 s in the burst left `DECODE_UDP_ANALOG_RECORD_NOISE_PAUSE`
with no recording.

After the run the host reads the journal and finds each published recording in the scene: 50 ms pieces of it (its
loudest, then from its middle outwards) are compared with the scene's voice around every burst, by normalised
correlation on every sixth sample and then sample by sample around the best, until one matches with a score of 0.7.
A recording that matches nothing (score under 0.5) fails. The host prints `start_ms`, where the recording's first sample
was against its burst's start, and `audio_ms`, where its first sample that is not 0 was, and holds them to the case's
`--analog-record-*` bounds. The CTCSS tone is not in the voice it compares with, and the voice filters take it out of
the recording.

| Case | What it pins (measured on a dev-debug build, ms against the burst's start) |
| --- | --- |
| `DECODE_PCM_ANALOG_RECORD_START`, `DECODE_IQ_ANALOG_RECORD_START` | `onsets` under `--squelch noise+6`, as the 48 kHz tap (every build) and as I/Q (radio builds), at the default pre-roll: 4 recordings, each starting before its burst (-148 to -163 on the tap, -157 to -173 on I/Q; the bound is -120), with audio from its first sample. |
| `_START_NULL` | The same with `--analog-keep-output` and `-o null`: the output stays muted, nothing plays, and the recordings start the same. |
| `_START_NO_PREROLL` | `--analog-record-preroll-ms 0`: they start where the squelch decides, as before the pre-roll (37 to 52 on the tap, 27 to 43 on I/Q; bounds 20 to 70 and 15 to 70). |
| `DECODE_IQ_ANALOG_RECORD_START_AUTO`, `_AUTO_NO_PREROLL` | `--squelch auto` on I/Q: -183 to -197 with the pre-roll (bound -150), 3 to 17 without (bounds 0 to 40). |
| `DECODE_PCM_ANALOG_RECORD_START_8K`, `_8K_NO_PREROLL` | `level-onsets` at 8192 Hz, where a block lasts 117 ms and the noise squelch has no room, under `--squelch -40`: the level squelch takes the whole block a burst starts in (-32 to -112 without the pre-roll; bounds -120 to 0), and the pre-roll adds 200 ms before it (-232 to -312; bound -220). |
| `DECODE_PCM_ANALOG_RECORD_START_TONE`, `DECODE_IQ_ANALOG_RECORD_START_TONE` | `onsets-ctcss` under `--tone-allow 100.0`: each recording starts at the tone's verdict, 312 to 332 ms into its burst, and holds nothing from before it; the pre-roll adds none of the audio still being checked (bounds 306 on the tap and 301 on I/Q for both values, about 10 ms under the earliest start, so a recording that starts one 20 ms read early fails). |
| `DECODE_IQ_ANALOG_RECORD_TONE_SHORT` | B1: `ctcss-short` under `noise+6` and `--tone-allow 100.0`. The 0.26 to 0.30 s carriers are passed only in the hangover, after they end, and leave no recording and no history row (main left a 180 ms silent recording and its row); the 0.6 s burst records from its verdict (323; bound 312). |
| `DECODE_PCM_ANALOG_RECORD_TONE_SHORT`, `_TONE_SHORT_44K` | B1 on audio input: `ctcss-short` as the 48 kHz and the 44.1 kHz tap under `noise+6` and `--tone-allow 100.0`. The noise squelch keeps its own 20 ms grid (one sample into each block at 48 kHz, as it starts with the stream's second sample; anywhere at 44.1 kHz), so the tone can be passed on a read that starts with the last of a carrier the squelch then closed on. A read finds the carrier only when the gate is open at its end or opens inside it, so that read, which only carries the open gate to its close, begins nothing: no recording and no row (before, a 200 or 217 ms recording, silent but for that sliver, and its row). The 0.6 s burst records from its verdict (323 and 317; bounds 312 and 306). |
| `DECODE_PCM_ANALOG_RECORD_TONE_SHORT_8K` | B1 and B6 at 8192 Hz: `level-ctcss-short` under `--squelch -40` and `--tone-allow 100.0`. The short carriers leave nothing (main left two 117 ms silent recordings and rows), and the 0.6 s burst's recording starts at the verdict, 285 ms in, part-way through its block (bound 275; main recorded the whole block from 185 ms, audio still being checked included). |
| `_TONE_SHORT_8K_NO_PREROLL` | The same with `--analog-record-preroll-ms 0`: one recording, which still starts at the verdict, 285 ms in (bounds 275 to 295), with its first block's silenced head trimmed rather than written as silence (B6 at pre-roll 0; before the final fix wave it started at 185, its first 100 ms silent). |
| `DECODE_PCM_ANALOG_RECORD_LEVEL_44K` | `onsets-late` as the 44.1 kHz tap under `noise+6`: the sink gate's 5 ms ramp-in, which starts in the last samples of the block the recording opens with (written as heard), runs on into the next block, and the recording takes that block as heard until the ramp is done. Each recording's level stays at 0.62 or more of its median over the burst's first 300 ms (bound 0.5); writing the next block as the gate left it, faded, drops it to 0.32 to 0.44 (the final review's I1). |
| `DECODE_PCM_ANALOG_RECORD_LEVEL_BLIP_8K` | `level-blip` under `--squelch -23`: the block's level stays under the squelch, so the monitor plays nothing (`--analog-max-audible-ms 0`), but one tap read of the burst opens it, which qualifies the block (`DSP_SYMBOL_REPLAY`'s `test_qualified_carrier_*` pin that). A 40 ms burst is a kerchunk, shorter than a call must run (issue #667, 500 ms), so it leaves no recording. |
| `DECODE_UDP_ANALOG_RECORD_PAUSE_8K` | B7: `udp-pause` under `--squelch -40` with `-o null` kept. The block the pause cuts begins no call, so the one recording starts with the block after it, 92 ms into the new burst, and holds nothing of the old source or of the pre-roll from before the pause (bound 0; main started the recording with the old source, at -26). |
| `DECODE_UDP_ANALOG_RECORD_NOISE_PAUSE` | `udp-tap-pause` under `--squelch noise+6` with `-o null` kept: the squelch is open when the stream stops; the one recording is the burst's (starting before it, bound -120), and nothing after the stop opens another. The read the pause drops holds the squelch's open flags from before the stop; the squelch then starts over closed, and the tap keeps the gate the squelch really had at the dropped read's end. |
| `DECODE_PCM_ANALOG_RECORD_RDIO_DIRWATCH` | `--rdio-mode dirwatch` on the 48 kHz tap of `--analog-synth-pauses 756`: every recording has a sidecar with talkgroup `4242` (`--rdio-analog-talkgroup`, as an audio input has no frequency), tag `ANALOG` (the mode is not known on audio input, issue #667), `freq` 0, system 7 (`--rdio-system-id`), `short_name` `ANALOG` and an empty `srcList` (the checker's `SIDECAR`). |
| `DECODE_IQ_ANALOG_RECORD_RDIO_DIRWATCH` | The same on I/Q at 851.375 MHz: talkgroup `851375` (the frequency in kHz), tag `NFM 851.3750 MHz`, `freq` 851375000 and system 9 (`--rdio-analog-system-id` over `--rdio-system-id 7`). |

The pre-roll's cost is measured by `dsd-neo_bench_analog_record` ([docs/dsp-benchmarking.md](dsp-benchmarking.md)).

#### Tone and code labels

The real excerpts come unlabelled, and a C detector must not be graded against its own output. `tools/analog_oracle.py`
labels them independently (numpy only; not run by CI): one zero-padded FFT of the whole excerpt's sub-audible band for
CTCSS, and a brute-force slicer at every bit phase and both polarities with its own Golay (23,12) check for DCS.
`python3 tools/analog_oracle.py --self-test` checks its DCS word layout against a published codeword and aliases and
labels synthetic CTCSS, DCS and no-tone signals. On the committed fixtures:

| Fixture | Oracle label | Evidence |
| --- | --- | --- |
| `nfm_ctcss_real` | CTCSS 151.4 Hz | line at 151.34 Hz, 20.8 dB over the next line in 60-260 Hz, about 360 Hz deviation; no DCS word |
| `nfm_ctcss_real`, neighbour (`--offset-hz -12500`) | CTCSS 173.8 Hz | line at 173.96 Hz, 21.7 dB over the next |
| `nfm_squelch_real_a` | none | no CTCSS line and no repeating DCS word; the sub-audible band carries NRZ data at 150.0 bit/s that repeats every 21 bits |
| `nfm_squelch_real_b` | none | the same 150.0 bit/s, 21-bit pattern |

So the two "unknown squelch" captures do not carry DCS, which is 134.4 bit/s in 23-bit words: they are no-false-lock
material for CTCSS and DCS detectors, not accept cases. Issue #518's validation plan counted this recording as its
NFM+DCS source, and early plans named the excerpts `nfm_dcs_real_a/_b`; they are named after their source instead,
because they hold no DCS, and the corpus has no real DCS recording yet (`build_iq_fixtures.py --only` answers the old
names with the new ones and refuses any name it does not build). A real DCS accept case needs another source.

Every DCS waveform has two spellings, because inverting a DCS word gives another valid word: the oracle prints both
(`D023N = D047I`, and `D023I = D047N` for the inverted waveform). The DCS detector (#523) publishes the normal-polarity
spelling (`dsd_dcs_canonical()`) and shows and logs both, normal first (`DCS D023N / D047I`; the alias table is
in the [CLI guide](cli.md#received-code-dcs-on-the-analog-monitor)), so an oracle label and the detector's name
the same two spellings. The wiki's CTCSS page, which links the I/Q recording, carries audio samples at 151.4,
173.8 and 186.2 Hz without saying which tones the recording holds; the oracle finds the first two. A maintainer
has confirmed the CTCSS labels in the table, "none" for both squelch captures included, and the received-tone
cases pin them: `DECODE_IQ_ANALOG_REAL_CTCSS_1514` the 151.4 Hz of `nfm_ctcss_real`, and the
`DECODE_IQ_ANALOG_REAL_CTCSS_NOFALSE_*` cases the absence of any tone on both squelch captures (see
[Received tone (CTCSS) on the analog monitor](#received-tone-ctcss-on-the-analog-monitor), which also says why the
neighbour's 173.8 Hz has no case). No committed excerpt carries DCS, so no DCS label is pinned; the DCS detector
(#523) is held to the "none" labels instead, by the same `DECODE_IQ_ANALOG_REAL_CTCSS_NOFALSE_*` cases and by
`DECODE_IQ_ANALOG_REAL_CTCSS_1514`, all of which fail on any `Received tone: DCS` line. A real DCS accept fixture is a
maintainer follow-up: record a transmitter with a known code in both polarities (and its turn-off tone), add it under
`LOCAL_SOURCES`, and pin it here.

### Qt frontend and QML screen tests

The `UI_QT_*` cases register only under `-DDSD_ENABLE_QT_UI=ON`. Most of them
link `Qt6::Core` alone and run anywhere Qt 6 is installed. The `UI_QT_QML_*` cases,
all but `UI_QT_QML_GC_POLICY`, are the exception: they run the `dsd-neo_test_ui_qt_qml`
binary, which drives the real `.qml` screens through Qt Quick Test, so they also
need the **QuickTest** module — both its CMake package and its QML plugin, which
Debian and Ubuntu package separately as `qml6-module-qttest`. Both are probed, and
those tests are left unregistered with a configure-time `STATUS` message when either
is missing, rather than failing the whole project's configure step. `UI_QT_QML_CALL_LISTS`
stands for five tests, `UI_QT_QML_CALL_LISTS_1` to `_5`: every file of `tests/ui/qml`,
dealt out so that each has about the same to do. The long files are named with their
seconds in `tests/CMakeLists.txt`; any other runs without being named anywhere. They and
the other QML suites carry the CTest label `qml`. On Windows, CI runs the QML
suites in an optimized build with the release Qt; the Debug one needs about 25 times
as long for them.

The `GUI_*` cases (`tests/gui`) cover the desktop window's program, `apps/dsd-gui`: its sessions over the real decoder, how
it closes, and one window per user, with real processes. `GUI_ENGINE_RUN` needs no Qt and registers in every desktop
build. `GUI_SELF_TEST` starts the program itself with `--self-test`, offscreen, and looks that it puts nothing into the
user's folders; the macOS and Windows Qt jobs also run that on the runner's own desktop.

```sh
cmake --preset dev-debug -DDSD_ENABLE_QT_UI=ON
cmake --build --preset dev-debug -j --target dsd-neo_test_ui_qt_qml
ctest --preset dev-debug -L qml --output-on-failure
```

CI runs these tests on Linux (`Qt UI tests (host Qt)` in `android-ci`, and again with ASan and UBSan), macOS (`macOS •
Qt UI tests (arm64)` in `macos-ci`) and Windows (`Windows • Qt UI tests (MSVC x64)` in `windows-pr`, whose push-side
twin in `windows-ctest-seed` fills its caches), each with the Qt version the APK ships. The ASan and UBSan job leaves
out the suites labelled `qml`. Every job builds the target `dsd-neo_qt_ui_tests`, which takes in each
`dsd-neo_test_ui_qt_*` executable by its name, so a new test needs no workflow change, and the terminal's wizard
(`dsd-neo_test_ui_shared_wizard`) for `UI_QT_SHARED_TOGETHER`, the two programs at once on one folder. Qt for Windows
comes from Qt's own archives, pinned in `tools/ci-dependency-pins.env` and installed by `tools/ci_fetch_qt.sh`, which
also fetches the kits for Linux and macOS that packages are built with; the other two test jobs use aqtinstall.

A Qt test that touches files keeps to what all three platforms share:

- `dsd_test_qt_isolate_paths()` (`tests/test_support/qt_test_paths.h`), called once the test has set its organization and
  application names, gives it stores of its own. Only Linux finds them through `XDG_*`: elsewhere they are the folders
  Qt's test mode gives those names, cleared at the start and at the end. Ask `QStandardPaths` where they are.
- `dsd_test_qt_symlink()` (`tests/test_support/qt_fs_fixtures.h`) makes a symbolic link (on Windows that needs
  Developer Mode or an administrator); `QFile::link()` makes a shortcut
  on Windows.
- `DsdTestDeniedAccess` takes read or write access to a file or a folder away and gives it back. On Windows
  `QFile::setPermissions()` changes only the read-only attribute, which a folder ignores.
- `dsd_test_qt_owner_only()` checks that a file is its owner's alone by the mode bits. Windows has none: there a file
  takes its folder's access list, and the app's folder is the user's own.

Each carries its own headless environment (offscreen platform, software renderer)
in the CTest registration, so it needs no window server and no GPU. Off Windows that
environment also sets `TZ=America/Los_Angeles`, a zone west of UTC with daylight saving,
so the date cases can assert literal local dates (issue #902). The zone is set before
the process starts, never by the running suite (see "Environment variables in tests"):
a case calls `testContext.localTimeZoneIs("America/Los_Angeles")`, which checks the
native and JavaScript offsets at the dates the fixtures use, and skips what needs the
zone when it is false (a run started by hand without `TZ`, or Windows, whose C runtime
reads no IANA name in `TZ`).

The suites look the same to a case on every platform: the test context pins the controls style the app pins, and on
Windows, where the offscreen platform has no fonts of its own and hints them fully, it loads the app's fonts unhinted. A
case names a local file with `testContext.fileUrl(path)`, never `"file://" + path`: a Windows path needs a third slash, or
its drive is read as a host. Load a screen from `uiDir`, which is the same URL as the case's own import of the folder; a
screen loaded by another spelling gets its own `Theme` and `Navigation`.

`UI_QT_DISPLAY_SCALE` (the Android display-size follow) uses Qt's private
`Qt6::GuiPrivate` module, whose Linux package needs the XKB development files
(`libxkbcommon-dev` on Debian and Ubuntu). It is left unregistered with a `STATUS`
message when the module is missing; the CI jobs fail when it is not registered.

The QML suites, and the C++ cases that load a production screen (`UI_QT_CONTROLLER`,
`UI_QT_RADIO_REFERENCE`), run the QML collector to completion, as the app does: each calls
`dsd_qt::applyQmlGcPolicy()` (`src/ui/qt/qml_gc_policy.h`) before its first engine exists.
`UI_QT_QML_GC_POLICY` pins the rule. With Qt's incremental collector, Qt 6.11.2 crashed the suites in
`QQmlConnections::connectSignalsToMethods()` whenever the host was busy, for example under a parallel
`ctest` with other builds running. A test that builds its own `QQmlEngine` calls the policy first. To
watch the incremental collector again, set `QV4_GC_TIMELIMIT` to a slice length in milliseconds
(Qt's default is 5): the policy keeps any integer it finds.

Android-only presentation (the receiver pill, the receiver notice, the Monitor's LOST pill and width rule) is gated on
`DecoderHost::localDeviceBrokered`, which production reads as a CONSTANT. A QML case therefore picks the brokered host
before the screen binds it: `testContext.setUsbBrokered(true)` and then `useLifecycleHost(true)` (switching the
lifecycle host off and on again republishes it). The same test context feeds the host's USB record and receiver
facts (`setLocalDeviceRecord()`, `setReceiverHealth()`, `setDeviceRequestPends()`,
`emitLocalDeviceAttached(kind)`), so these cases run on the desktop build. Every such feature keeps a
non-brokered case pinning the desktop layout unchanged. Cases whose bindings or focus rules could warn call
`failOnWarning()` in `init()` (`tst_main_receiver_notice.qml`, `tst_monitor_receiver.qml`, and
`tst_home_dongle_status.qml`'s `test_pill_keeps_focus_when_the_prompt_opens`): a focus-rule warning such as "Cannot
set activeFocusOnTab to false once item is the active focus item" is a defect, not noise. The whole QML suite
(`UI_QT_QML_CALL_LISTS`) runs without a `QWARN`; files whose warnings were real defects pin them the same way:
`tst_back_modals.qml` (a focused button's tab stop), `tst_main_session_tools.qml` (binding loops in a Main recreated
mid-session), `tst_history_session_identity.qml` (deferred work on an unloaded screen), `tst_monitor_layout_budget.qml`
(a history clear cancelling a row the list is still building) and `tst_home_scan_lists.qml` /
`tst_monitor_call_actions.qml` (an unnamed session's header). Fix a new warning at its cause rather than with
`ignoreWarning()`, unless the warning is the behaviour a case asserts.

The backup suites (`UI_QT_BACKUP_ARCHIVE`, `UI_QT_BACKUP_APPLY`, `UI_QT_BACKUP_MODEL`; issue #580) build their
configurations through the real models in storage that `dsd_test_qt_isolate_paths()`
(`tests/test_support/qt_test_paths.h`) makes disposable, and they delete whole trees. All three check that
`AppDataLocation` is the isolated root they named before touching anything, and remove trees only through one guard
(`remove_tree()`) that refuses a path that is not clean, absolute, and at or below that root; the apply and archive
suites remove single entries through the same rules (`remove_file()`). An unguarded removal of an
empty path, which `QDir` reads as the working directory, deletes `build/<preset>/tests`, so keep new tree removals
behind such a guard. `UI_QT_BACKUP_APPLY` drives the startup apply through `ApplyEnv` (`src/ui/qt/backup_apply.h`):
`engineBusy` and `freeBytes` stand in for the host and the volume, and `fault` is asked before every named step, so a
test can make a step fail (`Fault::IoError`) or stop there as if the process died (`Fault::Crash`). The suite crashes
each step of a clean apply and of a rollback in turn, runs the next start, and checks the end state against a clean
run's tree (file bytes, symlink targets, directories and settings), or against the old configuration once the rollback
had finished. The cases that need a read-only file or directory print a `note:` and skip where permissions are not
enforced (root). `UI_QT_BACKUP_MODEL` holds a job on the worker at a gate in its fake host's document copy, and
`test_recorder_parity()` compares `BackupModel`'s meta-object with the QML fixture's fake
(`tests/ui/qml_backup_recorder.h`), so the QML tests cannot drift from the model. It runs each step with stderr captured
so the libraries' expected log lines stay quiet, but its own `FAIL:` and `note:` lines go straight to the real stderr,
so a step that crashes or hangs still shows them.

#### Files shared with the terminal program

`UI_QT_QML_SHARED_IMPORTS` runs the same binary over `tests/ui/qml_shared/` with `DSD_QML_TEST_SHARED=1`: the window
then has its files together with the terminal program from its start on (`QmlSharedFolder`, `sharedFolder` in QML),
which lasts for the process. The lock is held from before the window is there until the first file of the folder lets it
go, for the screens that are open before anything was listed. What the other program does is done to the files there;
two real programs are `UI_QT_SHARED_IMPORTS`, whose second process does what `other({"put", ...})` tells it.

#### Accessibility event counts

`UI_QT_QML_A11Y_CHURN` (issue #782) counts the accessibility events the real screens raise: on Android, Qt's
accessibility bridge turns each show or hide into blocking main-thread work (`docs/code_map.md`, "Qt QML editing
convention"). It runs the same `dsd-neo_test_ui_qt_qml` binary over its own directory, `tests/ui/qml_a11y/`, with
`DSD_QML_TEST_ACCESSIBILITY=1` added to the headless environment, so the other QML runs neither measure nor pay for it:

```sh
cmake --build --preset dev-debug -j --target dsd-neo_test_ui_qt_qml
ctest --preset dev-debug -R '^UI_QT_QML_A11Y_CHURN$' --output-on-failure
```

- **Activation.** With `DSD_QML_TEST_ACCESSIBILITY=1`, `Setup::applicationAvailable()` in
  `tests/ui/qml_test_context.h` calls `QAccessible::setActive(true)` once the `QGuiApplication` exists and before any
  engine, and stops the run (`qFatal`) unless `QAccessible::isActive()` then holds; `cleanupTestCase()` turns it off.
  The offscreen platform tells Qt's activation observers as a platform bridge would, so Controls attach their accessible
  objects and a move raises LocationChanged. `setActive()` is internal Qt API, used only here. Every file in the
  directory checks `testContext.accessibilityActive()` first, so a file run without the variable fails instead of
  passing on silence.
- **Counting.** `testContext.startAccessibilityCount()` installs a `QAccessible` update handler
  (`AccessibilityCounter`), which Qt calls for every event whether or not accessibility is active, and hands each event
  on as Qt would; `stopAccessibilityCount()` puts the previous handler back. `accessibilityCount()` returns the counts
  since the start: by event type (`types`), by the nearest named object, the emitter included (`owners`), and by the
  named chain up from it (`chains`, for failure messages), and the chains in the order raised (`sequence`, the first
  2000, for a case that asserts on an order, such as which control a sheet's close focuses). `accessibilityCountWithin(scope, type)` counts what anything
  inside `scope` raised, named or not. It is keyed by address, so ask it only about objects that outlive the count, such
  as a sheet. ObjectCreated arrives before the new item has a parent, so it cannot be scoped: count a view's delegates
  through the view (`count`, `itemAdded`) instead. The walk up reads only `objectName`, the parent item and the parent,
  since the handler runs inside object construction, so give an item a case asserts on an `objectName`.
- **Driving the screens.** `testContext.tickMetrics(n)` re-sets the `metrics` context property `n` times, so every
  `metrics.*` binding re-evaluates with unchanged values, as a poll tick does to a binding whose notify signal a moving
  reading shares; `setMetric()` cannot, since an equal value signals nothing. It re-evaluates every reading group at
  once, more than production does. `publishTarget(map)` writes a whole target's readings in one batch and signals each
  group once, as `MetricsModel` publishes a target change. The fixture's `metrics` is a property map, not
  `MetricsModel`, so whether production publishes that way is `UI_QT_CONTROLLER`'s to catch
  (`test_target_change_publishes_once()`). `applyTalkgroupTable(n)` refreshes the real `TalkgroupListModel` from one of
  two prepared targets' policy tables (0 and 1, with different rows and categories; any other value goes back to the
  fixture's own table), and `talkgroupEditVersionValid(context, generation)` makes the decoder's stale-edit check
  against the table shown. `lastProfileScope()` is the scope the last KeySheet apply sent.
- **Positive controls first.** `tst_a11y_harness.qml` numbers its cases so they run before anything relies on the
  counter: accessibility is active; hiding and showing an accessible `Rectangle` counts exactly one ObjectHide and one
  ObjectShow; a move counts LocationChanged; a Controls `Button` created after activation attaches its accessible
  object (ObjectCreated and its role, because a Button raises ObjectShow even with accessibility off); `tickMetrics(10)`
  re-evaluates a binding on `metrics` ten times; nothing is counted after the stop. Run without the variable, controls
  1, 3 and 4 fail.
- **The cases.** `tst_a11y_scan_churn.qml` loads `Main.qml` as `tst_main_session_tools.qml` does, checks every sheet is
  closed by walking the tree, and asserts that steady ticks, scan hops and target name changes raise no show or hide
  under the closed sheets, that two-slot hops leave the Monitor still, and that calls raise nothing under the hidden
  Home and History screens. Its case C is the control: hops published through the defaults, the shape before #782, must
  still flood the session menu and the radio and squelch sheets, so case B cannot pass because the hops stopped reaching
  them. `tst_a11y_closed_sheets.qml` covers the closed KeySheet and SiteSheet; `tst_a11y_talkgroups.qml` the hidden
  Talkgroups screen across two targets' tables, reopening at the reader's place, an edit keeping the version it opened
  with, and a card's listening switch saying each of the card's lines once. `tst_a11y_activity.qml` covers the Activity
  screen: hidden under a busy log (new rows, merges, a loss and a name learned) it builds no row and raises no show or
  hide; open, a merge and a late name rename their row in place; each filter pill says whether it is checked. A part
  known to churn whose fix has not landed goes in the scan churn file's `pendingFix` list (sheet, part, how to find it,
  the fix): it is held as an
  expected failure, and the fix turns that into an unexpected pass, which fails until the entry is removed. Its cases F
  to H run the event loop between hops and ticks, so the pacer's renames 1 ms after a step and once a period are
  counted. F opens the Monitor's details with the step floor off: each hop renames a changed reading group once (the
  signal strip once a hop) and nothing shows, hides or moves, and nothing under the closed sheets renames. F2 hops
  between a digital and an analog target and pins the hides that content which differs causes (one each per change of
  the decode quality group, the received tone, the tone filter and its Edit button). G moves the readings 40 times at a
  100 ms period: the strip renames at most once a period and once more, and catches up. H holds the closed sheets and
  the screens hidden under the monitor to no event at all over time, at a 30 ms period with readings moving and hops.
- **Monitor toggles, focus return.** `tst_a11y_monitor_controls.qml` presses the scan's Hold through the accessible
  press action and reads its accessible checked state at once (held from the press), after the engine's state arrives, and
  when it never does (back to the engine's state after 2 s). `tst_a11y_focus_return.qml` makes the window give up its
  focus and take it back (`testContext.sendWindowFocus()`) and asks a button's set-focus action again
  (`testContext.focusAccessible()`, what Qt's bridge does for TalkBack): without `ScreenReaderFocusRelease` no Focus
  event follows (the control case, Qt's own behaviour), with it one does; a text field keeps its focus.
  `test_recent_calls_pane_is_no_focus_target` holds the Monitor's recent calls pane to no focus target: in the tree,
  not focusable, no set-focus action, its header's parts swipe stops, and TalkBack's focus on it leaves the header
  holding the keyboard focus (a focusable pane trapped backward swipes on the device; `docs/code_map.md`).
  `UI_QT_SCREEN_READER_STATE` checks the screen-reader state follows `QAccessible` on and off.
- **Covered sheets, first Spectrum open.** `tst_a11y_closed_sheets.qml`'s `test_a_covered_sheet_leaves_the_tree`
  opens the Network sheet over the Site sheet, closes it and opens it again: nothing of the Site sheet is in the tree,
  focusable or named (`testContext.accessibleNodesUnder()` lists every node, in the tree or not), and each sheet's
  refresh node raised its hide or show under the window (`testContext.accessibleParentRole()`). The text walk's
  `test_3b_covered_sheet_leaves_the_tree` covers each sheet with another, every branch shown, and finds nothing of it
  in the tree; `test_3d_covered_screen_leaves_the_tree` does the same for every other component (the screens and
  cards), and checks that each node in the tree before the sheet is back once it closes.
  `tst_a11y_scan_churn.qml`'s `test_j_first_spectrum_open_builds_at_once` opens the Spectrum through the monitor for
  the first time with a screen reader on: the loader is not asynchronous, the screen is built and shown in the same
  turn, and it puts at most 20 nodes in the tree. The first-open stall under TalkBack is a Qt limit, measured on the
  emulator, not here. `P25_MOTOROLA_ALIAS`'s `test_held_call_keeps_its_names` holds an ended call on a labelled
  trunk-scan target and on a listed talkgroup: each is named while held as it was while active.
- **Text reach.** `tst_a11y_text_reach.qml` checks that TalkBack can read every visible word (`docs/code_map.md`,
  "Qt QML editing convention"). `testContext.unreachedTexts(root, skipped)` walks the visible, unfaded `Text` items
  under `root` (subtrees in `skipped` left out) and reports each whose words (letters and digits, lower-cased) are not
  all in the name, description and value of one accessible node on its own ancestor chain that is in the tree, the walk
  the Android bridge makes; wordless text is skipped. `nodeCarries(item, text)` makes the same check against one item.
  Each screen and sheet the harness builds on its own is checked as it opens, then with every item's `visible` forced
  on, so text only some state shows is checked too; there each sheet nested inside is checked on its own as the top
  layer. `test_4_monitor_in_a_call` adds a two-slot call with the details open; `test_5_model_rows` fills the models
  the bare fixture leaves empty (a saved system, an imported CSV, RadioReference sites, a key slot, a diagnostics line
  read while paused) and checks each screen shows the rows before walking it, and the wizard's CSV choices; the
  `test_6` cases press the wizard's Advanced header and the RadioReference link as TalkBack does
  (`testContext.pressAccessible()`, with `captureOpenedUrls()` recording what `Qt.openUrlExternally` opens; the link
  through the node a touch on its words lands on, `testContext.accessibleNodeAt()`, which must have no child) and read
  the Monitor's lock state. Text no node reads must be in the
  file's one `allowlist` with a reason: an entry with `readBy` names the item that reads it instead (a field reads its
  label), which the walk checks; one with `when` applies only where its check holds (the talkgroup card's "Listening"
  line, which the switch's checked state says); one without either is text with nothing to read. The same walk reports
  every enabled heading, and every text item in a role other than StaticText or EditableText (an alert line), in the
  tree that is not focusable (`testContext.unfocusableTextNodes()`), which TalkBack's swipes would skip; the open hooks
  put the screens whose alert role is conditional into their problem state (History's failing saves, a problem
  notice). `test_1` is the positive control, and `test_9` fails on an entry nothing needs any more. A new component
  goes in `components`, with how it opens. Failure messages list the first 25 problems: a run reporting every one, a
  message of several hundred lines, crashed at exit.
- **Paced names.** `tst_a11y_paced_names.qml` checks that the app's period is 5 s, then sets
  `Navigation.speechPeriodMs` to 100 ms and updates each moving reading 40 times a few milliseconds apart (as 4 Hz for
  10 s is 40 updates over two 5 s periods): the Monitor's and Spectrum's readings, a recording's position, Signal
  Search's lines and the squelch readouts. Each node renames at least once, at most once a period over the measured
  time and once more, and at most a quarter as often as it is updated, then ends on the value on screen, while the text
  on screen follows every update. The steps run at a 2 s period: a lost lock, a held scan, a sync change, a call
  ending, play, pause, a seek, the end of a part, a new hit, the squelch gate and a new squelch setting each rename
  within 100 ms. The harness cannot focus a node as TalkBack does, so every node is held to what a focused one needs.
  Other QML tests that read a paced name shorten the period in `initTestCase()` and restore it in
  `cleanupTestCase()`, since the files of one run share the singleton.
  Case F flips the lock and a decode-quality reading 40 times at a 200 ms floor: the strip, the hero and the summary row
  rename at most once a floor and once more, and end on the last state. Case F2 publishes one hop, whose keys change in
  separate notifications, at a 300 ms floor and the app's 5 s period, then moves the SNR for two floors: the strip
  renames once. Case C2 has the host leave a seek unapplied and playback stop, then plays past where the seek asked to
  land: no rename until the period. Case G holds a hidden monitor to silence at a 30 ms period. Case H runs 50 scan hops
  at a fifth of the app's times (60 ms apart, a 1 s period): the scan header renames at most once a period and once
  more, ends on the current target, and a hold is heard at once. Case I retunes the canned spectrum
  (`testContext.setSpectrumCenterHz()`) over ten scan hops at the app's period: no focusable heading on the Monitor or
  the Spectrum is renamed, and no scale tick is in the tree. The site sheet's mixed-protocol hops
  (`test_open_site_sheet_on_hops`) rename its heading 0 times. Case K runs 50 scan hops at a tenth of the app's times
  (30 ms apart, a 500 ms period, a 100 ms floor): the strip, the countdown, the hero, the Spectrum's status line and
  readout, and the Signal & site description rename at most once a period and once more, end on the value on screen,
  and a hold and then a lock are each heard at once.
  `tst_a11y_closed_sheets.qml`'s `test_open_site_sheet_on_hops` keeps the open site sheet to one rename per field group
  a hop and one hidden group per protocol change; `test_open_network_sheet_refreshes` gives the open Network sheet 10
  refreshes that change only the engine's last-seen times on 10 rows (no show, hide or rename), then one changed entry
  (one rename, at once), one new entry (one row added) and the same neighbours on another system (each row renamed once,
  at once, and kept with its neighbour); `test_open_network_sheet_keeps_its_order_for_a_screen_reader` (this run has a
  screen reader on) shows the neighbours in frequency order and moves one to the top of the model's list 16 times: no
  row moves, shows, hides, is renamed or raises a LocationChanged, and every row is read as what it shows
  (`tst_network_sheet.qml`'s `test_recent_first_without_a_screen_reader` checks the most recent first, rows moving with
  their entries, without one); `test_open_network_sheet_capped_arrivals` has 20 radios register into a full section of
  100: at most one rename each, none elsewhere, and the radio at row 50 keeping its row and name;
  `test_open_network_sheet_clear_and_refill` empties and refills the list in one turn (nothing at all) and a turn apart
  (the rows kept, out of the tree in between, and only "(none announced)" showing and hiding);
  `test_open_network_sheet_hold_reads_nothing` empties the list: each held row reports itself invisible and unnamed, and
  the section's "(none announced)" is in the tree and shows once;
  `test_open_network_sheet_shrink_hides_departed_rows_at_once` shrinks 8 rows to 6 and, before the event loop runs
  again, draws and names only the 6, the 2 hiding as they go; `test_open_key_sheet_drops_a_slot_at_once` drops the key
  sheet's second slot: its row is hidden at once and never reads an empty slot; `test_open_network_sheet_on_hops`
  publishes 10 hops between an eight- and a six-neighbour target to the app's own P25NetworkModel as UiController does
  (`testContext.hopNetwork()`): two rows hide or show a hop, the row at index 3 stays the same item, and each row ends
  on the new target's entry; `test_open_network_sheet_on_mixed_hops` hops 10 times between a P25 target and one with no
  P25 network, for 8 and for 30 neighbours: the rows raise no show, hide, move or description change, only one rename
  each a hop (unnamed as they are held, named as they come back), no row is shown or read on the other target, "(none
  announced)" shows and hides once a hop, and the sheet's main-thread events are the same for both counts;
  `test_open_key_sheet_keeps_its_slot_rows` publishes new slot lists to the open key sheet (no show or hide).

The Android side, which no host test reaches, is checked by hand on an emulator: "Qt upgrade checks" in
`docs/code_map.md`.

#### Build-time constants that gate a branch

`DSD_RR_APP_KEY` bakes the RadioReference application key into a generated C
source at configure time, so `dsd_rr_builtin_app_key()` is a compile-time
constant and a test can only ever see the configuration it was built in. A
keyless build — every developer machine and every CI job but one — cannot reach
the shipped behaviour where the baked key is authoritative and a stored override
is ignored.

Two things close that, and both are needed:

- `RadioReferenceModel::chooseAppKey(builtin, override)` is a static, public pure
  function taking both candidates as arguments, so every combination is asserted
  in any build. This is what catches a regression on a developer's machine.
- The `qt-ui-tests` job reconfigures the same tree with a dummy
  `DSD_RR_APP_KEY` and re-runs `UI_QT_RADIO_REFERENCE`. Only the generated
  one-line key file recompiles, so it costs a relink. This is what proves the
  chosen key reaches the SOAP envelope and the ignored override does not.

The pattern generalises: when a build-time constant selects a branch, take the
constant as a parameter somewhere testable rather than reading it in the code
under test, and reconfigure in CI to prove the wiring. A case that reads the
constant directly must assert *against* it (`hasAppKey() == baked`) rather than
assume a configuration, or it passes only in the one it was written in.

```sh
DSD_RR_APP_KEY=CI_DUMMY_KEY_not_a_real_credential cmake --preset dev-debug -DDSD_ENABLE_QT_UI=ON
cmake --build --preset dev-debug -j --target dsd-neo_test_ui_qt_radio_reference_model
ctest --preset dev-debug -R '^UI_QT_RADIO_REFERENCE$' --output-on-failure
```

#### Guards that gate which code compiles

`USE_RADIO` is defined only when the radio pipeline is available — an SDR
backend was found, or `DSD_FORCE_RADIO_PIPELINE=ON` — and it guards
declarations, not only call sites. A test that calls a `USE_RADIO`-only helper
from outside the guard therefore compiles wherever a backend is present and
fails only where the symbol is absent:

```
error: implicit declaration of function 'test_...' [-Werror=implicit-function-declaration]
```

The run-time form of the same mistake is quieter. A case that asserts on a
handler existing only under `USE_RADIO` — a queued `DSD_APP_CMD_MANUAL_TUNE`,
say — watches the command drain with no handler in a radio-off build, so the
expectation stops holding without anything failing to compile.
`tests/ui/test_ui_cmd_queue.c` shows the split: validation cases that hold in
any build stay outside the guard, cases observing a radio handler sit inside it.

`backend-matrix (neither)` builds and runs ctest with all three SDR backends
off, on pull requests as well as pushes, so either mistake fails the pull
request rather than the default branch. Reproduce that configuration locally
when a change touches a `USE_RADIO` guard:

```sh
cmake --preset dev-debug -DDSD_ENABLE_RTLSDR=OFF -DDSD_REQUIRE_RTLSDR=OFF \
  -DDSD_ENABLE_SOAPYSDR=OFF -DDSD_REQUIRE_SOAPYSDR=OFF \
  -DDSD_ENABLE_AIRSPY=OFF -DDSD_REQUIRE_AIRSPY=OFF
cmake --build --preset dev-debug -j "$(nproc 2> /dev/null || sysctl -n hw.ncpu)"
ctest --preset dev-debug --output-on-failure
```

Clear the `DSD_REQUIRE_*` flags alongside the `DSD_ENABLE_*` ones. Against a
cached build tree, configure otherwise stops with
`DSD_REQUIRE_RTLSDR=ON requires DSD_ENABLE_RTLSDR=ON.`

A third form fails only with Clang: state that only radio code uses, defined
in every build. A `static` global that every build writes but only radio cases
read (a counter in a `--wrap` fake, say) is reported by Clang 23's
`-Wunused-but-set-global`, and a `static inline` function whose callers are all
radio-only by `-Wunused-function`; GCC reports neither. Give the definition,
and every write to it, the guard of its readers.
`Linux • Debug • build (radio off, clang)` builds this configuration with Clang
on every pull request except prose-only changes: the default target and every `dsd-neo_bench_*` target,
which the default target leaves out. To reproduce it, configure a separate tree
with Clang:

```sh
cmake --preset dev-debug -B build/clang-radio-off -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DDSD_ENABLE_RTLSDR=OFF -DDSD_REQUIRE_RTLSDR=OFF \
  -DDSD_ENABLE_SOAPYSDR=OFF -DDSD_REQUIRE_SOAPYSDR=OFF \
  -DDSD_ENABLE_AIRSPY=OFF -DDSD_REQUIRE_AIRSPY=OFF
cmake --build build/clang-radio-off -j "$(nproc 2> /dev/null || sysctl -n hw.ncpu)" --target all \
  $(ninja -C build/clang-radio-off -t targets all | sed -n 's/^\(dsd-neo_bench_[A-Za-z0-9_]*\): .*/\1/p')
```

Module-private test probes compile only with `DSD_NEO_TEST_HOOKS`, so production
builds carry neither the probes nor the counting behind them. A test that needs
one compiles the module's source into its own executable with that define. For
example, `APP_CONTROL_TRUNK_SCAN_VALIDATE` builds in
`src/app_control/trunk_scan_document.cpp`, whose
`trunk_scan_document_internal.h` counts the channel maps one
`dsd_app_trunk_scan_validate_bundle()` call inspects and the files it dry-runs,
so the test can show that rows naming the same file share one check.

### Terminal input on a real pty

`UI_MOUSE_PTY` (`tests/ui/test_ui_mouse_pty.c`, every host but Windows) runs the terminal's frame loop
(`ui_async.c`) with the real mouse capture (`ui_mouse.c`) and key read (`ui_read_key.c`) on the host's ncurses,
through a pseudo-terminal: `posix_openpt()`, the slave dup'ed onto stdout (as `newterm()` writes there, and `putp()`
always does) and `newterm("xterm-256color", stdout, slave)`. The test writes SGR mouse reports into the master and
polls the slave until they are queued, then runs frames. It covers a class that stubs cannot show: ncurses' `wgetch()`
loops into a blocking read when a queued report does not match the parse mask, so a capture switched off with
`mousemask(0)` froze the UI thread on the next click until another key arrived. After the menu opens, the setting goes
off and the `-Y` scan stops, a click, a lone press and a wheel notch are each queued with no key typed after them, and
every frame must return within 1 s, leave the input empty, step nothing and hand no key to a handler. The bound is
loose on purpose: a frame that blocks waits for a key that never comes, so 1 s only has to clear a scheduler stall on a
loaded runner. A frame that blocks would hang, so `alarm()` fails the test after 20 s. It also checks the tracking strings reach the
terminal (`ESC [?1006;1000h` / `l`) and that wheel notches step with the capture on. Ctrl+Z / `fg` is run as
ncurses' SIGTSTP handler runs it, without the stop: `endwin()`, `raise(SIGCONT)` and the resume's `doupdate()` (or a
frame, whose refresh resumes): the resume turns tracking on, the next frame must leave it as the capture is (off, or
on), and idle frames after it must write nothing. A closed terminal's `endwin()` and a reopened one's first
`doupdate()` must not turn tracking on. The test's open and close doubles keep the real screen lifetime (`newterm()`
and `set_term()` at the open, `endwin()` and `delscreen()` at the close, issue #1023), so the reopen case checks that
the old screen was freed and steps a frame on the new one, which the UI configures again at its first frame (a
reopened screen's first `getch()` blocked before). The admission reads `TERM` and
`NCURSES_GPM_TERMS` through session overrides, so the host's environment does not matter. It exits 77 (skipped) with
no pty, no `xterm-256color` terminfo, or an ncurses without button 5.

### Decode time in unit tests

Decode decisions and decoded-output stamps read the decode clock (`<dsd-neo/runtime/decode_clock.h>`), never the
platform clock (`docs/code-quality-guardrails.md` has the rule). So a test that steps a decode window, an expiry or a
stamp drives the clock's TEST source, rather than sleeping through the window or wrapping `time()` at link time:

```c
static const uint64_t k_t0_ns = 1000000000000000000ULL; /* far from any platform clock reading */
dsd_decode_clock_use_test(k_t0_ns); /* before anything stamps, init included */
/* ... set up and run the code under test ... */
dsd_decode_clock_test_set_ns(k_t0_ns + 1250000000ULL); /* 1.25 s later */
/* ... check the window, reading now back through dsd_decode_now_*() ... */
dsd_decode_clock_use_system(); /* on every return path */
```

- Select TEST before anything stamps. Init seeds stamps from the clock (`initState()`, `p25_sm_init_ctx()`), and a
  stamp taken on the system clock read against a TEST value compares two origins.
- TEST holds one value for the monotonic and the wall reads alike (`dsd_decode_time()` is its whole seconds), so a rule
  that compares wall seconds, such as the `-Y` hangtime step in `ENGINE_NO_CARRIER_RESET`, is stepped a second at a
  time.
- Time moves only when the test moves it. A loop that waits for decode time to pass steps the clock itself, as the P25
  call-skip case in `P25_P2_FRAME_LOCKOUT_SM` does, 100 ms a voice burst. Unstepped, it never ends on TEST, and on
  SYSTEM it sits out the whole window in real time.
- A case that orders two stamps, such as a stop and the start that follows it, runs on TEST and steps between the two
  events. On SYSTEM, two events sent back to back can land in one reading of a coarse clock (a virtualised CI runner;
  macOS reads `CLOCK_MONOTONIC` in microseconds), so a strict comparison fails now and then (issues #619 and #747).
  `P25_SM_UNIFIED_CORE` runs such cases through `run_on_test_decode_clock()` and steps with `decode_clock_step()`.
  Running a binary on TEST without stepping finds them: a frozen clock is the coarsest clock there is, so a case that
  needs the clock to move between two events fails on every run instead of now and then.
- A frozen clock also hides a stamp that should not have changed: a refresh to now leaves it as it was. A case on TEST
  steps between the frames it sends, as the system clock moves between them, and before an event whose stamp it
  expects to be kept.
- Step by whole milliseconds. At the 1e18 ns origin above a double resolves about 1.2e-7 s, so a 1 ns nudge on a
  stamp read back through `dsd_decode_now_mono_s()` vanishes. The same holds for stamps near a replay's capture time
  (about 1.8e9 s, 2.4e-7 s): compare an age measured there with an explicit tolerance.
- The source is process-wide, so put it back with `dsd_decode_clock_use_system()` on every return path, failures
  included, or the next case in the binary inherits it. Leaving TEST carries no value into SYSTEM. Leaving REPLAY does:
  SYSTEM's monotonic reads then go on from the replay's capture time for the rest of the process, so a case that runs
  a replay leave (`dsd_engine_decode_clock_leave_replay()`) leaves later cases reading SYSTEM there; they use TEST or
  run before it.
- Real-time reads (`dsd_realtime_*()`: sleeps, condvar deadlines, ring, device and socket timeouts) do not move with
  TEST. A case that needs both steps the decode clock and lets the real one run.
- `dsd_decode_clock_use_replay(anchor_s)` and `dsd_decode_clock_set_media_ns()` (monotone: a smaller value is ignored)
  stand in for a replay's capture time the same way, as `ENGINE_NO_CARRIER_RESET` and `APP_COMMAND_QUEUE` do to test a
  replay leave.
- A test that compiles protocol, core, app-control or terminal sources directly instead of linking `dsd-neo_runtime`
  gets the clock from `dsd-neo_test_decode_clock`: add its target to `_DSD_NEO_DECODE_CLOCK_TEST_TARGETS` in
  `tests/CMakeLists.txt`.

### Environment variables in tests

Production code never writes the process environment (#782): an option or a menu edit sets a session
override in `<dsd-neo/platform/env.h>`, and every reader copies values out through `dsd_env_read()` or
`dsd_env_value`. A test that needs a user's exported variable seeds the real environment with `dsd_test_setenv()`/
`dsd_test_unsetenv()` from `tests/test_support/test_env.h` (every test target can include it), before it starts a
thread that reads it; those also move `dsd_env_generation()`, so a reader that caches by it (the Unicode check) reads
again. An override wins over the environment, so a test that runs code which sets one (a parse, a bootstrap, a menu
toggle) and then exports a new value calls `dsd_env_clear_layer(DSD_ENV_LAYER_SESSION)` first, or sets the override
itself with `dsd_env_set()`. To prove that a path writes nothing, compare `environ` before and after, as
`RUNTIME_ENV_NO_PROCESS_WRITES` does: neither ASan nor TSan intercepts `setenv()`/`getenv()`, so a sanitizer run cannot
see the race itself.

A test that bootstraps or runs the decoder must not see the developer's settings: an exported `DSD_NEO_CONFIG` is
loaded and then autosaved over, and `DSD_NEO_DMR_T3_CALC_CSV`, the API variables and the DSP overrides change what the
run does. A C test calls `dsd_test_isolate_env(home)` first (`test_env.h`: every `DSD_NEO_*` variable removed, in any
case on Windows, whose C library reads names that way, and `HOME`, `XDG_CONFIG_HOME` and `APPDATA` at a folder of the
test's) and runs nothing when it fails; a CMake script or Python test that starts `dsd-neo` drops
every `DSD_NEO_*` variable from the child's environment and points those three at its work folder
(`tests/cli_terminal_start_failure_check.cmake`, `tests/cli_terminal_hidden_errors_check.py`).

### The first start with an older version's files

`CLI_FIRST_START_*` (`tests/cli/test_cli_first_start.py`, on Linux) start whole programs with the files that a user of an
older version has: what is listed, all that is told and when, that each system is received on its own frequency, and that
each old file stays as it was. `GUI_FIRST_START_*` (`tests/gui/test_gui_first_start.py`) do so with the desktop window
and the terminal program, one after the other, beside each other, and each ended at a step of its start. All programs of
a case have one set of folders, kept across their starts. At the end every name below it has to be known to the test
(`KNOWN`, `KNOWN_TOO`), so **a new file of the library, of a session or of the window is added there**. On a runner of
GitHub (`GITHUB_ACTIONS`) the names and times in the runner's own folders are compared too, those of Windows and macOS
among them, to find a program that goes past the environment; elsewhere these folders are not looked at. Of the
environment of who runs the tests, all that names folders or settings of Qt, the desktop or the sound server is left out
(`User.drops`), but for where Qt lies. A build without radios checks the lists and leaves the
receiver out.

No case depends on how fast a program is. `first_start_hand.cpp` holds one at a step until the test lets it go, and
`first_start_eye.cpp`, in the test's windows alone, says what is on the screen and presses a button as a screen reader
does. On Windows and macOS the environment does not move the window's folders: two cases run there, in folders of Qt's
test mode that belong to that run alone (`DsdTestQtStores::foldersOf()`).

The files are in `tests/fixtures/first_start`, a folder for each version, **made by that version's own code and never by
hand or by today's**. Its README says how.

### Temporary files and directories

A test must remove every temporary file and directory it creates, on its failure
paths as well as when it passes. `dsd_test_mkstemp()`, `dsd_test_mkdtemp()` and
`dsd_test_capture_stderr_begin()` in `tests/test_support/test_support.h` create
them under `dsd_test_tmpdir()`: `DSD_NEO_TEST_TMPDIR`, else `TMPDIR` (`TEMP` or
`TMP` on Windows), else `/tmp` (the working directory on Windows). Create them
with these helpers, not at a fixed path such as `/tmp`, which the checks below
do not look at. The
temp directory's own path can contain a dot, so when the code under test reads
meaning from a path's text, such as an extension, open the file by a bare name
from a `dsd_test_temp_cwd_enter()` directory instead. Remove each file with
`remove()`, including any the code under test wrote there, such as a P25
control-channel cache file or an I/Q capture's sidecar, then remove the
directory with `dsd_test_rmdir()`. `dsd_test_remove_temp_dir()` does both from a
list of file names. Never remove a directory with `remove()`: the native Windows
CRT does not remove directories, so it would stay behind there. Check the result
of the directory removal and fail the test if it fails. The removal succeeds
only on an empty directory, so the check also catches a file the test forgot to
list or a new file the code under test starts writing.
`dsd_test_capture_stderr_read()` deletes the capture file it reads. A test that
does not read its capture removes `cap.path` itself after
`dsd_test_capture_stderr_end()`. A test that only silences what the code under
test prints uses `dsd_test_quiet_stderr_begin()` and `_end()` instead, which
send stderr to the null device and write no file.

A failed `assert()` aborts the test before its cleanup runs. Once a temporary
file or directory exists, check with a counted failure instead: print what
failed, remove the file or directory, then return the failure. A write that
fails while the test sets up its file counts the same way. An open that fails
can still have created the file, so remove it on that path too. Close every
handle on a file before removing it, including one the code under test hands
back from an open the test expects it to refuse: the native Windows CRT cannot
remove an open file.

Keep large objects off the stack. A Windows main thread gets a 1 MiB stack where
Linux gives 8 MiB, so a test that declares a `dsd_state`, an `Event_History_I`
(3.7 MB) or another multi-megabyte object as a local crashes only on Windows,
which CTest reports as a segfault. Make such a local `static` and clear it before
use. GCC and Clang build every test with `-Wframe-larger-than=786432`, so a frame
over 768 KiB fails the Linux build instead.

Production writes CSV, INI and group files in text mode, so on Windows their
lines end in CRLF. Compare such a file's contents after reading it in text mode
(`"r"`), and binary output, such as an MBE recording, byte for byte (`"rb"`).

CTest gives every test a temp directory of its own,
`build/<preset>/test-tmp/<TEST_NAME>`, through `TMPDIR`, `TEMP`, `TMP` and
`DSD_NEO_TEST_TMPDIR`, which the C helpers, Python's `tempfile`, Qt and pwsh read
(`cmake/TestTmpdir.cmake`). Before its first test, every ctest run removes
`test-tmp` and makes one empty directory per test (the `CTEST_CUSTOM_PRE_TEST`
step in the generated `CTestCustom.cmake`), so a run starts clean even after one
that left files; run one ctest at a time per build tree.
`tools/check_test_tmp_leftovers.sh build/<preset>` runs after ctest in every CI
job that runs it, whether ctest passed or not, and in `tools/preflight_ci.sh`
(on `build/dev-debug`). It walks `test-tmp` two levels deep in one traversal,
without following links, fails naming each test whose directory is not empty
and what it left, and deletes nothing: the files stay for a look until the next
ctest run. It fails closed: an unreadable directory or test list, a linked
`test-tmp` or test directory, a stray entry or a directory no test was given,
or a test directory `build/<preset>/test-tmp.names` lists but that is missing
each fail the check. The pre-test step is written into each binary directory
that registers tests, the directories above them and the top, so
`ctest --test-dir build/<preset>/tests` starts clean too. A build tree whose
path holds a `"`, a `;` or (off Windows) a `\` cannot carry ctest's pre-test
command, so configuring one with tests fails. Each test also gets
`GIT_CEILING_DIRECTORIES` at `test-tmp`, so git run in a test's scratch
repository never finds the checkout's own repository above it. And
`XDG_CONFIG_HOME`, `XDG_DATA_HOME`, `XDG_CACHE_HOME` and, for Windows, `APPDATA`
name directories in the test's own that are not there, as `DSD_NEO_CACHE_DIR` does,
and `DSD_NEO_CONFIG` is empty, unless the test sets them itself: no test reaches
the settings and data of the user who runs it, and one that writes some and
leaves them is found by the check. Qt does not look there on Windows and macOS, and a
test that is started by hand has none of this: a Qt test calls
`dsd_test_qt_isolate_paths()` before it makes anything of the app.

Run the check yourself after a local ctest run:

```sh
ctest --preset dev-debug --output-on-failure
tools/check_test_tmp_leftovers.sh build/dev-debug
```

A test must not open a real sound device either: where `XDG_RUNTIME_DIR` is
unset, as on the CI runners, libpulse makes its runtime directory in `TMPDIR`
and leaves it there. `initOpts()` picks the PulseAudio output, so a test whose
code can open output sets `opts->audio_out_type = 9` (no audio output), and a
CLI run passes `-o null`. A test whose decoder falls back to the PulseAudio
input by design (a TCP or file input that ends) gives it
`PULSE_RUNTIME_PATH` inside its own temp directory, as
`tests/pcm_input_paths_check.py` does.

`dsd_neo_add_test_tmpdirs()` is called last in each directory that registers
tests (`tests/`, `tests/fuzz/`, `apps/dsd-cli/`); a test registered after that
call gets no directory of its own.

The JVM ignores `TMPDIR`, so `tests/android/run_jvm_tests.py` gives each Kotlin
test a directory of its own as its `java.io.tmpdir` and native temp directory,
and fails naming anything the test left there, also when the test itself
failed. Tests run in the caller's working directory, so relative files the
caller's JVM options name still resolve; only `FileListingTest`, which binds a
Unix socket by a short relative name, runs in its temp directory, and not when
the caller's JVM options name a relative file (its socket case then skips). Every JVM
runs with `-XX:-UsePerfData`, whose `hsperfdata_<user>` directory would
otherwise stay in the system temp directory. Before compiling and before each
test, the runner asks the JVM what it ends up with (`-XshowSettings:properties`
and `-XX:+PrintFlagsFinal`): `_JAVA_OPTIONS`, or an options file named there,
can override the command line, and the runner refuses to run when the
`java.io.tmpdir` is not its own or `UsePerfData` is back on. For kotlinc it asks
the java the launcher starts (`JAVACMD`, else `JAVA_HOME`'s), with `JAVA_OPTS`
on its command line. The probe itself writes no performance data
(`-XX:+PerfDisableSharedMem`), and a probe that fails reports only the JVM's
launch errors, without option values.

That does not catch a file a test creates by a relative path, which lands in its
working directory: `build/dev-debug/tests` for most tests, the source tree for
the `TOOLS_*` scripts, or one a test creates at a fixed path, such as under
`/tmp`, or under a temp directory it chose itself. So after a change to how
tests make files, compare those before and after a run too:

```sh
T=$(mktemp -d)
find build/dev-debug/tests | sort > "$T.build"
git status --porcelain --ignored > "$T.src"
ls -A /tmp | sort > "$T.tmp"
ctest --preset dev-debug --output-on-failure
find build/dev-debug/tests | sort | diff "$T.build" -   # prints nothing
git status --porcelain --ignored | diff "$T.src" -   # prints nothing
ls -A /tmp | sort | comm -13 "$T.tmp" -   # prints only what other programs made meanwhile
rmdir "$T"; rm "$T.build" "$T.src" "$T.tmp"
```

Repeat this in a `-DDSD_ENABLE_QT_UI=ON` build with `-R '^UI_QT'` and
`QT_QPA_PLATFORM=offscreen` when a change touches the Qt tests.

### Native CPU tuning tests

`TOOLS_NATIVE_ARCH` (`tests/tools/test_native_arch.py`) configures the small
project in `tests/tools/native_arch/` with the build's own compilers and reads
its `compile_commands.json`. A plain Release or RelWithDebInfo configure must
carry the host-tuning flag (unless the compiler rejects it), Debug must not, and
`-DDSD_ENABLE_NATIVE=OFF`, a target ISA in `CMAKE_C_FLAGS` or
`CMAKE_CXX_FLAGS_RELEASE`, and a toolchain file that sets `CMAKE_SYSTEM_NAME`
must each skip it with the reason the configure output prints. It also runs
`dsd_native_arch_skip_reason()` in script mode for the cases a host cannot
configure (Android, iOS, Emscripten, universal and non-host macOS
architectures, a compiler target), and on Linux x86 compares the MSVC CPUID
probe (`cmake/native_arch_probe.c`, built with the host C compiler) against
`/proc/cpuinfo`. It needs Ninja and skips without it.

A native Release build changes code generation (wider vectors, FMA
contraction), so run the full suite in both a default `dev-release` build
(`-DBUILD_TESTING=ON`) and a `-DDSD_ENABLE_NATIVE=OFF` one when a change touches
`cmake/NativeArch.cmake` or numerically sensitive code. CI builds that ship, or
whose objects or dependency prefixes are cached and reused on other runners,
stay portable: they pass `-DDSD_ENABLE_NATIVE=OFF` (and
`-DMBELIB_ENABLE_NATIVE=OFF` for mbelib-neo). The `build-linux` job keeps the
default tuning and hashes the CPU target that GCC resolves `-march=native` to
into its ccache keys (`CCACHE_EXTRAFILES`), because ccache before 4.12 hashes
that flag literally.

### RF level warnings under the digital AGC (issue #963)

Every case below that relies on the digital AGC being wanted sets `DSD_NEO_RTL_AGC` itself (`IO_RTL_RETUNE_PREPARE` and
`IO_RTL_USB_SWAP` per case, `IO_RTL_TCP_RECONNECT` for the whole binary, `IO_RTL_USB_WEDGE` for its one case, restoring
the caller's value), so each passes whatever the caller exported.

A HOT or CLIP reading warns only as `dsd_input_level_warns()` says: unless `digital_agc` says the RTL2832U digital AGC
set it. `CORE_INPUT_LEVEL` pins the rule for both values of the flag, the advice and both advisory formatters with no
advice (a defined line, no `: advice`), the unchanged classification, and the toast and the console warning, the latter
through the runtime log tap (no `RF Level` line for a reading that does not warn, the expected one for one that does).
The device's flag is what this process last wrote to register 0x19 on the current handle or connection, so each case
is checked against the fake's register or the server's commands. `IO_RTL_RETUNE_PREPARE` (`test_usb_level_digital_agc`)
drives the USB gain fake through a fresh device, automatic gain with the digital AGC (1) and with `DSD_NEO_RTL_AGC=0`
(0), manual and nearest gains, test mode on and off, a refused gain whose rollback took (the value stays), a refused
test-mode write (0 until a write takes), a failed rollback (what the last attempted write wrote), a test-mode write
while the gain state is unknown (1, the fake's register holding the digital AGC), a fresh device's failed first change,
and an automatic request whose tuner write and rollback are both refused (`mode_fault`: neither reaches the register,
which still holds the digital AGC, and the flag stays 1). `IO_RTL_USB_WEDGE`
(`test_latch_before_the_register_write_keeps_the_agc_flag`) latches a stop inside a gain change's tuner write on a
handle that stays valid: its register step never runs and the flag stays 1, as it does for a test-mode setter the latch
refuses. `IO_RTL_USB_SWAP` covers direct sampling on, off and refused (the flag stays as it was), the value a stall
recovery sets from what its replay wrote (each checked on the first block of the reader the recovery resumes; one
replay writes the digital AGC off under `DSD_NEO_RTL_AGC=0`, register 0x05 and a 0 stamp), a
reader stopped and started on the same handle (its first block keeps the flag), a failed recovery (0), a test-mode setter ended before its first attempt (no
register write), and each measured block's stamp through the stream's published record, told apart by its sample count
(the block published before a gain change keeps its flag until the next one). `IO_RTL_TCP_RECONNECT` covers what was sent on the current connection (`level_digital_agc_follows_commands`:
test mode off with no gain ever sent publishes 1, a direct-sampling command changes nothing, each failed unit reads 0
while the rig holds the replacement's hand-off and the replay's value after, a replay with no register command reads
0), automatic gain requested while test mode holds the register (`level_digital_agc_under_testmode`: 0 against the
server's 0x03, before and after a reconnect), a setter whose connection was replaced while it was in flight
(`level_digital_agc_retired_sender`, the commit hook
ordering it: the replacement keeps 1), and a replay built with no register command while a retired connection's gain
setter fails during its send (`level_digital_agc_replay_snapshot`, the send hook ordering it: 0). Each block it checks
was measured after the change's commit (`updated_ms` against the real-time clock read after it), and each check also
reads what the server received: a register command and the register it leaves, or none.
`IO_RTL_REPLAY_EOF_AND_CF32` checks a replay's level has no flag, also for a clipping capture recorded under
automatic gain, which warns; `IO_NET_IQ_STREAM` checks a stream's published level has none and warns; `APP_CONTROL_INPUT_LEVEL_VIEW`, `UI_QT_METRICS_MODEL`
(a held warning that ages out on a HOT or a CLIP reading under the digital AGC says nothing, one that ages out on an OK
reading says "RF level OK"), `UI_NCURSES_PRINTER_HELPERS` and the Monitor and Radio sheet QML tests cover the readers.

### PulseAudio against a stand-in server (issues #1058, #1068)

`PLATFORM_AUDIO_PULSE_PLAYBACK_*` run the PulseAudio backend, its pump thread and
the real libpulse against `tests/test_support/fake_pulse_server.{c,h}`, a small
server of the native protocol on a Unix socket. A test sets the sinks and sources
it has, whether it treats names as PipeWire does (a stream for a name nobody has
plays on the default device), where it attaches or moves a stream, how much audio
it takes, and at which request it stops answering, hangs up or refuses. Each case
is a CTest and a process of its own, so the waits for a bound run at the same time:

```sh
ctest --preset dev-debug -R PULSE_PLAYBACK -j "$(nproc)" --output-on-failure
```

`tests/CMakeLists.txt` compiles the backend into the test with shorter bounds
than it ships with. They stay far below the 30 s after which libpulse gives an
unanswered request up itself, so a case fails when a bound is gone, and far above
what an answered request takes on a loaded machine. The test points libpulse at
its own `client.conf`, cookie and runtime directory: it neither reads the user's
settings nor starts a sound server.

### RTL-SDR stall emulation (hardware)

The USB stall recovery and the rtl_tcp reconnect run against fakes in CTest (`IO_RTL_USB_IDENTITY`, `IO_RTL_USB_SWAP`,
`IO_RTL_USB_RECOVERY`, `IO_RTL_TCP_RECONNECT`, `DSP_SYMBOL_STREAM_GAP`, `ENGINE_STREAM_GAP`, and for the Android
descriptor path `IO_RTL_USB_FD_RECOVERY`, whose reset and identity reads are test hooks), which never open a real
dongle. A receiver that stops completing USB transfers (#963) runs against the same fakes: `IO_RTL_USB_WEDGE` wedges
the fake dongle (`rtl_device_test_usb_dongle_wedge()`, or `wedge_on_op` at a chosen op: that op and every later one
but the close is refused, and the wedge query reports it on every thread) or has the reader seam return `-ETIMEDOUT`,
and checks the one log line, the retired connection and its reset obligation, the session's end, the recovery that
never resets in place, the open and close points, the stop latch closing controls (a stop latched from inside a
control's first write, `on_op`, stops its retry loop) and the reader's scheduling roles
(`rtl_device_test_set_reader_role_hook()`). A stop's step lines (#963, `tests/test_support/rtl_stop_steps.h`) are read
from the captured log: `IO_RTL_USB_FD_RECOVERY` checks that a stop then a destroy, a destroy alone and a stall
recovery each log the stream's two steps and the close's two once, in order, with the close's first line before its
first USB operation (the log tap's lines go into the dongle's op list) and its last after the close, and, with the
streaming reader held after the cancel reached it (`rtl_device_test_usb_stream_hold_exit()`), that "stopping the
stream" is logged and "stream stopped" is not until the reader has returned; `IO_RTL_USB_WEDGE` that a wedged close
logs the handle kept with the close's code, and that a failed recovery logs the old handle's close and the reopened
handle's kept close; and `IO_RTL_USB_SWAP` that a device opened by index
logs none of them, for a stop and a destroy and, with libusb, a stall recovery. `IO_AIRSPY_SOURCE_WEDGE_SERIAL` and
`_FD` run the Airspy adapter over the SDK double's wedge (`wedge_at`, `wedged`, `calls_while_wedged`), the `_FD` build
(`AIRSPY_SOURCE_TEST_OPEN_FD`) through the double's `airspy_open_fd()` as Android opens it; the test SDK header gains
the wedge query's declaration when the vendored `airspy.h` lacks it. `IO_RTL_CAPTURE_WRITES` (`hop_after_stop_latch`)
checks that a retune after the stop
writes nothing and logs no failure, and `RUNTIME_RT_SCHED` the USB role's overrides with DONGLE only, USB only and
both configured. To check one on hardware, use a spare RTL-SDR that nothing else needs: the emulation stalls it until it is
reset or replugged.

The field stall left every bulk transfer pending in the kernel with no error, while the control endpoint still
answered; closing and reopening the dongle brought no samples, and a USB port reset did. Holding the RTL2832U's
endpoint-A FIFO in reset exercises detection and recovery: write 0x1002 to its `EPA_CTL` register (USB block, address
0x2148),
as librtlsdr's `rtlsdr_reset_buffer()` does before it writes 0 again, and leave it there. It is a vendor control write on
endpoint 0, which a second process can make while dsd-neo holds the dongle's interface: request type 0x40, request 0,
value 0x2148 (the register), index 0x0110 (USB block, write), data `10 02` (big-endian). With pyusb, for example:

```python
import usb.core
dev = usb.core.find(idVendor=0x0bda, idProduct=0x2838, serial_number="<serial of the spare dongle>")
dev.ctrl_transfer(0x40, 0, 0x2148, 0x0110, b"\x10\x02")
```

This emulation can be cleared by an ordinary close and reopen, which releases the FIFO; it cannot prove that
a USB reset is necessary for the field failure. Recovery releases the retired handle's FIFO before the USB reset
so that reopening cannot deliver a repeating stale transfer.

Pick the dongle by its serial, not by bus order, and give two attached dongles different serials first
(`rtl_eeprom -d <index> -s <serial>`), since otherwise identical dongles with the same manufacturer/product/serial
triple cannot be distinguished. Then:

1. Start dsd-neo on the spare dongle (`-i rtl:<index>:<freq>:...`, with `--iq-capture` to check the capture side too)
   and let it decode, then make the write.
2. About 5 s later the log shows `RTL-SDR: the receiver sent no samples for <ms> ms; resetting the USB device` (the
   silence it accrued, about 5000 ms). Once the reset and reopen finish, the log shows
   `RTL-SDR: the USB device was reset and reopened; the stream resumes`, the terminal shows the toast, and decoding
   resumes on the same channel. Any other dongle's stream carries on untouched;
   the reset re-reads the complete manufacturer/product/serial triple on the handle it resets through. A replay of the
   capture resets the decoder at the recorded gap.
3. Repeat the write before any sample arrives after the reset, or within 60 s of it: the session ends with the cause
   logged, as it does without recovery. A stall more than 60 s after a recovery that delivered samples recovers again.
4. Press `q` while the dongle is stalled: the session ends at once.

A build without libusb, or a dongle whose identity is not unique, logs `RTL-SDR: stall recovery is off for this
receiver: <reason>` at open, and the same write ends the session after 5 s (the behaviour before recovery). For
rtl_tcp, serve the spare dongle with `rtl_tcp -d <serial or index>`, point dsd-neo at it, and stop the server
mid-session (kill it to drop the connection, `SIGSTOP` it to stall the stream past `DSD_NEO_TCP_MAX_TIMEOUTS` receive
timeouts): while it is gone a menu input switch applies and a frequency change fails with `Failed: the rtl_tcp server
is not connected`; once it is back the server holds the session's last settings and the stream is aligned.

`IO_RTL_USB_SWAP` runs reset/reopen and effective-setting replay cases only with libusb; other builds verify the
ineligible-device paths. `IO_RTL_CONTROL_EDGES` covers unset-center refusal, test stream activity publication and
unsupported operations on narrow fake devices. `RUNTIME_STREAM_NOTICE_INIT_FAILURE` covers a failed notice lock
initialization. The benchmark harnesses also have bounded smoke checks: `dsd-neo_bench_rtl_consumer --check-stop`
and `dsd-neo_bench_soapy_ingest --check-exit` / `--check-report-math`.

### Android USB on the emulator (real dongle, optional)

The Android receiver paths (#782: the broker's connection per session, the reset at open, recovery through the app's
descriptor, detach and attach) run against stubs in CTest (`ANDROID_USB_BROKER_JVM`, `ANDROID_ENGINE_STOP_JVM`,
`IO_RTL_USB_FD_RECOVERY`, `IO_RTL_FD_HELD`). To see them with a real RTL-SDR, pass one through to an emulator on a
Linux host. This is a manual check, not part of CTest or CI.

1. Create an AVD from the API 36 `google_apis` x86_64 image. The arm64 APK runs there through the image's NDK
   translation, so the release or CI APK installs as it is.
2. Find the dongle's bus and address on the host (`lsusb`: `Bus <B> Device <A>`; QEMU needs write access to
   `/dev/bus/usb/<B>/<A>`), and boot the AVD with a QEMU monitor socket and the dongle on an xHCI controller:

   ```sh
   emulator -avd <avd> -writable-system -qemu \
     -monitor unix:<sock>,server,nowait \
     -device qemu-xhci,id=xhci \
     -device usb-host,bus=xhci.0,hostbus=<B>,hostaddr=<A>,id=rtl,guest-resets-all=on
   ```

   `guest-resets-all=on` is required: without it QEMU drops the guest's `USBDEVFS_RESET`, so the reset the app makes
   at open and in a stall recovery never reaches the dongle.
3. The image does not declare USB host support, so Android never offers the dongle to an app. Declare it once:
   `adb root`, `adb remount`, push a permissions file declaring the feature to `/system/etc/permissions/`, and
   reboot:

   ```xml
   <?xml version="1.0" encoding="utf-8"?>
   <permissions>
       <feature name="android.hardware.usb.host" />
   </permissions>
   ```

   saved as `android.hardware.usb.host.xml`, then
   `adb push android.hardware.usb.host.xml /system/etc/permissions/` and `adb reboot`.
4. Install the APK, allow the dongle when Android asks, and start a session. Settings → Diagnostics shows the steps:
   `usb: the session takes <device> (connection N)` for the first session after a connect, and `usb: reopening
   <device> for the new session` for each later one. An open that owes a reset (after a stall) logs `RTL-SDR: reset
   the USB device through descriptor N before opening it`, and the guest kernel log (`adb shell dmesg`) shows `reset
   high-speed USB device`.
5. Unplug and replug the dongle from the monitor socket: `device_del rtl`, then `device_add
   usb-host,bus=xhci.0,hostbus=<B>,hostaddr=<A>,id=rtl,guest-resets-all=on` with the dongle's current host address,
   which a reset can change (for example `printf 'device_del rtl\n' | socat - UNIX-CONNECT:<sock>`). Android sees a
   detach and an attach, as for a cable: the session ends as unplugged, Listen shows the unplug notice, and Reconnect
   starts it again.

An emulator under heavy host load can stall the passed-through dongle's stream by itself, which exercises the stall
recovery (`RTL-SDR: the receiver sent no samples for <ms> ms; resetting the USB device`); read such stalls as rig
conditions until the same build stalls on a phone.

### Android file browser on the emulator

DSD-neo's file browser (#830) runs against scripted hosts in CTest (`UI_QT_QML_FILE_BROWSER`, `UI_QT_ANDROID_HOST`,
`UI_QT_RESTART_CLOSER`, `ANDROID_FILE_BROWSER_JVM`). What only Android decides (which volumes it reports, when a drive
becomes readable, what a grant changes) is checked by hand on an emulator. This is a manual check, not part of CTest or
CI.

1. Use an AVD from the API 36 `google_apis` x86_64 image and the sideload APK (the arm64 APK runs there through the
   image's NDK translation). To make every pick open the browser, turn Android's picker off with
   `adb shell pm disable-user --user 0 com.google.android.documentsui` (back with `pm enable`), or turn on Settings ›
   Libraries › Choose files in DSD-neo.
2. The inbox needs no grant: `adb push FILE /storage/emulated/0/Android/data/io.github.arancormonk.dsdneo/files/Inbox/`.
   Device storage needs All files access:
   `adb shell appops set --uid io.github.arancormonk.dsdneo MANAGE_EXTERNAL_STORAGE allow`. The grant applies to the
   running app at once; taking it back (`default` or `deny`) closes the app, as Android does on a phone.
3. A USB drive. Android mounts a USB drive outside shared storage (an invisible volume at `/mnt/media_rw/<UUID>`,
   with no `/storage/<UUID>`), and an app can read it only if it started with All files access. The emulator has no
   USB drive of its own, so attach a disk image to a USB controller and declare it in the image's fstab. This changes
   the system image, so use an AVD made for it.
   - Make a small FAT32 image with a file on it (`sfdisk` and mtools):

     ```sh
     truncate -s 64M usb.img
     echo 'start=2048, type=c' | sfdisk -q usb.img
     mformat -i usb.img@@1M -F -v USBSTICK ::
     mcopy -i usb.img@@1M list.csv ::/list.csv
     ```

   - Boot with a writable system and the image on an xHCI controller. Give the image as a `-blockdev`: the
     `-drive if=none,...` form makes this emulator's QEMU exit.

     ```sh
     emulator -avd <avd> -writable-system -qemu \
       -device qemu-xhci,id=xhci \
       -blockdev driver=raw,node-name=stick,file.driver=file,file.filename=$PWD/usb.img \
       -device usb-storage,bus=xhci.0,drive=stick
     ```

   - Once per AVD, let vold manage USB disks: `adb root`, `adb remount` (reboot and repeat both if it asks), then
     `adb shell 'echo "/devices/*/usb* auto auto defaults voldmanaged=usb:auto" >> /vendor/etc/fstab.ranchu'` and
     `adb reboot`. Boot with the same `-qemu` arguments every time.
   - `adb shell sm list-volumes all` now lists a `public:<major>,<minor>` volume, mounted, with the image's UUID,
     and its row shows in the browser under the volume's description. With the grant given while DSD-neo runs, the
     row says DSD-neo can open the drive after it restarts; after Close DSD-neo and a new start, the new process has
     group 1077 (`external_storage`) on its `Groups:` line in `adb shell cat /proc/<pid>/status`, and the drive lists.
     `adb shell sm unmount <volume>` with the drive open goes back to the places with "The drive was removed.";
     `sm mount <volume>` brings it back. Android tells the app through its storage volume callback; no `MEDIA_*`
     broadcast is sent for either.

   Never stand in for a USB drive with `adb shell sm set-virtual-disk true`. That disk is an adoptable SD card
   mounted as shared storage at `/storage/<id>`: it opens right after the grant, with no restart, so it shows none of
   a USB drive's behavior.
4. Android 10. The arm64 APK does not run on the x86_64 API 29 image, which has no translation, so the app's
   Android 10 branches are covered by `ANDROID_FILE_BROWSER_JVM`, and the platform behavior they rely on is checked
   with a probe: a small Java app with the same storage entries in its manifest (`READ_EXTERNAL_STORAGE` and
   `requestLegacyExternalStorage`), built for the image with the SDK's `aapt2`, `javac`, `d8`, `zipalign` and
   `apksigner`, that lists and reads the same paths. On API 29, `adb install` exempts an app from the storage
   restriction, so legacy storage is on before any grant; before `pm grant <package>
   android.permission.READ_EXTERNAL_STORAGE`, device storage folders exist but cannot be listed, and after it they list
   and read in the same process, read-only.

## Continuous Integration

GitHub Actions runs tests and quality checks on pull requests, primary-branch
pushes, tags, schedules, and manual dispatches. Coverage varies by event:
cross-platform builds, sanitizer tests, static analysis, workflow linting,
secret scanning, OSV scanning, repository guardrails for secret redaction and
workflow source/download pinning, fuzz smoke tests, and install/package
validation run where their workflows declare those events. Dependency review is
PR-only, release tag validation is tag-only, and extended fuzzing is scheduled
or manually dispatched. The backend matrix builds and tests all five
SDR-backend combinations — `both`, `rtl_only`, `soapy_only`, `airspy_only` and
`neither` — on pull requests as well as pushes, so the radio-off build is proven
before a merge rather than after one.

### Job scheduling and change classification

GitHub schedules the jobs. The repository adds no limit of its own, so once a job's
dependencies are done it waits only for a runner within the account's limit (40
concurrent jobs on GitHub Pro, 5 of them macOS, by GitHub's
[published limits][ci-limits]), which the account's other repositories share.
In the build and check workflows, workflow-level concurrency cancels superseded runs of
the same workflow, event and PR/ref; a push and a manual dispatch do not cancel each
other. A tag release run in progress is not canceled by a later one.

A job-level concurrency group makes its jobs run one at a time across every branch
and PR, so only jobs that write the same published thing have one:

| Lock | Jobs |
|---|---|
| `release-publish` | the APK, AppImage, DMG and MSVC ZIP publishers, the nightly tag update |
| `aur-dsd-neo-git`, `aur-dsd-neo` | the updates of each AUR package |

Locks use `cancel-in-progress: false` and `queue: max`, so a waiting publisher is
not replaced by the next one; GitHub's [concurrency queues][ci-concurrency] hold
up to 100 pending jobs per group and cancel the rest. The job that creates a tag's
release takes no lock, because the publishers wait for that release while they hold
theirs. Builds can finish out of order, so the AUR release update never replaces a
newer version with an older one. A manual run on `main` that is still building when a
merge's own build has published can put the older nightly files back; the next merge
replaces them.

`tools/check_ci_concurrency.py`, run by `tools/workflow_lint.sh`, holds the table of
jobs and locks. It rejects any other job-level group, a `max-parallel` limit, a job
with write access to the repository's contents that is not in the table, and a YAML
layout it does not read. It does not recognize a step that publishes with a token of
its own. Until actionlint supports `queue`, the wrapper
suppresses only its unknown-queue diagnostic after this stricter check has passed.

[ci-limits]: https://docs.github.com/en/actions/reference/limits
[ci-concurrency]: https://docs.github.com/en/actions/how-tos/write-workflows/choose-when-workflows-run/control-workflow-concurrency#example-queueing-multiple-pending-runs

`ci-changes.yml` classifies a PR once per calling workflow before expensive jobs
are admitted. Standalone tools whose existing target sets are empty are skipped
before runner allocation. Native builds skip only known prose-only changes
(`docs/*.md` and the named root Markdown files in `tools/ci_changed_files.sh`);
unknown paths, fixtures, deletions/renames of sources, dependencies and CI inputs
retain native coverage. A failed classifier or missing output runs the checks.
Push/tag/scheduled/manual coverage is unchanged. CodeQL continues to run so its
separate required app check is always reported. Its results are filed under the language
alone (`category: /language:...`), so changing the job's matrix does not separate them
from main's earlier ones.

Required matrices always expand, because a job condition is evaluated before
matrix expansion and could otherwise omit the individual required check names.
Irrelevant matrix entries briefly acquire a runner and report success
without installing or building. Required standalone jobs retain their names and
report skipped only for proven irrelevant changes. No branch-protection or
ruleset changes are needed.

`ci-cancel-closed-pr.yml` releases obsolete PR work on close/merge. Its privileged
token only executes the cleanup program from the default branch. The program
snapshots paginated active runs, matches their source repository and PR metadata,
and rechecks the PR state before canceling. GitHub can clear run-to-PR
associations after merge; the fallback requires the source repository, branch
and PR lifetime to match, and retains runs if another PR on that source branch
is open. API errors are failures unless the run has already completed.

Scorecard starts on successful default-branch Linux push completion via
`workflow_run`, or on its existing schedule/manual trigger. Completion events
for a commit already superseded at dispatch are skipped; checkout and SARIF
attribution use the triggering commit. Waiting for Linux CI no longer occupies
a runner.

Native CTest jobs use two test workers per runner. The Kotlin JVM suites retain
their `android_kotlin_jvm` resource lock. This is separate from runner concurrency:
it shortens job occupancy without allocating another runner. Validate changes to
this setting with the full normal and sanitizer suites and check for shared
resources, memory pressure and timing-sensitive failures.

### Required platform checks

The full ctest suite also runs, as a required check on every pull request, on
each platform a release ships for:

| Check | Configuration | Covers |
|---|---|---|
| `backend-matrix (both, arm64)` | `dev-debug`, native arm64 runner | the aarch64 AppImage; unsigned `char`; the NEON SIMD paths |
| `android shape (arm64, headless, forced radio pipeline)` | the Android option set on arm64 | the Android ABI's instruction set (not Bionic) |
| `Linux • RelWithDebInfo • ctest (x86-64-v3, fast-math)` | `perf-bench` with `-march=x86-64-v3`, GCC | optimized, fast-math code generation like the shipped builds, with AVX2/FMA |
| `Linux • RelWithDebInfo • ctest (x86-64-v3, fast-math, clang)` | the same with Clang | the macOS release toolchain's fast-math code generation; with `-Werror`, `-Wnan-infinity-disabled` rejects `isnan()`/`isinf()` builtins and NaN/infinity constants in fast-math code. Clang can silently fold hand-written bit tests; only runtime tests fed NaN or infinity catch those dead guards (see "Fast-math and non-finite values" in `docs/code_map.md`) |
| `macOS • Debug • ctest (arm64)` | `dev-debug`, AppleClang, Homebrew libraries | the DMG's toolchain; libc++, ld64 and BSD libc (the DMG itself is built, mounted and run on every pull request by `build-portable-dmg` in `macos-pr`, with the `macos-arm64-release` preset, vcpkg and the release job's scripts in `tools/macos`) |
| `Windows • Debug • ctest (MSVC x64)` | `win-msvc-debug` with Ninja | the ZIP; MSVC, the debug CRT and 32-bit `long` |

On every pull request, `build-native-msvc` (`windows-pr`) makes the release's ZIP with the scripts `windows-ci` uses
(`tools/windows/build_release.ps1` and `package_release.ps1`), unpacks it and runs both programs from it: `dsd-neo.exe -h`,
and `dsd-neo-gui.exe --self-test`, which opens the window on the runner's desktop.

Beside them, `Linux • Debug • build (radio off, clang)` builds `dev-debug` with
every SDR backend off under the Arch toolchain's current Clang, with no ctest
run (`backend-matrix (neither)` runs the radio-off tests). It first checks that
both compilers are Clang, that the radio pipeline is off, and that the
project's compile options reject a write-only `static` global
(`-Wunused-but-set-global`), so a toolchain without that warning fails the job
instead of passing it. The image digest does not fix the Clang version: the
toolchain wrapper runs `pacman -Syu` on every run, so a new Clang release can
fail the job on an unrelated pull request. Fix its findings at their cause.

Tests that need GNU ld `--wrap` seams register only on Linux, and the `TOOLS_*`
script tests only where bash is (not Windows), so the macOS and Windows suites
are smaller than the Linux one; each job prints its registered test count before
running.

The Windows release scripts' tests run their scripts under pwsh many times, so a
busy runner could push one ctest entry past its limit. Their classes run as
several entries that `ctest -j` runs side by side: `TOOLS_SOAPY_RELEASE_SCRIPTS_1`
to `_4` (`tests/tools/test_soapy_module_packaging.py`) and
`TOOLS_STAGE_RUNTIME_DLLS_1` and `_2` (`tests/tools/test_stage_runtime_dlls.py`).
Each entry sets `DSD_NEO_TEST_SHARD=<i>/<n>`, and the module's `load_tests` hook
(`tests/tools/unittest_shards.py`) keeps that shard's tests: the ones its table
names, chosen from measured times, and a share of any test the table does not
name, so a new test runs in exactly one entry. A test in shard 1 checks that the
shards run every test of the class once. Without the variable the module runs
every test, as before. Their temp folders sit in the build tree, as every test's
does (see "Temporary files and directories"): off Windows, pwsh reads every folder
of a path it resolves from the root down, so under a system temp folder that holds
many thousand entries each resolution costs a full read of it, and a class ran
about ten times slower. Passing runs of `verify_release_tree.ps1` that only show a
tree passes steps 0-3 before or after a test's change use its `-SkipProgramRuns`
switch; `test_verify_release_tree`, every refusal and the release jobs run the
whole script.

The libairspy and librtlsdr transfer tests (`VENDORED_LIBAIRSPY_TRANSFERS`,
`VENDORED_LIBRTLSDR_TRANSFERS`, `VENDORED_LIBRTLSDR_ASYNC_ALLOC`) build the
Android app's patched copies on all three. The `backend-matrix (both, …)` legs
and the macOS job also build their `DESKTOP_*` twins against the pinned upstream
sources with the patches the AppImage and the DMG ship: they run
`tools/usb_dependency_patches.sh fetch-all <dir>` and configure with
`-DDSD_TEST_DESKTOP_USB_SOURCES=<dir>`, which works the same way locally.

The close's power-down and the R82xx register cache (librtlsdr patches 0008
and 0007, issue #979) are tested in `VENDORED_LIBRTLSDR_REAL_LIBUSB` and its
`DESKTOP_*` twins (Linux, as that suite is), against a modelled RTL2832U with a
tuner behind its I2C repeater (an R820T, or as a case asks an R828D, an R820T
or R828D with the RTL-SDR Blog V4L or V4 USB strings, an E4000, an FC0012, an
FC0013 or an FC2580; only the R82xx and the FC0012 are tuned). The power-down
cases run on the R820T, the R828D, the E4000, the Fitipower FC0012 and FC0013
and the FCI FC2580; the register cache cases on the R820T, and its input switch
cases on the R828D and the two Blog models. The case's control handler (`chip_control()`, installed
with `tb_set_control_handler()` before the open and removed after the case)
answers the tuner probe and the init's reads, keeps the tuner's registers,
`DEMOD_CTL` and the GPIO registers, refuses the enables, register writes and
power-off the case scripts without applying them (or lets the tuner take the
first values of a write and then cuts it short or refuses it, or applies a
refused enable as if only its status was lost), and counts I2C transfers
attempted with the repeater off and the writes that started at the failing
register. A failure the case wants during the open is armed with
`g_open_fail_reg` before `chip_open_as()`. The device is opened and
tuned through the public API, so the driver's cache and the model start in
step, and the result is what reached the model: no stream and no reader thread
(the backend's own device thread runs as in every case of the suite).
A hardware check needs a dongle and reads its registers back; the chip refuses
a write only after a real stream, which no host test produces.

The Android teardown's wait for the receiver (issue #979) has three kinds of
test. `ANDROID_TEARDOWN_RECEIVER` and `ANDROID_TEARDOWN_RECEIVER_NO_RADIO` build
`android/teardown_receiver.cpp` on any host: the wait runs on a scripted clock
that only its own sleeps and its ownership looks advance (a sleep by what was
asked plus the case's oversleep, a look by the case's look cost). Give a new
case an oversleep or an interval that does not divide the bound, or it cannot
tell a missing sleep cap from a correct one, and a look cost that crosses the
deadline, or it cannot tell a sleep sized from the clock read after the look
from one sized before it. The ownership test is built with and without `USE_RADIO`,
with the io layer's two descriptor queries stood in for so each backend holds a
descriptor alone. The JNI layer and `main()` compile only for Android, so their
wiring is read from the sources by `native_lifecycle_contract()` in
`tests/android/run_jvm_tests.py` (`ANDROID_ENGINE_STOP_JVM`): comments are
blanked first, and order is checked, so a moved or commented-out call fails.
What neither shows, the stage in the running app, takes an emulator with a
dongle passed through ("Android USB on the emulator" above).

Some tests drive an external tool: two `TOOLS_*` tests need ripgrep,
`TOOLS_GCC_FANALYZER` needs GNU GCC's analyzer under the name `gcc`,
`TOOLS_IWYU` needs git and Python, and the `ANDROID_*_JVM` tests need Java and
the Kotlin compiler. Without its tool such a test skips, and passes, on a
developer machine. Every CI job that runs the suite sets
`DSD_NEO_REQUIRE_TEST_TOOLS=1`, which turns that skip into a failure, and
installs what its runner image lacks: ripgrep everywhere, Homebrew's GCC as
`gcc` for the macOS test step, Java and Kotlin in the Clang container, and the
pinned Kotlin compiler (`KOTLIN_COMPILER_VERSION` and `KOTLIN_COMPILER_SHA256`
in `tools/ci-dependency-pins.env`) on the arm64 legs.

A job skipped by an `if:` still reports its check, as a success. A required job
that only runs on pull requests therefore lives in a workflow that only pull
requests start (`windows-pr`, `macos-pr`, `linux-appimage-pr`, `guardrails-pr`),
with no event condition. In a workflow that a push or a dispatch can also start, a skipped run
on a pull request's head commit could stand in for the real one.

The Windows Debug job's vcpkg dependencies come from a binary cache that pull
requests only read. A change to the dependency set (`vcpkg.json`, the overlay
ports or the baseline) builds them from source on every pull-request run until
the push-side twin has run once: `Windows • Debug • ctest (MSVC x64, cache
seed)` in `windows-ctest-seed`. Dispatch `windows-ctest-seed` on the branch to
seed it.

To run the Windows suite locally, configure and build the `win-msvc-debug`
preset (from Visual Studio or a Developer PowerShell) and run
`ctest --preset win-msvc-debug`; the test preset puts the vcpkg
debug DLLs on `PATH`. A Debug-CRT assertion or `abort()` in a test is reported on
stderr rather than in a dialog (`tests/test_support/win_crt_report.c`).

## Decode-Quality A/B on Real Captures

The `iq-decode` suite answers whether a change still decodes; it does not answer
whether it decodes *as well*. Symbol-timing, slicer and demodulator changes need
the second question answered, and one replay cannot answer it. Replay is
repeatable (issue #572, see
[Replay determinism](#replay-determinism-issue-572)), so a capture replayed
again decodes exactly as before, but that is one draw: which frames a capture
yields depends on where the decoder's state stands when each transmission
arrives, the sync hunt's above all, and a change that moves the front end's
timing by a few samples can move that draw by more than the effect being looked
for. Measure on real captures, more than one where you can, and on several
realizations of each: copies with every event shifted by a fraction of a
symbol, which `tools/replay_ab.sh` makes, one per repeat.

`tools/replay_ab.sh` replays one I/Q capture through two or more builds and
`tools/replay_ab_report.py` reports the result:

```sh
cmake --build --preset dev-debug -j --target dsd-neo
cp build/dev-debug/apps/dsd-cli/dsd-neo /tmp/dsd-neo.after   # and one for 'before'

tools/replay_ab.sh --capture ~/captures/nxdn.json --mode -fi \
    --out /tmp/ab /tmp/dsd-neo.before /tmp/dsd-neo.after
tools/replay_ab_report.py /tmp/ab/summary.tsv
```

For a declared channel mode, build `dsd-neo_test_scan_mode_replay` and pass it as the comparison binary.
This test-only host parses the real `-C` map, prepares and enters row zero through the production scoped-mode
API, and asserts the override before starting the real engine. It leaves scanner retuning disabled because the
I/Q replay API rejects live retunes. For example, compare native `-fi` with a map whose first row declares
`nxdn48`, using `--mode "-fi -Z -C /path/to/map.csv"` for both binaries. The baseline ignores the optional mode
column. `DECODE_IQ_SCAN_*` additionally tests overrides from global presets that exclude the declared class.

Reading it:

- **Errors per decoded voice frame**, never the raw error total. A build that
  loses sync decodes fewer frames and accrues fewer errors without being better,
  so watch the `voice` column alongside the error rate.
- **What `voice` counts.** Lines that label a frame `Voice`, and ProVoice frames,
  which print `VOICE` after their sync (trunked `PV`, or conventional `PV_C` with
  its addresses in between) and carry four IMBE voice frames each.
  Startup `NOTICE:` lines are left out: the ProVoice and EDACS presets print two
  that mention voice, and before issue #588 they were the whole count for a
  ProVoice run, so its errors were divided by 2 rather than by its frames.
  D-STAR prints nothing labelled `Voice`, so its unit is the superframe: each
  `Sync: ±DSTAR VOICE` or `Sync: ±DSTAR HEADER` line opens one of 21 AMBE voice
  frames. Before issue #599 a D-STAR run counted none, and the report dropped it.
  The log is read as text whatever bytes it holds: a D-STAR header decoded from
  noise prints its callsigns raw, and a UTF-8 `grep` then takes the log for a
  binary file and stops printing lines at the first of them.
- **TETRA runs** (`--metric tetra --tetra-wanted MCC/MNC/CC`, with `-fT -Z` in `--mode`) score the decode itself,
  since voice-frame errors say nothing about a receive chain judged by the bursts it recovers. The wanted identity is
  required and fixed for every build in a comparison (`228/8889/0x01` or `228/8889/1`); `summary.tsv` appends
  `wanted_bsch other_bsch unknown_bsch tch_ok tch_bad aach_fec first_wanted_s completed samples wanted` after `shift`,
  and the report (`--metric tetra`, chosen automatically for such a summary) pairs each per repeat.
  - `wanted_bsch` counts CRC-gated `[TETRA BSCH]` identity lines equal to the wanted one, `other_bsch` those of another
    well-formed identity, `unknown_bsch` the `MCC=` lines that do not parse. Nothing is promoted by frequency: a
    capture another network dominates reads as `wanted_bsch` 0 beside a large `other_bsch`, and the report notes it.
  - `tch_ok` is accepted speech: `[TETRA TCH/FS]` with `dec_bits=274`, `crc=ok` and `mismatches` at most 28
    (`TETRA_TCH_MAX_MISMATCH`). Every other TCH/FS line is `tch_bad`. `aach_fec` counts bursts whose AACH FEC decoded
    (`AACH a/b/c]`, not `AACH ?]`).
  - `completed` is 1 when the replay printed `IQ replay: end of capture after <N> samples`, matched wherever it sits in
    a line (it may follow other text under `--iq-loop`), and `samples` is N. A run without it stopped early or lost its
    reader. The report leaves such a run, and one that exited non-zero, out of every column and names it, while a
    complete run that decoded nothing keeps its zero row. The exit status is 1 when a build completed no run.
  - A build from before replay printed that notice (`origin/main` before the TETRA receive chain, for one) completes
    no run by that rule, and the report fails with a hint. Name it with `tools/replay_ab_report.py --no-end-notice
    <build>` (its name in the summary, once per such build) and its runs are judged by their exit status alone; the
    report notes that for it, since an early stop that still exits zero then counts as complete. The flag is refused
    for a build that printed the notice in any run, and every build not named still needs the notice, so the new
    build's incomplete runs are still caught.
  - `first_wanted_s` is the time of the first wanted BSCH from the capture's start. It reads the decode clock's
    `HH:MM:SS` stamp of the line that printed the BSCH, less the capture's start time as the replay anchored its clock
    (`capture_started_utc`, a WAV's start time, a WAV-backed sidecar's included, else 2000-01-01T00:00:00Z) in the same local time zone, so the
    resolution is one second, and the capture is taken to start and end within one day and one UTC offset. It is not
    measured from the first decoded line. A wanted BSCH printed before the log's first stamp has no time and is passed
    over; the column reads `NA` when no wanted BSCH has one.
  - `--capture` takes a WAV as well as a sidecar JSON. A WAV has no events to shift, so every repeat replays it as
    recorded, one realization, and the run warns as for a capture with no events. A sidecar whose `data_file` is a
    WAV counts as that WAV: replay reads the WAV's header and name and ignores the sidecar's other fields, its
    `capture_started_utc` and events included, so `first_wanted_s` takes the start time `--iq-info` gives for the
    sidecar (the WAV's) and the run is one realization. Any other sidecar is unchanged. Put the centre frequency and
    the capture time in a WAV's name (`..._NNNHz.wav`) when it carries no `auxi` chunk; replay reads them from there.
  - A control against a copy of the baseline reads `+0.00 +/- 0.00` in every column. Compare captures, not repeats:
    each capture, and each of its frequency-shifted copies, is one realization.
- **Soft-decision error counts are not a quality score on their own.** mbelib's
  soft Golay reports how many data bits of the codeword it chose differ from the
  hard decisions, so a soft decode that lands on the right codeword where the
  hard one did not can report as many corrections, or more. For a change between
  hard and soft decoding (issues #588 and #599), compare the builds' `-Z` IMBE or
  AMBE payloads against a reference decode as well.
- **Paired per repeat.** Builds run round-robin with the order rotated each
  repeat, every build replays the same realization of the capture in a repeat,
  and the report compares within a repeat. Before issue #572 a fixed order
  credited the better slot to whichever build held it; with repeatable replay
  the order changes nothing unless determinism has regressed.
- **Each repeat is its own realization.** Replay is deterministic, so repeats of
  a capture as recorded are all one draw of it, and an interval paired over them
  claims a precision the capture does not have
  ([Replay determinism](#replay-determinism-issue-572) measures how much).
  Repeat r therefore replays `<out>/realizations/r<r>.json`, a copy of the
  sidecar whose `data_file` is the original data's path, made absolute the way
  replay resolves it (the sidecar's directory as given, with no `..`
  collapsed), and whose every event `byte_offset` is
  s_r = floor((r-1) P / reps) + (r-1) input samples later, held to the bytes
  replay reads, where P = round(sample rate / 2400) is one 2400-baud symbol:
  640 samples at 1.536 Msps, 20 at 48 kHz. Those bytes are `data_bytes`, or
  the data file's size when that is smaller or `data_bytes` is 0, rounded down
  to whole samples, as replay computes them. Repeat 1 is the capture as
  recorded; a sidecar with an event past those bytes, which replay refuses,
  stops the run before it replays anything.
  A later shift that lands on a whole multiple of the front end's total
  decimation D (`sample_rate_hz` over `demod_rate_hz`, else `base_decimation`
  x `post_downsample`) moves up one sample, so no repeat after the first hands
  every dwell the recorded output samples, only later; at 1.536 Msps,
  `--reps 24` would otherwise shift its 23rd repeat by 608 samples, 19 x 32.
  With `--reps 1` only repeat 1 runs, unshifted, and the header says so. Only
  cu8 and cf32 captures (2 and 8 bytes a sample) can be shifted; any other
  `sample_format` stops the run before it replays anything. Each progress line
  prints its repeat's `shift=`, `summary.tsv` records it in its last column,
  `shift`, and the report's first line counts the realizations. More repeats
  buy more realizations again: the default `--reps 12` is a floor for a result,
  and the measurements in [Replay determinism](#replay-determinism-issue-572)
  took 16 and 32.
- **A capture with no events** has nothing to shift. `replay_ab.sh` warns once
  (`the capture has no events: every repeat replays the same realization;
  compare it across captures`), replays every repeat as recorded and says so in
  its header, and the report notes that every repeat replayed one realization.
  Such a capture is one draw however many repeats it gets, so compare builds
  across captures.
- **Repeats that share an event schedule.** Events held at the end of the
  bytes replay reads stop moving, and two shifts can coincide, so two repeats
  can put every event in the same place. A repeat whose events land where an
  earlier repeat's did replays the same realization: its progress lines say
  `(same realization as rN)`, and `summary.tsv` records repeat N's shift, so
  the report counts the realization once. When every event sits at the end,
  every repeat is one realization, and the run warns once as for a capture with
  no events (`every event sits at the end of the bytes replay reads, where no
  shift moves it: every repeat replays the same realization; compare it across
  captures`). When only some repeats collapse, it prints one notice
  (`N of M repeats replay the same event schedule as an earlier repeat ..., so
  the run has K distinct realizations`), and the report notes that a
  realization several repeats replayed counts more than once in its interval.
- **`--no-realizations`** replays every repeat as recorded on purpose: the
  determinism control, in which each build's repeats must decode alike (an `sd`
  of 0) as well as pair to `+0.00 +/- 0.00`.
- **Run the baseline against itself first**, as a copy under another name
  (replay_ab.sh refuses two builds with the same basename). Replay is
  deterministic and both copies replay the same realization in a repeat, so
  that control must read `+0.00 +/- 0.00` in every column, with no differing
  repeat; any spread is a determinism regression to fix before anything is
  measured. Before issue #572 the control measured a noise floor instead, about
  0.1 errors per voice frame over 12 repeats on the captures behind issue #444.
- Leave `-T` and `-Y` out of `--mode`: those replays are outside the
  determinism guarantee. Otherwise load on the machine no longer changes what a
  replay decodes, and `--rate realtime`, the default, decodes what `fast` does,
  in the capture's own time.
- **Judge an acquisition change across draws.** Under `-fa`, which calls a
  capture yields depends on the hunt's phase when each arrives, so a change that
  moves the hunt's timeline or the front end's latency by a few samples can win
  or lose a call on one capture with nothing decoding better or worse. The
  realizations are such draws; replay several captures as well, and compare a
  pinned mode (`-fi`, `-f1`) beside `-fa`.
  [Replay determinism](#replay-determinism-issue-572) has a worked case.

- **When the frame count moves, match payloads before calling it quality.**
  Paying off the matched filter's group delay at every switch took errors per
  voice frame from 3.63 to 2.34 on `fiNXDN` (12 repeats, 12/12), with total
  errors down 41% and 9% fewer voice frames a run. That ratio alone does not say
  which frames changed. Matching the AMBE payloads in `-Z` logs of the two
  builds did: every subframe both builds decoded carried the same errors, and
  the errors that went away sat in frames only `main` produced -- the first
  frame after each switch-on, read from rewound samples, at four errors per
  subframe against under one for the rest. The frame count fell because those
  frames were never real decodes. Report both numbers, and say where the
  difference sits. The same run is the one quoted in PR #454, so the two do not
  drift apart.

- **A unit test cannot see a call-order bug in its caller.** The first cut of
  that seam recorded the sample in hand before priming from the history and then
  fed it again, so every switch-on read one sample twice for a window; the
  filter test passed because it primed in the right order itself. The property
  has to be checked where the order is decided, which is why
  `SYMBOL_MATCHED_FILTER_SEAM` drives `getSymbol()` rather than the filter
  module.

Issue #444 is the worked example, and the comment above `symbol_adjust_timing_nxdn()`
in `src/dsp/dsd_symbol.c` records what it ruled out. A closed timing loop was
built and measured against that slip as part of the same issue and is not in the
tree: on `fiNXDN` it was worth about 0.18 errors per voice frame, but the anchor
it measures its phase against had to differ per protocol to work at all -- the
window centroid for NXDN48, the span edge for DMR, each breaking the other -- so
it replaced one fragile constant with two.

### P25 CQPSK sync and timing A/B

Changes to P25 CQPSK sync acceptance, the NID rules or the CQPSK timing loop (the simulcast work: tolerant sync on
Phase 1 and 2, the NID NAC-change rule, the post-lock timing gain, reliabilities by slicer) are judged on paired
replays of the same realizations, baseline and change, with each part alone and all together where they can be
separated, so every effect is attributable. The voice metric above is one column; the rest are counted from the
logs `replay_ab.sh` keeps in `--out` (`<build>__r<repeat>.log`). The captures that work was measured on are not in the
repository: "site A" and "site B" in `docs/code_map.md` are off-air recordings of two Harris CQPSK simulcast systems.

- **Phase 1**: CRC-passed TSBKs and MBTs; LDUs, IMBE frames, and intervals with an LDU missing.
- **Phase 2**: MAC PDUs that passed their CRC, 4V and 2V bursts, AMBE frames, R-S and DUID errors.
- **False events**: frames naming another NAC, voice DUIDs on a control channel, HDU or encryption headers outside a
  call, and changes of identity or NAC. Removing garbage frames is a gain; a raw count that rises with frames failing
  these checks is a loss.
- **Acquisition latency** after a retune, on a rig replay with `-T` (outside the determinism guarantee, so judged over
  several runs).
- **Payload agreement**: align the frames both builds decode by position and compare them bit for bit, and list every
  frame only one build decodes as FEC-clean, corrected or failed, so a gain is shown to be real frames.
- **Controls**: the baseline against a copy of itself reads zero difference in every metric.

Inputs: full captures as realizations (not dwells cut out of them) under `-f1 -mq`, Auto (`-fa`, unlocked, so the
modulation vote and the Phase 1 chain comparison run) and `-f2 -m2 -X <WACN SYS NAC>`; other P25 captures, the
committed CQPSK fixtures, a C4FM capture, and DMR, NXDN and TETRA fixtures, which the P25 changes must leave as they
were. Stress: the same captures with seeded noise at two levels, resampled by +/-100 ppm, at 24 and 72 kHz rate
plans, with an inserted fade, and P25 followed by noise, data or DMR/NXDN under `-fa` (the anchor's false-sync guard,
`p25p1_cqpsk_cc_then_noise` above). A change that loses frames on some realizations while gaining on average is
reported with both numbers.

### Analog A/B

Analog DSP changes (channel width, AM demodulation, de-emphasis, tone detection) are judged the same way, on the real
excerpts in `tests/fixtures/iq` and on any longer real capture, with `--metric analog`. The builds are analog replay
hosts rather than `dsd-neo`, and `summary.tsv` gains the analog columns: `tone_snr_db`, `inband_db`, `clip`,
`audible_ms`, `first_audible_ms`, `rms_dbfs`, the first probe given as `probe_hz`, `probe_dbfs` and `probe_dbc`, `tone`,
`tone_lock_ms` and `tone_lock_pct`, then the run's exit status `rc` and `off_path`, 1 when the host warned that the
front end delivered CQPSK symbols instead of monitor samples, and last the repeat's `shift`, as in a digital run.
`probe_dbc` needs `--analog-expect-tone-hz`, so on a real capture, which has no test tone, it is `NA` and `probe_dbfs`
is the probe's level. The report pairs each column per repeat, pairs probe levels only between builds that probed the
same frequency (a wrapper that puts its own `--analog-probe-hz` first changes which probe comes first), and gives the
tone label each build settled on. A repeat that exited non-zero or ran off the monitor path is left out of every column
and counted in a per-build warning, even though the host prints its metrics before it exits: it measured a crash, a
timeout or the modulation auto-switch, not the build. So give the host no `--analog-*` bounds in `--mode`, since a
missed bound exits 1. Its `n` column counts the repeats in which a build measured that column. The paired interval needs
at least two paired repeats and reads `n/a` with one (`--reps 1`, or every other repeat left out), in the digital report
too, since one pair says nothing about the spread. A build missing a column that another build measured gets an explicit
`NA` row, and a build with no usable repeat (it crashed, timed out, left the monitor path, or is not an analog replay
host) makes the report warn and exit 1, rather than leave the other builds' rows looking like a clean result.
`tests/tools/test_replay_ab_report.py` (stdlib only) covers the per-repeat pairing, the A-vs-A control, probe frequency
keying, the coverage reporting, crashed and off-path repeats, the single-pair interval, the received-tone columns, the
duplicate-name refusal and the realizations: the shifted copies, their hold at the bytes replay reads (with `data_bytes`
0 or past the data file too), the cf32 stride, the shift moved off a multiple of the decimation, `data_file` made
absolute as replay resolves it (also under a symlinked directory) or kept when already absolute, paths with spaces,
`--reps 1`, the no-events warning, repeats whose events collapse onto one schedule (all of them or some),
`--no-realizations`, an unknown `sample_format` and the report's reading of `shift`. CTest runs it as four tests:
`TOOLS_REPLAY_AB_REPORT` scores canned summaries and runs wherever Python does, and `TOOLS_REPLAY_AB_ANALOG_METRIC`,
`TOOLS_REPLAY_AB_DIGITAL_METRIC` and `TOOLS_REPLAY_AB_REALIZATIONS` drive the real `replay_ab.sh` with fake hosts, so
they are registered only outside Windows where bash and coreutils `timeout` are found.

`tone`, `tone_lock_ms` and `tone_lock_pct` come from the host's `ANALOG METRIC:` line, which reads them from the
decoder's received-tone publication (`dsd_state::analog_rx`) after every block the monitor delivers; a host built
before a field existed reads `NA` for it. The host defines the fields and replay_ab.sh and the report pair them; the
CTCSS detector (#522) fills them for CTCSS, the DCS detector (#523) adds its label, and a detector that needs another
statistic adds its own field and column. The contract (also in the file comment of `tests/engine/analog_replay.c`),
which matters because replay_ab.sh splits the line on spaces:

- `tone=<label>`: the received tone or code with no whitespace, `151.4` (Hz, one decimal) for CTCSS, and for DCS both
  spellings of the code's signal, canonical first, joined by a slash, such as `D023N/D047I`: the log's
  `DCS D023N / D047I` as one token, since a receiver cannot tell the two apart (see
  [Tone and code labels](#tone-and-code-labels)); `NA` when none was confirmed. When the label changes during a run, the
  last one confirmed.
- `tone_lock_ms=<ms>`: stream time of the first confirmed lock, on the same clock as `first_audible_ms`: the end of
  the block after which the publication first read locked, with two decimals; `NA` when nothing locked.
- `tone_lock_pct=<pct>`: the share of the delivered audio (`captured_ms`) in blocks after which the publication read
  locked, 0 to 100 with two decimals: `0.00` when nothing locked, `NA` when no audio came out. On a capture whose tone
  is continuous it says how steadily the tone was held; on one with no tone it is the false-lock share and should read
  `0.00`.

replay_ab.sh names each build by its basename and refuses two with the same one, so copy each tree's host to its own
name. Per-variant flags or settings within one build go in a wrapper script per variant; its name is the variant's
name. The example compares main with a branch and, on the branch, the land-mobile de-emphasis (`DSD_NEO_DEEMPH=nfm`)
with the default. A channel-width variant is the same kind of wrapper passing `--nfm-bandwidth-hz`
(`printf '#!/bin/sh\nexec /tmp/ab/analog_replay.branch --nfm-bandwidth-hz 12500 "$@"\n' > /tmp/ab/nfm_12k5`), or
`--am-bandwidth-hz` under `-fM`; a fixed-gain variant passes `-n 50`, since the default gain is the AGC (issue #518),
which brings every block's peaks to the same level and so hides level differences between builds. AM has no main-branch
baseline before #524: its variants are paired against the branch's default width, and the FM monitor cases (`-fA` on
the NFM excerpts and on `am_airband_real`) are paired against main to show them unchanged. A design constant with no
runtime setting, such as the AM carrier time constant (`DSD_AM_CARRIER_TAU_MS`), is varied with temporary builds that
change only that constant, paired against the default build; revert the constant afterwards and check the rebuilt
default host is byte-identical to the one measured.

```sh
mkdir -p /tmp/ab
cmake --build --preset dev-debug -j --target dsd-neo_test_analog_replay
cp build/dev-debug/tests/dsd-neo_test_analog_replay /tmp/ab/analog_replay.branch   # and analog_replay.main
printf '#!/bin/sh\nDSD_NEO_DEEMPH=nfm exec /tmp/ab/analog_replay.branch "$@"\n' > /tmp/ab/deemph_nfm
chmod +x /tmp/ab/deemph_nfm

tools/replay_ab.sh --metric analog --capture tests/fixtures/iq/nfm_ctcss_real.iq.json \
    --mode "-fA -v 0 --analog-probe-hz 12500" --reps 3 --out /tmp/ab/ctcss \
    /tmp/ab/analog_replay.main /tmp/ab/analog_replay.branch /tmp/ab/deemph_nfm
tools/replay_ab_report.py /tmp/ab/ctcss/summary.tsv --baseline analog_replay.main
```

`-v 0` takes the monitor's voice filters out of the measurement (see
[Analog monitor audio checks](#analog-monitor-audio-checks)); leave it out when the question is what a listener gets.
The 12.5 kHz probe there reads the neighbour channel's leakage as `probe_dbfs`, over about 75 Hz around 12.5 kHz in
each 20 ms block, no finer.
Run the control first, one host against a copy of itself. I/Q replay is deterministic (issue #572), so the control must
read `+0.00 +/- 0.00` with no differing repeats, as the digital one must: 12 realtime repeats on `nfm_ctcss_real` and on
`nfm_tone_synth` did, for every column. The analog excerpts in `tests/fixtures/iq` have no events, so `replay_ab.sh`
warns and replays each as recorded in every repeat: there two or three repeats show the control (hence `--reps 3` above)
and more add nothing, and a difference between builds is one draw of each excerpt, to be compared across the excerpts. A
longer capture with events gets a realization per repeat, as a digital one does. A run whose log carries the host's
CQPSK-symbols warning left the monitor path: a build from before the analog family stood the modulation auto-switch down
does that on `am_airband_real` (see the `am_airband_real` note under
[Full-chain modulation decode tests](#full-chain-modulation-decode-tests)), and such a run measures the auto-switch, not
the change, and on a build from before issue #572 is not deterministic either; the report leaves it out as `off_path`
and warns, and a build with no other repeats fails the report. A difference that shows up in a control is a determinism
regression in the build or the harness, not the change's. Attach the report to the pull request with the capture, flags
and repeat count.

### Analog listen-test sign-off

Measured metrics do not replace listening. Before an analog DSP change merges, a maintainer listens to the paired
builds on the real excerpts, at `--iq-replay-rate realtime` with audio output on, and records the result in the pull
request:

- [ ] NFM at the default width and at 12.5 and 25 kHz on `nfm_ctcss_real`, `nfm_squelch_real_a` and
  `nfm_squelch_real_b`: speech intelligible, no new distortion, hiss or clicks; the neighbour channel of
  `nfm_ctcss_real` audible only at the widest setting (#525).
- [ ] AM on `am_airband_real` at several widths and with the AGC: speech intelligible, level steady across the
  excerpt, no pumping or clipping (#524).
- [ ] DCS on the air (#523), against a radio or repeater with a published DPL: a radio set to D023N reads
  `DCS D023N / D047I`, one set to D023I reads `DCS D047N / D023I`, and the turn-off code ends the lock (the N polarity
  and the bit order, which the synthetic fixtures cannot check).
- [ ] Tone filtering: allowed traffic opens within the detection window, rejected and untoned traffic stays silent,
  and nothing leaks at the start of a rejected transmission (#527).
- [ ] Level and AGC (#518), with the defaults (`-n 0`, `-v 0x1`): NFM, AM and digital voice at matching loudness in a
  mixed scan; no pumping in pauses (hiss does not swell between words); a squelch tail or key-up noise does not leave
  the next transmission quiet; AM static does not duck the speech after it for seconds; a 151.4 Hz CTCSS tone is
  inaudible; and the `-8` source monitor under digital decoding plays without clipping.
- [ ] The A/B report agrees with what was heard; where it does not, say which one the pull request relies on.

## Regression Test Requirement

At least 50% of bugs fixed in the last six months should include regression
tests. A pull request that fixes a bug should add a regression test unless:

- the behavior cannot be reproduced reliably in automation
- the fix is entirely documentation or packaging metadata
- a better guardrail exists, such as a static-analysis rule or workflow check

When no regression test is added for a bug fix, the pull request must explain
why.

## Major Functionality Test Requirement

Major new functionality must add or update automated tests. Major functionality
includes:

- public API or CLI changes
- protocol, FEC, crypto, or DSP behavior changes
- external file, network, radio, or capture input handling changes
- dependency changes that affect compiled code
- security-sensitive workflow or release changes
- installation and packaging behavior changes

## Coverage

Coverage can be generated with:

```sh
tools/coverage.sh
```

Do not claim a numeric coverage percentage without a current coverage artifact.
Vendored code under `src/third_party/` is excluded from project-owned coverage
accounting.

## Dynamic Analysis

For memory-safety-sensitive C/C++ changes, run sanitizer tests:

```sh
cmake --preset asan-ubsan-debug
cmake --build --preset asan-ubsan-debug -j
ctest --preset asan-ubsan-debug --output-on-failure
```

Threading-sensitive changes can use the separate TSan preset:

```sh
cmake --preset tsan-debug
cmake --build --preset tsan-debug -j
ctest --preset tsan-debug --output-on-failure
```

Fuzz-facing changes should run bounded libFuzzer smoke passes:

```sh
tools/fuzz_smoke.sh
```

Scoped scanning options are covered by `RUNTIME_SCAN_OPTIONS` and `CORE_SCAN_PROFILE`, plus conventional/trunk tune
boundary regressions (option-only rows, policy edits beneath a staged tune, keyring changes in the tune window, a
failed key preparation mid-rotation, per-target voice-gate intervals), CLI conflict/off-switch checks, and terminal
loaded-key/redaction tests. The production MBE
regression exercises clear and Motorola BP frames on both slots, with normal signalling and explicit forcing.
`CORE_SCAN_PROFILE` tests actual group-store ownership; scanner hosts that stub group policy use `scan_group_stubs.c`.
