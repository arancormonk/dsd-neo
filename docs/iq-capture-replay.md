# IQ Capture And Replay

This guide covers `dsd-neo` RF/baseband I/Q capture and replay, and raw I/Q that another program streams over the
network (see [Raw I/Q Over The Network](#raw-iq-over-the-network)).

Capture writes a raw I/Q data file plus a metadata sidecar. Replay reads that metadata/data pair, a two-channel WAV
I/Q recording made by other SDR software, or a WAV recording of a receiver's IF output (see
[A Receiver's IF Output](#a-receivers-if-output)), and feeds the same RTL demodulation path used by
live radio input.

## Quick Commands

```bash
dsd-neo -i rtl:0:851.375M:22:0:48:0:2 --iq-capture p25-control.iq --frontend terminal
dsd-neo --iq-info p25-control.iq.json
dsd-neo --iq-replay p25-control.iq.json -f1 --frontend terminal
dsd-neo --iq-info SDRSharp_20261015_123456Z_426700000Hz_IQ.wav
dsd-neo -fT --iq-replay SDRSharp_20261015_123456Z_426700000Hz_IQ.wav
```

## CLI Flags

- `--iq-capture <path>`: enable I/Q capture.
- `--iq-capture-format <cu8|cf32|auto>`: requested capture format (default `cu8`). `auto` takes the active backend's
  format (`cu8` on RTL USB and RTL-TCP, `cf32` on Airspy and SoapySDR), and the sidecar records it.
- `--iq-capture-max-mb <n>`: size limit in MiB (`0` means unlimited). Decode continues after capture writer stops.
- `--iq-replay <path>`: replay a capture file pair, or a two-channel WAV I/Q recording (see
  [Replaying WAV I/Q Recordings From Other SDR Software](#replaying-wav-iq-recordings-from-other-sdr-software)).
- `--iq-replay-if`: the WAV given to `--iq-replay` (or `--iq-info`) is a receiver's real IF output, one or two
  channels, not I/Q. `--if-hz <Hz>` (default 12000), `--if-spectrum <upright|inverted>` (default `upright`) and
  `--if-channel <mix|left|right>` (default `mix`) say how to read it; see
  [A Receiver's IF Output](#a-receivers-if-output).
- `--iq-replay-freq <frequency>`: the WAV recording's centre (for an IF recording, the frequency the receiver was tuned
  to), in MHz or with a unit (`851.0125`, `851012500Hz`); `0` means unknown. It wins over the `auxi` chunk and the
  file name. A dsd-neo capture with a sidecar records its own centre and refuses it.
- `--iq-replay-rate <fast|realtime>`: replay pacing mode (default `fast`).
- `--iq-loop`: loop replay at EOF.
  Without it, a replay ends once the decoder has read everything the capture delivered. A capture that cannot be read to
  its end (an I/O error partway, or a data file cut short while it replays, which ends before the bytes measured when
  the replay opened it) ends the same way after the samples already read, logs the error, and makes `dsd-neo` exit
  with status 1.
- `--iq-info <path>`: print metadata/size/alignment summary and exit. For a WAV recording it describes the header
  instead.

Path handling:

- If the supplied capture path ends in `.json`, it is treated as metadata path and data path becomes the same name
  without `.json`.
- Otherwise the supplied capture path is the data path, and metadata path becomes `<data path>.json`.
- If the final component of that data path carries no extension, `.iq` is added first: `--iq-capture mycap` writes
  `mycap.iq` and `mycap.iq.json`. A dot in a directory name does not count as an extension, and a leading dot belongs
  to the name (`.hidden` gains `.iq`). The suffix is always `.iq` regardless of `--iq-capture-format`; the sample
  format is recorded in the sidecar.
- `--iq-replay` and `--iq-info` accept the metadata path, the data path, or the bare name given to `--iq-capture`.
  A bare name resolves `<name>.json` first and then `<name>.iq.json`, so captures written before `.iq` was added
  still replay.
- These are operator-selected local paths, including absolute paths and paths outside the working directory.
  They are opened read-only with the current process's permissions; the CLI does not confine them to a capture
  directory. The reader requires regular files and rejects final symlinks/reparse points where supported.
- The `.json` suffix is matched case-insensitively, so `mycap.iq.JSON` is recognised as a sidecar on Windows.
- A path that does not end in `.json` is read as a WAV recording first: a file that starts with a RIFF, RF64 or BW64
  WAVE header replays as one, whatever its extension, and no sidecar is needed. A sidecar beside it (`<path>.json` or
  `<path>.iq.json`) is ignored, with a warning that names it: `IQ replay: 'tetra.wav' is a WAV file: its header gives
  the format and rate (2-channel PCM 24-bit, 48254 Hz), so the sidecar 'tetra.wav.json' is ignored`.
- A sidecar whose `data_file` names a WAV recording is read for that name only: the WAV replays from its own header,
  however wrong the sidecar's other fields are, with the same warning.
- A `.wav` path that holds no WAV header and has no sidecar is refused: `'x.wav' is not a WAV file (no RIFF, RF64 or
  BW64 WAVE header) and has no sidecar (tried 'x.wav.json' and 'x.wav.iq.json')`. A big-endian RIFX file is refused
  too.
- A path that cannot be opened, and has no sidecar to name a capture through, is refused with the reason: a missing
  file (`cannot open 'x.wav': No such file or directory, and it has no sidecar (tried ...)`), a symbolic link (`'x.wav'
  is a symbolic link, or a path the system would not follow; replay opens regular files only`), a directory or other
  non-regular file, or the system's error (`Permission denied`). A sidecar's `data_file` that is a symbolic link or
  cannot be opened is refused the same way; one that is missing leaves the sidecar readable for `--iq-info`, and the
  replay reports the missing file. A read of a file's first bytes that fails is reported as `failed to read`; a file
  shorter than a WAV header is read as not a WAV.

## Format Notes

Metadata is JSON with `format: "dsd-neo-iq"`.

- `version: 1` identifies historical single-segment captures with no replay event timeline.
- `version: 2` is used when the capture contains a replay event timeline.

The writer records:

- sample format (`cu8` or `cf32`: live capture writes only these; replay also reads `cs16` sidecars, see Backend
  Notes), sample rate, and tuned centers.
- capture-time transform policy (`fs4_shift_enabled`, `offset_tuning_enabled`, `combine_rotate_enabled`). CU8 captures
  record the active `DSD_NEO_COMBINE_ROT` selection: the combined transform by default, or the supported two-pass
  equivalent when explicitly disabled.
- replay rate-chain fields (`base_decimation`, `post_downsample`, `demod_rate_hz`). `demod_rate_hz` is
  `sample_rate_hz / base_decimation / post_downsample`, truncated, as every reader checks it; a chain the device forced
  runs another rate, which the next fields record.
- the live rate chain (issue #806), optional scalars a capture since then writes after `demod_rate_hz`:
  `nominal_rate_hz` (the rate the chain was planned from: the rate dsd-neo programmed when the device's read-back is
  within 100 ppm of it; `sample_rate_hz` stays the read-back, which paces the replay), `capture_rate_device_forced`
  (the device chose the rate, not dsd-neo), `dsp_rate_hz` (the complex rate after the half-band chain and the I/Q rate
  step), and the step's ratio `iq_step_l` / `iq_step_m` (`0` / `0` when the chain does not step) with
  `iq_step_approx_ppm` (how far an approximated ratio leaves `dsp_rate_hz`, `0` when exact). The reader checks them
  before it plans anything, a DSP bandwidth asked for included: `nominal_rate_hz` within 100 ppm of `sample_rate_hz`;
  with no step, `dsp_rate_hz` exactly `nominal_rate_hz / base_decimation`; with one, the ratio the live rate planner
  gives for those rates and passes, on a chain the device forced. The step's four fields come together. A sidecar
  that disagrees is refused with the field that does, for example `IQ replay metadata error: iq_step_l/iq_step_m
  (64/125) is not the step from nominal_rate_hz/base_decimation (2500000/32) to dsp_rate_hz (48000), which is
  384/625`. Metadata written before them has none: a replay then derives the nominal rate from the sample rate and the
  DSP bandwidth (see [Rate Chain And Resampling](#rate-chain-and-resampling); `--iq-info` says `derived`).
- source identity (`source_backend`, `source_args`). A local RTL-SDR (`rtl_usb`) is `index=N`, or
  `index=N,serial=<sn>` with the dongle's USB serial as read back from the dongle itself, whether the input chose it
  by serial (`-i rtl:<sn>`) or by index (then only where stall recovery identified it, which needs libusb). The
  serial is left out when it cannot be named in an `rtl:` spec. An Airspy is `serial=<16 hex digits>`, rtl_tcp
  `host:port`, SoapySDR its device arguments. `--iq-info` prints them as `Source backend: rtl_usb (index=1,
  serial=00000002)`.
- finalized byte/counter fields (`data_bytes`, `capture_drops`, `capture_drop_blocks`, `input_ring_drops`).
- `size_limit_reached`: `true` when the capture ended because `--iq-capture-max-mb` was reached rather than being cut
  short. Reaching the limit is not data loss and is not counted in `capture_drops`, so this is what distinguishes a
  completed capped capture from one that is still running. Absent from metadata written by older builds, where it reads
  back as `false`.
- `tuner_gain_tenth_db`, `tuner_gain_known` and `tuner_gain_auto`: the tuner gain and its mode. There are three cases:
  - Automatic gain (the tuner's AGC; `tuner_gain_auto` `true`): `tuner_gain_known` is `false` and the gain is written
    as 0, since the device reports no gain that the tuner runs (over USB librtlsdr still reports the last manual gain,
    over rtl_tcp 0). Replay reports automatic gain and `--iq-info` prints `Tuner gain: automatic`.
  - Manual gain (`tuner_gain_auto` `false`, `tuner_gain_known` `true`): the gain in tenths of a dB as the device
    reported it. Negative gains are real: an E4K's lowest is -1.0 dB, an FC0012's -9.9 dB. A SoapySDR device whose
    driver has no automatic gain mode refuses the automatic request and keeps a manual gain, which is what it records.
  - Unknown (`tuner_gain_auto` and `tuner_gain_known` `false`, gain 0): the tuner reported none (an Airspy, a SoapySDR
    device without a gain range) or its mode was unknown. Replay reports no gain.

  A replay sets the whole-dB gain dsd-neo shows as configured from these: automatic for an automatic capture; for a
  manual one the nearest whole dB held to 1-49, so 0.9 dB is 1 dB and a gain at or below 0 dB is 1 dB, never automatic;
  an unknown gain leaves the configured gain as it was.

  Compatibility: metadata written by older builds has no `tuner_gain_auto` and reads as it always did, so an automatic
  capture made by an older build cannot be told from a manual one and replays as manual at the gain it recorded. For
  such a capture the configured gain follows the older rule for gains at or below 0 dB: a recorded gain above 0 dB sets
  its nearest whole dB held to 1-49 (0.9 dB is 1 dB), and one at or below 0 dB leaves the configured gain as it was,
  since an older build recorded an rtl_tcp capture under automatic gain as a known 0 dB. Those builds also have no
  `tuner_gain_known`; an Airspy capture among them recorded an error code as its gain and replays without one, and any
  other reads as known. An older build reading a newer automatic capture skips `tuner_gain_auto`, as it skips any field
  it does not know, and reads the capture as unknown gain.
- retune fields (`contains_retunes`, `capture_retune_count`).
- `capture_end_reason`: present only when the capture stopped before its stream did. `"rate_changed"`: a retune changed
  the device's sample rate (below). `--iq-info` prints it as `Capture end:`.
- for v2 captures, an `events` array describing scheduled replay events.

The v2 `events` array is ordered by capture-data `byte_offset`, not wall-clock time. Replay dispatches every event at an
offset when the reader reaches that byte position in the data stream. Replay preserves the order of equal-offset events
as stored in metadata; generated captures may place a `RETUNE` before a same-offset `MUTE` record to preserve
retune/reset semantics.

Event objects contain:

- `kind`: `RETUNE`, `MUTE`, or `RESET`.
- `byte_offset`: capture-data byte offset where the event applies.
- `reason`: a short event source/reason string.
- `duration_bytes`: required for `MUTE`; omitted muted data duration in capture-data bytes. A capture's timeline,
  its samples and every `MUTE` together, runs at most 30 days; a sidecar past that is refused.
- `center_frequency_hz`, `capture_center_frequency_hz`, and `sample_rate_hz`: required for `RETUNE` and `RESET`.

The integrity summary fields remain present. `contains_retunes` and `capture_retune_count` summarize retune activity, while
the v2 `events` array provides the ordering needed for replay.

A gap in a live stream on the same channel, an RTL-SDR stall recovery or an rtl_tcp reconnect (see `docs/cli.md`, "Stall
recovery" and "rtl_tcp connections"), is recorded where the stream resumes as a `RETUNE` followed by a `RESET` at the
same offset, both with reason `usb_recovery` or `tcp_reconnect`, on the centre that was in force; the capture goes on in
the same file, and nothing from the outage is written. On replay those events restart the front end as any `RESET`
does, on an idle pipeline (see Operational Limits), and they also mark the replay batch after them as a stream gap:
every sample before them reaches the decoder first, in order, then the decoder resets what the gap cut, as it does
live (the frame being decoded is dropped and calls end as after a fade, while the control channel and the call being
followed stay), before it reads the first sample after them. That holds for the symbol-rate reader and for the analog
monitor's one-sample reader, in fast and realtime replay alike, so a capture with a recovery in it decodes the same in
every run.

Samples a receiver's driver lost are recorded as a `MUTE` with reason `driver_overflow` where they would have been. An
Airspy reports how many it dropped; a SoapySDR driver only reports that it overflowed, so its `MUTE` lasts one sample.
The live stream starts its filters over at the first sample after them, as after a stream gap, and so does a replay at
that `MUTE`. A `MUTE` a retune records (`retune_mute`,
`retune_reconfigure`) is not a gap: the retune's `RESET` starts the filters over.

A capture records one sample rate. When a retune changes the device's rate while a capture runs (a device that reads
back another rate than before), the capture stops there: the log says `I/Q capture stopped: the device rate changed
from X to Y Hz on a retune; the file ends at the last sample at X Hz`, the decoder shows a notice, and `--iq-capture`
stays off for the rest of the session so no later start writes over the file. The stream goes on. The file keeps every
sample and event from before the retune and replays as usual; its sidecar is written when the stream stops, with
`capture_end_reason: "rate_changed"` and the drop and retune counts as they were when the capture stopped.

`data_bytes` is reconciled against the finished file at close, so it reports what is actually on disk rather than what
the writer handed to `fwrite`. Anything the file system refused — a full disk, a size-limited file system — shows up in
`capture_drops` alongside queue overruns, and `notes` says the capture ended early. Because event `byte_offset` is
stamped from bytes accepted rather than bytes written, offsets past the end of a truncated capture are clamped to
`data_bytes` so the surviving part of the capture stays replayable.

`--iq-info` reports, for a sidecar capture:

- metadata bytes vs actual file bytes.
- aligned effective replay bytes and estimated duration.
- event timeline count.
- whether the size limit was reached.
- the tuner gain: a gain in dB, `automatic`, or `unknown`.
- warnings for interrupted captures (`data_bytes == 0`), metadata/data mismatch, misalignment, and retune-containing
  captures that do not include a replay event timeline.

For a WAV recording it reports the container, the sample encoding and channel order, the sample rate, the centre
frequency and start time with where each came from (`auxi chunk`, `file name`, or `unknown`), the data offset and
bytes, the duration, the rate chain the replay would run at the default 48 kHz and at TETRA's 72 kHz, and whether it
replays, with warnings for a truncated or unfinalized header, a data chunk that runs past its container's end, a
partial last frame, and an ignored sidecar.

Replay uses `min(data_bytes, actual_file_size)` rounded down to sample alignment after metadata is finalized. If an
interrupted capture never finalized metadata (`data_bytes == 0`), replay falls back to the actual file size and still
rounds down to sample alignment. Zero effective bytes are rejected for `--iq-replay`.

## Replaying WAV I/Q Recordings From Other SDR Software

`--iq-replay` reads a two-channel WAV I/Q recording directly, with no sidecar. Its header gives the sample format and
rate, and the replay plans its rate chain from that rate (see [Rate Chain And Resampling](#rate-chain-and-resampling)):

```bash
dsd-neo --iq-info SDRSharp_20261015_123456Z_426700000Hz_IQ.wav
dsd-neo -fT --iq-replay SDRSharp_20261015_123456Z_426700000Hz_IQ.wav
```

What it reads:

- Exactly two channels: the first is I, the second Q. A one-channel WAV is refused with a pointer to audio input
  (`WAV 'x.wav' has 1 channel: I/Q replay needs 2 (I, then Q); decode an audio WAV with -i <file>`); a WAV of more
  channels is refused too.
- 8-bit unsigned PCM, 16-, 24- or 32-bit signed PCM, or 32- or 64-bit IEEE float, in a plain `fmt` chunk or a
  `WAVE_FORMAT_EXTENSIBLE` one whose subformat is PCM or IEEE float (its valid bits may be fewer than the container's).
  Any other format, sample size or subformat is refused, naming what replay reads. The block align must be two samples.
- RIFF, RF64 and BW64 containers (RF64 and BW64 carry 64-bit sizes in a `ds64` chunk, which must come first).
  Chunks other than `fmt`, `data` and `auxi` (`meta`, `LIST` and the like) are skipped, `fmt` may come after `data`,
  and an odd-sized chunk is read with or without the pad byte its writer should have added. Chunks after `data` are
  not samples.
- Samples are scaled to the floats a live receiver delivers: 8-bit unsigned as (x - 127.5) / 127.5, as a `cu8`
  capture is widened (so no DC offset is added); signed PCM by its full scale; 32-bit float as it is; 64-bit float
  with NaN read as 0, and infinities and magnitudes above 1e6 clamped to 1e6.
- The sample rate is the header's. Any rate from 8 kHz replays, within the limits under Rate Chain And Resampling.

The centre frequency comes from, in order:

1. `--iq-replay-freq`, when given: its frequency, or with `0` an unknown centre, whatever the file says.
2. An `auxi` chunk (the layout SDR#, HDSDR and SDRuno write): its centre frequency field.
3. The file name: the last `_`-separated token of the name, without its `.wav` extension, that reads as a number with
   a `Hz`, `kHz` or `MHz` unit (any case) and is a whole number of hertz: `426700000Hz`, `426.7MHz`, `426700kHz`, as
   SDR#, SDR++ and SDRuno name their recordings.
4. Otherwise the centre is unknown. The replay still runs and loops; nothing tunes, and only what needs the tuned
   frequency goes without it. TETRA, for one, publishes a call to the event history only once the tuned frequency
   shows the recording is on the carrier the call was allocated: with no centre it decodes the call's signalling and
   speech but records no call. Renaming the file to carry its centre (`..._426700000Hz.wav`) supplies one.

The start time, which the decode clock starts from (see
[Replay Pacing And The Decode Clock](#replay-pacing-and-the-decode-clock)), comes from the `auxi` chunk's start time,
taken as UTC (a year before 1601, such as the 0 a writer that left it unset stores, counts as none), or else from the
`YYYYMMDD_HHMMSSZ` tokens SDR# and SDRuno put in the name (`..._20261015_123456Z_...`). With neither, decode times start
at 2000-01-01T00:00:00Z.

The replay demodulates the channel at the recording's centre. A replay cannot be retuned, so a channel elsewhere in
a wide recording is not decoded: set the recording program's centre (tuner) frequency on the carrier before recording,
not only a VFO inside its band. A small offset, such as the +343 Hz the `tetra_call_real_air_72k` fixture's recording
carries, is recovered as it is on air (for TETRA, see the tuning tolerance under `-fT` in `docs/cli.md`).

### SDR++ Baseband Recordings

SDR++'s recorder, in baseband mode, writes the I/Q its tuner receives, centred on the tuner's centre frequency (the
middle of the waterfall), not on the VFO. In SDR++'s usual tuning mode a click on the waterfall moves the VFO while
the centre stays where it was, so a carrier under the VFO can sit tens of kHz from the recording's centre, and the
replay does not decode it. Before recording:

1. Turn on centre tuning with the toggle beside SDR++'s frequency display, so the frequency you tune is the centre
   and the VFO stays on it.
2. Tune to the carrier, then start the recording.

The `NNNHz` in SDR++'s default file name is that centre frequency, and the replay takes it as the recording's centre
(above). A carrier anywhere else in the recording is not decoded, whatever the VFO was on; record it again centred.

Headers a recording program did not finish:

- A RIFF header that was never finalized, as an interrupted recording leaves it (a `data` size of 0 or 0xFFFFFFFF in a
  container whose size is 0, 0xFFFFFFFF or past the end of the file, with `data` its last chunk), replays every whole
  frame to the end of the file. The replay logs a warning, and `--iq-info` reports `unfinalized header`.
- A header that declares more data than the file holds (a copy cut short) replays the whole frames the file has, with
  a warning. A partial frame at the end is not replayed.
- A finished header whose `data` chunk declares more than its container holds (a RIFF or `ds64` size that ends the
  container inside the data, a writer inconsistency) replays only the data inside the container, with a warning; bytes
  past the container's end are not samples, even when the file holds them.
- A `data` chunk that declares no data in a finished header is refused (`the data chunk is empty (no I/Q frames)`).

Large files: sizes and offsets are 64-bit on every platform, Windows included, so recordings past 2 GiB replay. Past
4 GiB a WAV needs RF64 or BW64, or a RIFF whose size fields its writer left at 0 or 0xFFFFFFFF, which replays to the end
of the file as above; a finished plain RIFF cannot describe more than 4 GiB.

At start the replay logs what it found, for example `IQ replay: WAV RIFF, 2-channel PCM 24-bit, 50000 Hz, ~1.5 s,
centre 467.913000 MHz (auxi chunk).`, or `centre unknown (no auxi chunk, none in the file name)`.

## A Receiver's IF Output

Some receivers can send their IF, the signal before demodulation, as a real audio stream. Icom's radios use a 12 kHz
IF for it (the IC-R8600, IC-7300, IC-705, IC-9700, IC-7610 and others; which ports carry it, and how wide it is,
differ by model). On the IC-R8600 each port is set on its own, `SET > Connectors > USB (Front)`, `USB (Rear)`, `LAN` or
the rear `[AF/IF]` jack, `Output Select = IF`; its USB ports are a USB audio device. The two USB ports and the
`[AF/IF]` jack each have an `IF Output Level` (0 to 100 %, 50 % by default) that sets how strongly the IF reaches them:
a silent or very quiet recording points there (the manual gives the LAN port no such setting). On a USB port, leave
`AF SQL` at `OFF (OPEN)` and the beep and speech output off while recording: Icom describes both as AF settings on its
other radios, and the IC-R8600 manual does not say whether they touch the IF. The IF skips the
filtering the AF output gets for listening, which is what breaks digital decoding. A recording of it (Audacity, `parec`,
`arecord`) replays with `--iq-replay-if`:

```bash
dsd-neo --iq-info r8600_if.wav --iq-replay-if
dsd-neo -f1 --iq-replay r8600_if.wav --iq-replay-if --iq-replay-freq 851.0125
dsd-neo -fs --iq-replay r8600_if.wav --iq-replay-if --if-spectrum inverted --if-channel left
```

What it reads: a WAV of one or two channels, 16-, 24- or 32-bit PCM or 32- or 64-bit float (RIFF, RF64 or BW64), as
described under [Replaying WAV I/Q Recordings](#replaying-wav-iq-recordings-from-other-sdr-software). 8-bit samples, and
8 valid bits padded into a wider sample, are refused. A float sample that is NaN reads 0, and one that is infinite or past 1e6 in magnitude is clamped to 1e6, for
32- and 64-bit floats alike. The flag is needed: without it a one-channel WAV stays refused (it may be audio for `-i`)
and a two-channel WAV is read as I/Q.

How it is read: each frame's IF is taken from the channel `--if-channel` names (`mix`, the average of both, which suits
a receiver that sends the same IF on both; `left` or `right` when only one carries it; a one-channel recording has only
the one). It is mixed down from `--if-hz` to 0 Hz, low-passed and, for an inverted IF, conjugated, then runs through the
same front end as an I/Q recording at the recording's rate: every demodulator works as on an SDR, CQPSK and the analog
monitor included. With m the nearer of the IF and the band edge (fs/2 - IF), the low-pass is flat to within 0.1 dB up
to m - min(2 kHz, m / 6) either side of 0 Hz and at least 70 dB down from m, which takes out the IF's mirror image and
the sound card's DC. At 48 kHz with a 12 kHz IF it is flat to +/-10 kHz and 70 dB down from +/-12 kHz: a 20 kHz
channel, enough for the 12.5 kHz digital modes and narrow FM. A TETRA carrier (25 kHz) does not fit, and a wide analog
or EDACS channel may already be cut by the radio's own IF filter.

A digital mode that needs more channel than that band warns and runs, by the guidance an I/Q stream's rate gets (25
kHz for TETRA, 16 kHz for the 12.5 kHz modes, 12 kHz for NXDN48 or dPMR alone): `WARNING: IQ replay: TETRA needs about
25000 Hz of channel, and the IF recording carries 20000 Hz (...); decoding may fail.` The warning comes at each start of
the replay; a mode switch that keeps it running does not repeat it. An analog channel wider than the band is refused
(`NFM bandwidth 25 kHz is wider than the 20 kHz of channel the IF recording carries; set --nfm-bandwidth-hz to 20000 or
less.`), at the default width too: at the start, and on a width or mode change the running replay takes as it is. A
monitor running without its channel filter takes the whole DSP band instead, which must then fit: the filter is off
under `DSD_NEO_CHANNEL_LPF=0`, and by default below a 20 kHz DSP bandwidth for the unset NFM width (an explicit
`--nfm-bandwidth-hz` turns it on). A change that re-plans the replay (a
mode or DSP bandwidth change that moves its rate, a loaded config) is checked when the replay reopens: if the
recording cannot carry the width, the reopen is refused and the replay resumes on its previous chain from about where it
stopped. An IF that carries less than the 16 kHz NFM default (one far from a quarter of the rate) needs
`--nfm-bandwidth-hz` set at the start for the analog monitor: the width controls do not offer a narrower default for a
switch from a digital mode. The M17 encoder's monitor (`-fZ`) has no width setting: it takes a 16 kHz FM channel, or
the whole DSP band where its filter is off, so it is refused on an IF recording that carries less (`The M17 encoder's
monitor takes a 16 kHz FM channel, wider than the 15 kHz of channel the IF recording carries.`). Past the band, or with no channel
filter, the noise in the channel is no longer the noise the auto and noise squelches model, and they would open on
it.
Record at 48 kHz: the USB audio codec the IC-R8600 uses guarantees its passband only to 0.454 of the rate (its own
filter's stopband starts at 0.563), so at 44.1 kHz the band above the IF narrows and at 32 kHz it is cut. A rate and IF that leave less than 8 kHz of channel are refused;
`--iq-info` says why (`IF band: none: ...`).

Orientation: an upright IF has an RF signal above the tuned frequency above the IF; an inverted one has it below.
Receivers differ: the IC-7300's is upright, while Icom documents the IC-7610's as inverted (one report says the
IC-7760's is too). Icom does not document the IC-R8600's orientation, which stereo channel carries its IF, or the IF's
width. An inverted IF read as upright turns every symbol's sign: the decoders that try both polarities may still
decode it; others stay silent. To find it, tune the receiver a few kHz below a steady carrier, record, and replay with
the terminal UI's Spectrum Analyzer open: on an upright IF the carrier sits at a positive offset.

The centre: an IF recording's file name names its IF, not the receiver's frequency, so it is not read for the centre
(the start time in it still is). Give the receiver's frequency with `--iq-replay-freq`, or the recording's `auxi`
chunk gives it; otherwise it is unknown, as for an I/Q recording without one. The level meter measures the channels
the IF is read from, before they are mixed, and its advice names the receiver's IF output level.

### Live, from the sound card

The same IF decodes live with `-i ifaudio[:FREQ[:DEVICE]]` (issue #947): dsd-neo reads the sound card itself, with the
IF settings above and the same converter, band and limits:

```bash
dsd-neo -O                                    # list the input devices; the receiver's is its USB Audio CODEC
dsd-neo -f1 -i ifaudio:851.0125M:alsa_input.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo
dsd-neo -fs -i ifaudio --if-spectrum inverted --if-channel left   # the system default input
```

- FREQ is the frequency the receiver is tuned to (empty or `0` for unknown), shown as the tuned frequency and given to
  the decoders as an I/Q stream's FREQ is; dsd-neo cannot read it from the receiver. DEVICE is the input device's whole
  name, everything after the second `:` (a name may hold `:`); none is the system default input, as it is when the
  input opens.
- The device is opened at 48 kHz, 16-bit stereo, exactly the one named: a PulseAudio source is pinned, so it fails
  rather than move to another source, and PortAudio takes the whole name only. The default input is pinned as it is at
  each open: when the system default changes, the next reopen lands on the new default, and FREQ stays as given. The log
  names the device only as `the default input device`, not the device that default resolved to (a PortAudio host may
  also keep the default it read first, or offer it under an alias). When the stereo open fails, one mono open is tried; every `--if-channel` then reads the one channel,
  and the log says left and right cannot be told apart. The channels are those the host delivers: a sound server that
  upmixes a mono device delivers left = right.
- A device that does not open at the start ends it with exit status 1. A device that does not open after a switch
  (the IF audio row while the card is unplugged, or an Airspy that is not attached) no longer counts once an input
  opens: reopened with its row, the IF input clears it, and a normal quit exits 0. One that fails later, or whose backend reports
  lost audio (a PulseAudio hole, suspend or move; a PortAudio overflow), is closed and opened again, at once and then
  after 0.2 s more per failed try, up to 2 s, the read that saw the loss dropped with whatever the device still held.
  The decoder takes the gap as a stream gap on the same carrier: it ends the call it was decoding before the first sample
  of the reopened device. The level meter shows `No input` while the device is down. One log line says the input
  failed or lost audio, one that it came back.
- A switch to another input (Pulse, a file, UDP, or a radio row such as Airspy) stops the IF input and releases the
  sound card first, once nothing without a device refuses the switch (a file name that reads as an input). When the
  new input then does not open, no input runs, and the status line says so, the way back first: the IF input stays
  selected, and its row, Input > Switch source > `IF audio DEVICE (IF, rate, channel)` (`IF audio default input` for
  the default device), reopens it. That row closes a Pulse input first and opens it again when the IF input does not
  start. TCP audio connects first: a connection that is refused or times out keeps the IF input running, and one that
  connects stops the IF input before the TCP input takes over.
- The DSP rate the start planned holds until a restart: a DSP bandwidth, a decode mode (TETRA) or a config that needs
  another rate is refused (`the IF audio input's DSP rate changes only at a restart`; a live config load is refused
  in its own words, below). A mode at the same rate switches as usual. A RadioReference import is refused while the
  IF audio input is selected, running or stopped (`IF audio takes no import; the receiver picks the channel`). A
  saved config writes it as `[input] source = "ifaudio"` (a `file_path` naming `ifaudio` is refused).
- It is a fixed channel, which the receiver picks: trunking, `-Y` and trunk scanning, tunes and tuner controls are
  refused as for an I/Q stream ([A fixed channel](#a-fixed-channel)), with the receiver named: `-T: an IF audio input
  cannot retune; it decodes only the channel the receiver is tuned to.` It cannot be recorded with `--iq-capture`;
  record the receiver's IF as a WAV instead, which replays with `--iq-replay FILE --iq-replay-if`.
- It needs the PulseAudio (Linux, macOS) or PortAudio (Windows, macOS) backend and a build with radio support; a build
  with AAudio (Android) or no audio backend refuses it at startup with exit status 1. The Qt and Android apps offer no
  IF audio source.

Limits:

- A loss no audio backend reports cannot be seen, and audio a backend reports lost one read late (PortAudio) may have
  reached the decoder already. The sound card sets the rate, so the I/Q stream's rate check does not apply.
- A stop waits for the host call already in progress: an open or close, a mono open included once it has begun. A
  stop latched during the stereo open skips the mono open after it. A stop never waits on a read. PortAudio's open, start, stop and close run under its own lock. A
  PulseAudio open bounds its waits for the server to connect the stream at 5 s each, but not the calls libpulse makes
  outside them (creating its context, reading an authentication cookie), so there is no total bound on a stop.
- The IC-R8600's IF orientation, the stereo channel that carries it and its passband are not documented by Icom; the
  settings cover each case and the orientation test above tells them apart. A 48 kHz, 12 kHz IF carries 20 kHz of
  channel, narrower than TETRA's 25 kHz, and the radio's own IF filter may cut a wide analog or EDACS channel. AGC on the
  IF, if the radio applies one, can pump on CQPSK.

## Rate Chain And Resampling

Every replay start plans the rate chain the decode mode needs from the capture's rate, for a sidecar capture and a WAV
recording alike. The plan aims at a DSP rate D:

- the DSP bandwidth asked for, when one was: the DSP bandwidth row or the control API's `RTL_SET_BW`, or an RTL-SDR,
  rtl_tcp, SoapySDR or Airspy `[input]` with `rtl_bw_khz` in the config. `--iq-replay` replaces the `-i` input, so a
  bandwidth field in an `-i` spec does not reach a replay, and a decode-mode preset on the command line (`-fT`, `-fe`,
  `-fp` and the others that set a DSP bandwidth) replaces a config's request;
- otherwise the DSP bandwidth the sidecar recorded (`rtl_dsp_bw_khz`);
- otherwise (a WAV recording, or a sidecar that recorded none) the mode's preset bandwidth (72 kHz under `-fT`, 24 kHz
  under the EDACS/ProVoice presets) or the 48 kHz default.

Under TETRA a D that is not a multiple of 18 kHz from 36 to 144 kHz becomes 72 kHz. TETRA's pi/4-DQPSK runs at
18 ksym/s, its symbols are timed at a whole number of samples each (2 to 8), and its CQPSK path skips the decimation
after the demodulator (`post_downsample`), so the rate the half-band chain delivers must itself be one of those
rates.

The chain:

- **Kept as recorded.** A sidecar capture with no DSP bandwidth asked for runs the chain it recorded, as its live stream
  ran it, when the mode can run that. Its complex rate is its nominal rate over `base_decimation` (the nominal rate is
  `nominal_rate_hz`; for a sidecar without it, the rate an RTL-SDR asked for the recorded chain when `sample_rate_hz` is
  within 100 ppm of it, as live plans a read-back that close, else `sample_rate_hz`). The mode decides two things:
  TETRA's requirement (that rate is a multiple of 18 kHz from 36 to 144 kHz, with `post_downsample` 1), and the highest
  rate the mode's channel filter is designed at (102,745 Hz for every digital mode, TETRA's own filter aside; none for
  the analog monitor). The first that applies:
  1. A chain that does not step runs unchanged where that rate is whole and meets both (every committed fixture).
  2. A chain whose sidecar recorded a step runs that step, to `dsp_rate_hz`, where that rate meets both.
  3. A chain the device forced, with `post_downsample` 1, keeps its passes and runs the live I/Q rate step to D, as the
     live stream steps it (the step: exact where both reduced terms of the ratio fit 4096, else within 5 ppm). Its
     passes must still reach D. This is how a capture from an Airspy replays: 2.5 MS/s over 32 is 78,125 Hz, stepped
     384/625 to 48 kHz, or 576/625 to 72 kHz under TETRA, instead of the reader resampling 2.5 MS/s to 2.304 MS/s.
  4. A chain that does not step folds: a power-of-two `post_downsample` that misses TETRA's requirement into the
     half-band chain, then one more half-band pass at a time while the rate is above the mode's filter. The two 144 kHz
     real-air TETRA captures run at 144 kHz under TETRA and at 72 kHz under P25 or DMR, and back at 144 kHz on a switch
     back to TETRA.
  A sidecar that recorded `capture_rate_device_forced` is forced as it says. One from before that field is taken as
  forced when its sample rate is not within 100 ppm of what an RTL-SDR asks for its chain, the DSP bandwidth times
  `base_decimation` (or times `post_downsample` too, for a chain whose bandwidth names the rate after it). This is a
  guess from the rates, not the device's decision: an RTL-SDR capture is never forced, so an RTL-SDR's 72 kHz ProVoice
  capture runs `digital_resample = "auto"` as a live RTL-SDR does, and does not resample its output to 48 kHz. A
  sidecar from before `nominal_rate_hz` of an RTL-SDR that read back 1,535,999 Hz plans from 1,536,000 Hz, so it is kept
  at 48 kHz exactly, as live runs it. A chain that does not step and is not forced is not kept at a rate that is not a
  whole number of Hz.
- **Otherwise** (a WAV recording, a DSP bandwidth asked for, or a recorded chain the mode cannot run): a capture at
  D x 2^k (k from 0 to 10) is decimated by 2^k in the half-band chain with no resampling. Any other capture is
  resampled first, to R = D x 2^k, the largest such rate at or below its own (R = D when the capture is slower than
  D), and then decimated by 2^k. `post_downsample` is 1 and the demodulator runs at D. These chains run no I/Q rate
  step and run as forced, as every replay did before: a replay never resamples twice.

| Capture | DSP rate | Chain |
| --- | --- | --- |
| 48,254 Hz WAV | 72 kHz (`-fT`) | resampled to 72,000 Hz |
| 48,254 Hz WAV | 48 kHz | resampled to 48,000 Hz |
| 50 kHz `cs16` sidecar | 72 kHz (`-fT`) | resampled to 72,000 Hz |
| 48 kHz sidecar | 24 kHz asked for | decimated by 2, no resampling |
| 2.304 MS/s WAV | 72 kHz (`-fT`) | decimated by 32, no resampling |
| 2.048 MS/s | 72 kHz (`-fT`) | resampled to 1.152 MS/s, decimated by 16 |
| 2.4 MS/s | 48 kHz | resampled to 1.536 MS/s, decimated by 32 |

A plan is refused for a capture slower than 8 kHz, one that would need more than a 9x upsample, and one at
2 x 1024 x D or faster. The resampler also refuses a ratio it cannot hold within 250 ppm and a design that needs more
than 256 taps per phase. A refused plan stops the start and `dsd-neo` exits with status 1, for example `IQ replay:
'slow.wav' cannot run at the 48000 Hz DSP rate: the capture's rate (4000 Hz) is below the 8000 Hz a replay can
resample.` (with ` TETRA needs` after `DSP rate` under `-fT`). `--iq-info` shows a WAV's plan at 48 and 72 kHz, and
the reason where one is refused. For a sidecar it shows the nominal rate and where it came from, the chain a replay at
the recorded bandwidth runs (`Replay rate chain:   kept: 5 half-band passes to 78125 Hz, then the I/Q rate step
384/625 to 48000 Hz`; a half-band output that is not a whole number of Hz as a fraction, `39062.5 Hz (78125/2^1)`), the
DSP rate after it, and whether the device forced the rate (`recorded` or `derived`).

A replay that runs the step designs it, and the auto and noise squelch model for it, when it opens or rewinds, as a live
stream does in its open. The step starts over where the half-band chain does: at a `RESET`, at a `driver_overflow`
`MUTE`, and at an `--iq-loop` rewind. Its group delay, up to a few milliseconds, is not compensated, as live. A reader
from before these fields ignores them and plans a capture with its own rules: it keeps a forced Airspy chain at
78,125 Hz for FSK and resamples it for TETRA, the chain that release ran live.

The DSP bandwidth asked for is kept as asked: the plan's own target never replaces it. A replay asked for 24 kHz runs
at 72 kHz while TETRA decodes and returns to 24 kHz when the mode leaves TETRA.

A resampled replay logs the resampler and the chain:

```text
IQ replay: resampling the 48254 Hz capture to 72000 Hz (L/M=4063/2723, +0.01 ppm, 40 taps per phase, group delay 0.41 ms).
Rate chain: capture=48254 Hz resampled to 72000 Hz (L/M=4063/2723, +0.01 ppm), base_decim=1, post=1 -> demod=72000 Hz; ...
```

- The resampler is a Kaiser-windowed sinc polyphase filter for I and Q together. It protects +-0.45 x D, the band the
  decoder reads after the half-band chain (+-32.4 kHz at TETRA's 72 kHz, which covers TETRA's +-12.15 kHz), with at
  most 0.1 dB of passband ripple and at least 60 dB against anything that would fold into that band.
- Its ratio L/M is exact where both reduced terms fit 4096, otherwise the nearest such ratio, within 250 ppm. The error
  shows as a sample-clock error of that size: +0.01 ppm for 48,254 to 72,000 Hz.
- Its group delay is not compensated. Pacing, media time, events and the decode clock count capture samples, so a
  resampled replay's decode timestamps run that much behind the capture time of the signal: 0.41 ms from 48,254 Hz to
  72 kHz, 0.45 ms from 48 kHz, up to about 2.5 ms from 8 kHz to 72 kHz.
- It starts over from silence at a `RETUNE`, a `RESET`, the samples a `MUTE` omitted, and an `--iq-loop` rewind, as the
  front end's filters do.
- A resampled chunk still spans no more than one live transfer (issue #626), and its input-level snapshot is taken
  from the capture's samples before resampling.
- The resampler runs only in a replay its plan resamples, in the replay reader thread. Live inputs and replays that
  run at their capture's rate do not run it, and a resampled replay costs the CPU its filter takes on top of the
  replay's usual work.

### Run-time Re-plan

During a replay, a change that plans another chain reopens the replay at the new chain where it stopped:

- a DSP bandwidth (the terminal DSP bandwidth row, the control API's `RTL_SET_BW`);
- a decode mode switch whose plan differs (a switch to TETRA on a 48 kHz replay, and back);
- a loaded config that leaves the replay running, for its `[mode]` and for an RTL-SDR, rtl_tcp, SoapySDR or Airspy
  `[input]` `rtl_bw_khz`.

A change that plans the chain already running reopens nothing: a DSP bandwidth chosen while TETRA runs at 72 kHz is
stored and takes effect when the mode leaves TETRA. A config's gain reopens nothing either, since a replay plays the
gain its capture recorded: a config with a gain and an `rtl_bw_khz` reopens the replay once, for the re-plan, where it
stopped.

An analog channel width beside the change is held to the rate the new chain runs at, not the one running: a config
that sets a 48 kHz `rtl_bw_khz` and a 25 kHz NFM width on a replay running at 24 kHz applies. Under a 25 kHz NFM width,
a config, DSP bandwidth row or `RTL_SET_BW` that narrows a 48 kHz replay to 24 kHz is refused before anything reopens,
and so is a switch from TETRA back to the Analog monitor whose chain returns to 24 kHz.

The resume is approximate. The stopped replay's reader leaves the position of the last capture chunk it handed the
demodulator, and the reopened replay starts there, on the centre the last `RETUNE` before it set. What was still in
the input ring or the decoder's symbol cache, at most one chunk plus that cache (a few milliseconds of capture), is not
replayed, and the front end's filters and the resampler start over, as at a `RESET`. The event schedule, the media
time, the `--iq-loop` pass count and the CU8 rotation phase go on from the checkpoint, so the decode clock stays on the
capture and never runs backwards: decode time steps forward by the samples skipped. The log says
`IQ replay: re-planning the rate chain for the TETRA decoder; resuming at capture byte <n>.`, and a mode switch's
toast names the new rate (`Decoding TETRA: replay resampled to 72 kHz`).

A plan no chain reaches is refused before anything stops: the replay keeps running at its chain, the mode, symbol
profile and DSP bandwidth go back to what they were, and the change fails with the planner's reason (logged as
`IQ replay: ... needs a rate chain this capture cannot run: ... The replay keeps its rate.`; a refused switch to TETRA
shows `this replay cannot be resampled to one`). A new chain that does not start puts the same settings back and
resumes the previous chain from the same checkpoint. When that start fails too, the replay is started again as any
failed change starts its input again: from the capture's start, with decode time back on the system clock.

## Raw I/Q Over The Network

dsd-neo decodes raw I/Q that another program sends over the network while it runs: SDR++, GNU Radio, a forwarder
script, or anything else that writes plain samples to a socket. Two inputs take it:

- `-i iqtcp:HOST:PORT:RATE:FORMAT[:FREQ]`: dsd-neo connects to a TCP server at HOST:PORT and reads what it sends.
  HOST is an IPv4 address or a host name.
- `-i iqudp:BIND:PORT:RATE:FORMAT[:FREQ]`: dsd-neo binds BIND:PORT and reads the UDP datagrams sent there. Bind
  `127.0.0.1` for a sending program on the same computer, and `0.0.0.0` only when it runs on another one. The stream
  has no password or encryption.

```bash
dsd-neo -fT -i iqtcp:127.0.0.1:1234:48k:cs16:426.7M
dsd-neo -f1 -i iqudp:127.0.0.1:7355:48k:cf32
```

The samples carry no header: interleaved I then Q, little-endian, and nothing else. Nothing in the stream says its
rate, format or frequency, so the spec gives them:

- RATE: complex samples per second, as the sending program sends them. A whole number of Hz, with an optional `k` or
  `M` (`48k`, `240000`, `1.152M`), from 8000 to 3200000. 3.2 MS/s is the most a live receiver captures at, and what
  dsd-neo's input is sized for. A faster stream is a whole band, not a channel: set the sending program to send the
  one channel (SDR++'s `VFO` mode, below). A RATE above it stops the start with exit status 1, as a refused plan
  does: `I/Q stream: the stream's rate (24000000 Hz) is above 3200000 Hz; send one channel (the sending program's VFO
  mode).`
- FORMAT: the sample type, scaled to the floats a live receiver delivers:

  | FORMAT | Sample | Scaling | Sent by, for example |
  | --- | --- | --- | --- |
  | `cu8` | unsigned 8-bit | (x - 127.5) / 127.5 | `rtl_sdr` piped to the network |
  | `cs8` | signed 8-bit | x / 128 | SDR++ Int8, `hackrf_transfer` |
  | `cs16` | signed 16-bit | x / 32768 | SDR++ Int16, SDRangel's UDP Sink at 16 bits |
  | `cs32` | signed 32-bit | x / 2^31 | SDR++ Int32 |
  | `cf32` | 32-bit float | as it is | SDR++ Float32, GNU Radio's complex type |

  A `cf32` value that is not a finite number, or that is 2^60 or more, reads as 0. Values above full scale pass as they
  are.
- FREQ (optional): the frequency the stream is centred on, in Hz or with `k`, `M` or `G` (`426.7M`), up to
  4294.967295 MHz. dsd-neo tunes nothing with it. It is the frequency the receiver reports: call history and event
  rows carry it, and TETRA needs it to tie a trunked call's speech to the call its allocation announced. Without it
  TETRA still decodes signalling and speech and records DMO calls, but it records no trunked call, as for a replay
  with an unknown centre. A start under `-fT` without FREQ says so: `NOTICE: I/Q stream: no receiver frequency (FREQ)
  was given, so TETRA decodes signalling and speech but cannot tie trunked calls to the channels their allocations
  name.` So does every later start under TETRA (a loaded config, the RTL-SDR row bringing the stream back, a re-plan),
  and a switch to TETRA while the stream runs, once for each start.

Every field is checked before anything opens. A missing or bad one stops startup with exit status 1 and names the
field: `-i: iqtcp: PORT '0' is not a port number from 1 to 65535 (expected iqtcp:HOST:PORT:RATE:FORMAT[:FREQ])`. The
input is then shown and saved in one form, RATE and FREQ in Hz: `iqtcp:127.0.0.1:1234:48000:cs16:426700000`. A config
names the same stream with `[input] source = "iqtcp"` or `"iqudp"` and the keys `iq_host`, `iq_port`, `iq_rate`,
`iq_format` and `iq_freq` (see `docs/config-system.md`). A build without radio support refuses the input.

### Rate chain and minimum rates

The stream runs through the I/Q front end a replay uses, planned as a WAV recording at RATE would be (see
[Rate Chain And Resampling](#rate-chain-and-resampling)). The DSP rate D is the DSP bandwidth asked for (the DSP
bandwidth row, the control API's `RTL_SET_BW`, or `rtl_bw_khz` in a config whose `[input]` is the stream), else the
mode's preset (72 kHz under `-fT`, 24 kHz under the EDACS/ProVoice presets), else 48 kHz. Under TETRA a D that is not
a multiple of 18 kHz from 36 to 144 kHz becomes 72 kHz. A RATE of D x 2^k is only decimated; any other RATE is
resampled first, with the replay's resampler and its limits. The plan is refused for a RATE above 3200000 (above), and
for one that would need more than a 9x upsample to reach D. A refused plan stops the start with exit status 1 before
anything connects, naming the reason; `--validate-config` reports it on `iq_rate`, and a config loaded into a running
session is refused with it. The log shows the chain:

```text
I/Q stream: resampling the 48000 Hz stream to 72000 Hz (L/M=3/2, +0.00 ppm, 44 taps per phase, group delay 0.45 ms).
Rate chain: capture=48000 Hz resampled to 72000 Hz (L/M=3/2, +0.00 ppm), base_decim=1, post=1 -> demod=72000 Hz; ...
```

A RATE the planner takes can still be too narrow for the signal. dsd-neo warns below these rates (TETRA's and the
12.5 kHz digital modes' were measured; the others follow the channel width):

| Decoding | Lowest RATE |
| --- | --- |
| TETRA | 25 kHz from a sending program that centres the channel exactly, else 36 kHz |
| Analog FM or AM, and every digital mode but TETRA, NXDN48 and dPMR | 16 kHz |
| NXDN48 or dPMR alone | 12 kHz |

A start below its rate is not refused: it warns, for example `WARNING: I/Q stream: 24000 samples/s is below the 25000
that TETRA needs (36000 when the sending program does not centre the channel exactly); decoding may fail. Raise the
sample rate in the sending program.` Every start warns, not only the first, and so does a switch to TETRA while the
stream runs, once for each start. For TETRA, 48 or 96 kHz is a comfortable rate. The sending program's own channel
filter must be as wide as the signal: a TETRA carrier fills 25 kHz (its signal reaches 12.15 kHz either side of the
centre), so a 12.5 or 18 kHz filter cuts it. Set at least 25 kHz there. No AGC is needed in the sending program; dsd-neo
sets its own levels.

A change that needs another chain restarts the stream at the new one: a switch to TETRA (or back), a new DSP bandwidth,
or a loaded config whose `[mode]` or `rtl_bw_khz` plans another. A TCP stream reconnects, and a UDP stream binds again.
The log says `I/Q stream: re-planning the rate chain for the TETRA decoder; the stream reconnects.`, and a mode
switch's message names the new rate (`Decoding TETRA: I/Q stream reconnected at 72 kHz`). A plan no chain reaches is
refused before anything stops: the stream keeps running, and the mode and DSP bandwidth go back to what they were. A
TCP sending program must accept a new connection for this, as SDR++'s TCP server and GNU Radio's TCP Sink in server
mode do. A UDP sending program does not notice the new bind.

### Connections, silence and lost samples

TCP:

- The first connection must succeed. dsd-neo waits up to 10 s for it, and a start that cannot connect ends with exit
  status 1 (`I/Q stream: cannot connect to 127.0.0.1:1234 (connection refused).`), so start the sending program first.
  The start logs `NOTICE: I/Q stream: connecting to 127.0.0.1:1234 (cs16, 48000 samples/s)`.
- A connection that closes or fails is reconnected for as long as dsd-neo runs: at once, then after a wait that grows
  by 0.2 s each try, up to 2 s. The log says `I/Q stream: lost the connection to 127.0.0.1:1234 (the sending program
  closed it); reconnecting`, then `I/Q stream: reconnected to 127.0.0.1:1234`. A host name is looked up again at each
  try, so a sending program whose address changed is found again; a slow name server never holds up a stop or a
  restart of the input.
- A sending program that goes quiet but keeps the connection open is a stall (below), not a loss.

UDP:

- A port another program holds stops the start with exit status 1. Once bound, the log says
  `NOTICE: I/Q stream: receiving on 127.0.0.1:7355 (cf32, 48000 samples/s)`, and at the first datagram
  `I/Q stream: receiving from 127.0.0.1:<port>`.
- Every datagram must hold whole samples: its size must be a multiple of the sample size (2 bytes for `cu8` and `cs8`,
  4 for `cs16`, 8 for `cs32` and `cf32`). Any other datagram is dropped whole, with one warning per run:
  `I/Q stream: dropped a 1470-byte datagram from 127.0.0.1:<port> that does not hold whole cf32 samples; set the
  sending program's packet size to a multiple of 8 bytes`. Its samples are lost, so the front end starts over as after
  a gap (below).
- Empty datagrams, which GNU Radio and gqrx send when they stop, are ignored.
- One sending program is read at a time. The first that sends valid data is the one read; datagrams from any other
  address or port are dropped, with one notice. After a 2 s stall the next program that sends valid data is read.
- A datagram can be up to 64 KiB. dsd-neo asks the system for a 4 MiB receive buffer (Linux caps it at
  `net.core.rmem_max`). A datagram the network or the system drops is gone: UDP does not send it again.

Both:

- A stall is 2 s with no valid sample: `I/Q stream: no samples from 127.0.0.1:1234 for 2 s`. The level meter shows
  `No input`. dsd-neo keeps waiting; a stall never ends the run. When samples come again the log says
  `I/Q stream: samples from 127.0.0.1:1234 again`.
- A gap is a reconnect, a new UDP sending program, or samples again after a stall. Before the first sample after a gap,
  the front end starts over and samples from before the gap still waiting are dropped. The decoder treats it as a fade,
  as after an rtl_tcp reconnect: the frame it was reading is dropped and calls end. Inside dsd-neo these gaps are named
  `net_reconnect` (a new connection or UDP sending program) and `net_resume` (samples after a stall), beside rtl_tcp's
  `tcp_reconnect` and the RTL-SDR's `usb_recovery`. A stream cannot be captured, so they never appear in a sidecar.
- dsd-neo reads the socket all the time, whatever the decoder is doing. When the decoder falls behind, its input buffer
  holds 2 s of samples; what does not fit is dropped in whole blocks and decoding goes on, as with a SoapySDR or Airspy
  overflow. On a host too busy to read the socket at all, the sending program may drop samples on its side (SDR++ drops
  what its socket will not take), and dsd-neo cannot see that.
- The samples carry no sequence numbers, so dsd-neo cannot count lost ones. It measures the rate instead: after 5 s,
  in 10 s windows (a window with a gap, a stall or a drop does not count). When three windows in a row all run more
  than 10% below, or all more than 10% above, RATE, it warns once per connection: `I/Q stream: about 24000 samples/s
  are arriving, but the input is set to 48000. If nothing decodes, check that the rate in the spec matches the sending
  program's sample rate.` The usual cause is a RATE that does not match the sending program's.

### A fixed channel

The stream carries the one channel the sending program picked. dsd-neo cannot retune it or set its gain, so:

- `-T`, `-Y`, `--trunk-scan`, `-U` and `--rtl-udp-control` beside a stream stop startup with exit status 1:
  `-T: an I/Q stream cannot retune; it decodes only the channel the sending program streams.` So do `--auto-ppm` and
  `--rtltcp-autotune`: `--auto-ppm: an I/Q stream has no tuner controls; adjust the radio in the sending program.`
- A config that turns on `[trunking] enabled`, `[trunking] scanner` or `[trunk_scan] enabled` beside a stream is
  refused at startup, by `--validate-config` and when it is loaded into a running session (see `docs/cli.md`).
- While a stream runs, the frontends and the control API refuse what would retune it, with `An I/Q stream cannot
  retune: change the channel in the sending program.`: a frequency entry or manual tune, trunking or the `-Y` scanner
  turned on, a scan resume, hold or list, Signal search, a return to the control channel, the channel cycle, and a
  rigctl connection. Gain, PPM, bias tee, tuner autogain and the rtl_tcp and Auto-PPM settings are refused with
  `An I/Q stream has no tuner controls: adjust the radio in the sending program.` Turning trunking or a scan off, and
  the DSP bandwidth, still work. The API's status reports `tunable: false` (see `docs/api.md`).
- The input level meter works as on any radio input; its advice says `raise the gain in the sending program` or
  `lower the gain in the sending program`. Its HOT and CLIP warn from the samples, as an I/Q replay's do: the rule
  that leaves out a live RTL-SDR's warnings under its digital AGC (issue #963) knows nothing of the sender's gain.
- The terminal names the input (`Source: I/Q stream 127.0.0.1:1234 (cs16, 48 kHz)`; over UDP `I/Q stream UDP :7355
  (...)` when it binds every address, `0.0.0.0`, else `I/Q stream UDP 127.0.0.1:7355 (...)`) and shows its state on
  the I/O pane: `| I/Q stream: 127.0.0.1:1234; cs16, 48 kHz; connected`, or `| I/Q stream: UDP 127.0.0.1:7355; ...`
  over UDP. The state is
  `connecting`, `reconnecting` or `connected` for TCP, `opening` or `receiving` for UDP, and `waiting for data` or
  `no input` for either.
- The Qt and Android apps have no I/Q stream source. A saved system whose extra decoder arguments carry
  `-i iqtcp:` or `-i iqudp:` does not start: `An I/Q stream input is not available from saved systems yet. Run
  dsd-neo from the command line, or remove the -i option from the extra decoder arguments.`

`--iq-capture` is refused with a stream: `--iq-capture: an I/Q stream cannot be recorded here; record it in the sending
program instead (an SDR++ baseband WAV plays back with --iq-replay).`

Limits: IPv4 only; little-endian samples only; no framed formats (VITA-49, SoapyRemote, ZeroMQ, SDRangel's Remote
Sink). Loss shows only through the rate check.

### Sending programs

**SDR++ (IQ Exporter).** The IQ Exporter module ships with SDR++ but is not on by default.

1. In Module Manager, add an IQ Exporter instance.
2. Set its Mode to `VFO`. It then sends the channel under its VFO, centred at 0 Hz, wherever the VFO sits. `Baseband`
   sends SDR++'s whole band, centred on SDR++'s centre frequency; dsd-neo decodes only the centre of it.
3. For TETRA set its sample rate to 48k or 96k; its 24k is too narrow. 24k or 48k serve the 12.5 kHz modes.
4. Keep Protocol `TCP (Server)`, the host `localhost` and port 1234, the defaults. For dsd-neo on another computer,
   use host `0.0.0.0`, and give dsd-neo the SDR++ computer's address as HOST.
5. Keep the sample type `Int16` (`cs16`). `Int8` is `cs8`, `Int32` is `cs32` and `Float32` is `cf32`.
6. Put the VFO on the carrier and start the exporter, then dsd-neo, with the VFO's frequency as FREQ:

```bash
dsd-neo -fT -i iqtcp:127.0.0.1:1234:48k:cs16:426.7M
```

SDR++'s server takes a new connection whenever one drops, so reconnects and re-plans work. Its `UDP` protocol works
too, with `-i iqudp:` on the port it sends to; its packets always hold whole samples.

**GNU Radio.** Use the UDP Sink with Header `None`: the other headers put a sequence number in front of the samples,
which dsd-neo would read as samples. Its payload size must be a multiple of the sample size; the default 1472 bytes
is a multiple of 8, so it suits every format. Type `Complex` sends `cf32`. Point it at the address and port dsd-neo
binds:

```bash
dsd-neo -f1 -i iqudp:127.0.0.1:7355:48k:cf32
```

The TCP Sink in server mode also works, with `-i iqtcp:`, and takes a new connection after one drops. In client mode
it connects only once, so dsd-neo, a client too, cannot use it.

**Narda SignalShark.** Its own I/Q stream is VITA-49: packets with headers and context packets, in big-endian byte
order. dsd-neo cannot read that directly. A small forwarder program must take the samples out of the packets and send
them on as plain `cs16` little-endian, over TCP or UDP, at the rate the SignalShark streams. For TETRA, set the
SignalShark's bandwidth to at least 25 kHz. A TCP forwarder should accept a new connection whenever one drops, since
dsd-neo reconnects after a loss and at every re-plan.

**SDRangel.** Its UDP Sink channel sends `cs16` when set to 16 bits. Its 24-bit setting puts 24 bits in 32-bit
samples, which read as `cs32` 48 dB too quietly, so use 16 bits.

**rtl_tcp.** A server that speaks the rtl_tcp protocol (`rtl_tcp` itself, or another that implements it) is read
with `-i rtltcp:host:port:freq:gain:ppm:bw`, not with these inputs. The server sends `cu8` after its `RTL0` header, and
dsd-neo sets its frequency, sample rate, gain and correction over the connection, so it can retune, trunk and scan.
For TETRA give it TETRA's 72 kHz DSP bandwidth:

```bash
dsd-neo -fT -i rtltcp:192.168.1.10:1234:426.7M:22:0:72
```

`-i tcp` and `-i udp` carry demodulated PCM audio, not I/Q (see `docs/network-audio.md`), so they cannot feed TETRA or
any other mode that needs I/Q.

## Replay Pacing And The Decode Clock

`--iq-replay-rate realtime` pins the replay thread to `start + samples_written / sample_rate`, so air time and wall
clock advance together. The default `fast` mode puts no clock on the reader, so a capture's worth of air time takes
only as long as decoding it does.

In both modes the decoder paces the demodulator, a capture chunk at a time: the demodulator starts on the next chunk
only once the decoder has read everything it made of the last one, and every event and `--iq-loop` rewind waits for the
same point. Both modes therefore hand the decoder the same stream, with each event applied at the same position in it,
and whatever the decoder asks of the front end mid-replay (a symbol profile the sync hunt tries, a CQPSK switch, a
reacquire) lands at the start of the next chunk, however fast the machine is or however loaded. Fast replay is somewhat
slower than it was before issue #572 for the same reason: the front end waits for the decoder instead of running ahead
of it, so the two no longer overlap. A 94 s capture that replayed in 8.4 s took 10.8 s after it.

A chunk is one block of a live receiver's (issue #626): at most 8192 complex samples, a live RTL-SDR transfer, and no
more than such a transfer lasts at the default 1.536 Msps, 5.33 ms of capture (256 samples of a 48 kHz capture), or up
to the next event. Every decision the demodulator makes once per block (the level squelch and its envelope, the
channel power the decoder and the scanner read, adaptive loop gains, metrics) and every request the decoder makes
therefore runs at a live receiver's cadence; with the 64 KiB chunks of earlier builds a 48 kHz capture's block was
683 ms, and a level squelch opened and closed on that grid. The input-level snapshot covers one chunk, a live
transfer's time, as a live stream's covers each transfer. A replay now does the per-block work a receiver does on air:
in a Release build it takes 13 to 27 % more CPU than with 64 KiB chunks, and that 94 s capture's fast replay 2.0 s
against 1.6 s.

The decoder's clock follows the capture as well. Under `--iq-replay`, decode time is the capture's start time (the
sidecar's `capture_started_utc`, or a WAV recording's start time, below) plus the capture time of the sample being
decoded, the time `MUTE` events omitted included:

- Timestamps in the decoder's output (the console, event and call history, logs and file names) show when the
  capture was made, in the local time zone as live, not when it was replayed. A `capture_started_utc` before
  2000-01-01T00:00:00Z, such as the `1970-01-01T00:00:00Z` the generated fixtures in `tests/fixtures/iq` carry, starts
  the clock at 2000-01-01T00:00:00Z instead; one that does not parse is logged and starts it there too. So does a WAV
  recording that records no start time, with `IQ replay: no start time recorded; decode times start at
  2000-01-01T00:00:00Z.`
- Call durations, the call reacquisition window (`DSD_CALL_REACQUIRE_GAP_S`, which decides whether a
  sync-loss-interrupted transmission is one history row or two), protocol windows and staleness timers measure air
  time, as they would live, in both modes.
- Decode time stamps an output about 1.54 ms later than the capture time of the signal in it, on the default
  1.536 Msps chain: each block's output carries the capture span of the chunk it came from, while the front end's
  filters centre its first outputs on samples they held back from the chunk before (their look-ahead, below). The
  offset is the same on every replay and far below any decode window.

So, for one build, configuration and machine, every replay of a capture decodes the same way, fast or realtime, loaded
or idle: the same decoder lines with the same timestamps. Another machine can differ, since the front end's SIMD paths
agree with each other only to within about 1e-5. `docs/testing.md` ("Replay determinism") describes the cases that hold
it to that. Lines measured or paced on real time are not part of it: the audio-sink statistics and the decode loop's
`Runtime:` total. The input-level gain warnings are, since their cooldown runs on decode time, and the stream ends only
on the decoder's read after the last samples, so the level they read holds while the decoder decodes those samples, fast
or realtime. These replays are outside it altogether:

- **Trunking (`-T`).** The P25 trunking state machine's watchdog thread checks its hangtime and
  return-to-control-channel timers at a real-time cadence, so where those checks fall among the replayed samples follows
  the wall clock, and a trunked replay can decide differently from run to run. Replay also refuses the retunes trunking
  asks for.
- **Conventional scanning (`-Y`).** Replay refuses the scanner's retunes (`NOTICE: Retune ignored during IQ replay.`,
  logged at most once a second of real time), so its hangtime and visit timers step a scan that never leaves the
  capture's channel, and how often the notice prints follows the replay's pace.
- **A replay restarted mid-run.** Only a replay started as the run's input runs on the capture's clock, from its first
  sample. When an interactive frontend restarts the stream (a gain or device change, or a stream restart) or switches
  the input away, the decode clock goes back to the system clock, and a replay that starts again within the same run
  decodes on the system clock. A run-time re-plan of the replay's rate chain (a DSP bandwidth or decode mode change,
  see [Run-time re-plan](#run-time-re-plan)) is the exception: it resumes where the replay stopped and stays on the
  capture's clock. A restart that replays the same capture logs this once, as "IQ
  replay restarted mid-run; decode timestamps now follow the system clock." Any call in progress ends first, on the
  capture's clock: its history row, per-call WAV and rdio-scanner sidecar keep the capture's times.
- **A replay on a reused decoder state.** Only a run on a decoder state no earlier run has used moves onto the
  capture's clock. The command line and the Android app start every run on a fresh state, but an embedding host can
  run again on the state its last run used. A replay started as that run's input then decodes on the system clock, and
  the log says so once: "IQ replay: this run reuses a decoder state an earlier run used; replay timing stays on the
  system clock for this run, and decode times are not anchored to the capture." The earlier run's stamps are on the
  system clock, and moving the clock back to an older capture's time would hold its throttles and timers until the
  capture caught up.

The last 1.5 ms or so of a capture is never decoded. The front end's filters hold back their look-ahead (about 74
samples at 48 kHz on the default 1.536 Msps chain, 67 on a 48 kHz capture), and nothing flushes it when the capture
ends, so a frame that ends inside those samples is lost: the `edacs` fixture's last message fails its BCH check for this
reason. A `RESET` drops what the filters held the same way, as a live retune does. (A TETRA uplink session's burst
timing, which holds 128 symbols back, about 7 ms, is pushed out before a `RETUNE`, a `RESET`, an `--iq-loop` rewind and
the capture's end.) On a real capture that is a small, steady cost at the dwell boundaries: a 593 s P25 Phase 1/2
capture with 36 retunes between the control channel and Phase 2 voice channels, replayed under `-f2 -mq -X` without `-T`
over 16 realizations (`docs/testing.md`, "Replay determinism"), decodes 3.88 +/- 0.18 fewer of its 677 Phase 2 syncs and
2.44 +/- 0.75 fewer of its 1040 voice frames than the build before the streaming filters, with audio errors equal (+0.19
+/- 0.40). The whole loss comes from the channel filter's streaming change, whose held tail is 67 samples, 1.4 ms at 48
kHz; the half-band decimators add nothing measurable.

- **At a dwell's end.** Diffing the two decodes at the recorded alignment, the missing lines are almost all frames that
  straddle a dwell's closing `RESET`, decoded partly from the old channel and partly from the new: `DUID ERR`,
  `CRC12 ERR`, `R-S ERR` and a few partial `2V`/`4V` frames. The build before made the closing frame from the
  filters' padded tail and the new channel's first samples. Now the held tail is dropped, so those frames are not
  produced: 10 such error-type frames against 18.
- **At a dwell's start.** About one call-opening `MAC_ACTIVE` a run is missed (paired -1.9 +/- 0.2). At the recorded
  alignment that is TG 50651 at 07:00:49, whose talker alias then prints `TG: UNK`.

Both are the measured cost of dropping the tail at a `RESET`, which is the default: flushing it there would rebuild the
padded, made-up samples the streaming filters removed. Against `main`, replayed realtime twice (identical runs), the
branch at the recorded alignment decodes 1039 voice frames, 673 syncs and 307 `MAC_ACTIVE` against 1036, 672 and 305,
with 10 error-type frames against 15 and 15 unattributed aliases on both. It is level or ahead on every count except
audio errors, 25 against 24.

File input under `-r` or audio WAV input (`-i file.wav`) has no capture clock: it decodes on the system clock and is
unthrottled (only `.bin` symbol-capture replay is paced), so its call gaps, hangtime and staleness windows look shorter
than they were on air. The `.bin` pace is approximate too: it is set per symbol a protocol decoder reads, from the
decoder's samples per symbol over the configured rate, and the symbols the frame-sync hunt reads are not paced at
all, so a symbol capture replays faster than it was received (a TETRA capture about twice as fast).

## Analog Monitor Replay

`-fA` replays a capture through the analog FM monitor, the same RTL audio-monitor path live NFM uses:

```bash
dsd-neo -fA --iq-replay tests/fixtures/iq/nfm_ctcss_real.iq.json --iq-replay-rate realtime
```

`-fM` replays one through the native AM receiver instead, the envelope detector live AM uses (see
[Native AM](cli.md#native-am--fm) in `docs/cli.md`; `--am-bandwidth-hz` sets its channel width here too):

```bash
dsd-neo -fM --iq-replay tests/fixtures/iq/am_airband_real.iq.json --iq-replay-rate realtime
```

- The monitor runs at the demod rate the replay's rate chain plans (see
  [Rate Chain And Resampling](#rate-chain-and-resampling)). A sidecar capture keeps its recorded `demod_rate_hz`
  (48 kHz for every committed fixture) unless a DSP bandwidth is asked for, and then runs at that bandwidth, as an
  RTL-SDR does; a WAV recording runs at the DSP bandwidth in force (48 kHz by default). A chain an Airspy forced, such
  as 2.5 MS/s over 32 (78,125 Hz), runs the live I/Q rate step to its recorded bandwidth after its half-band passes,
  as live, and the monitor runs at that bandwidth.
- A width the replay's demod rate cannot filter is refused with the DSP bandwidths that would fit (`...; set the DSP
  bandwidth to 48 or 72 kHz`), since a DSP bandwidth change re-plans the replay's rate.
- A sidecar that keeps a recorded chain decimating after the demodulator (`post_downsample` above 1; no committed
  fixture does) runs the channel filter, the FM discriminator, the AM detector and the digital paths ahead of that
  decimator, at the rate after the half-band chain. A width is checked and designed at that rate, so FM and AM run
  such a capture with the width asked for; only the analog audio is decimated after the demodulator.
- The power squelch, the monitor's voice filters (`-v`) and its gain stage (`-n`, the AGC by default) apply as they do
  live; `-o null` discards the audio.
- The monitor plays a replayed signal at the level it plays at live: replay runs the FM discriminator output scale a
  live stream runs (1/pi). Before, replayed FM monitor audio came out pi times (9.9 dB) louder than live.
- Use `realtime` pacing to listen. `fast` replay delivers the same samples and is right for scoring.
- Under `-fA` and `-fM` the modulation auto-switch stands down, so a carrier within a few hertz of 0 Hz
  (`am_airband_real`), which votes for CQPSK, no longer moves the front end to the P25 CQPSK path, and the monitor
  delivers the whole capture. No other symbol profile the sync hunt requests reaches the RTL front end in analog-only
  mode either. `dsd-neo_test_analog_replay` warns if the front end ever delivers CQPSK symbols instead of monitor
  audio. `docs/testing.md` has the details.
- `tests/fixtures/iq` carries short analog captures (`nfm_*`, and for AM `am_airband_real`, `am_tone_synth` and
  `am_adjacent_synth`), and `dsd-neo_test_analog_replay` scores the monitor's audio from any capture.
  `docs/testing.md` covers both, the `tools/replay_ab.sh --metric analog` procedure, and the listen-test sign-off.
- Two-channel WAV I/Q recordings replay directly (see
  [Replaying WAV I/Q Recordings From Other SDR Software](#replaying-wav-iq-recordings-from-other-sdr-software)), with
  their channel at the recording's centre. `tools/build_iq_fixtures.py` shows the conversion the committed analog
  fixtures were made with, which also centres an off-centre carrier: sample-exact WAV read, carrier centring,
  frequency-domain resampling to 48 kHz and a cu8 sidecar pair (`read_wav_iq`, `centre_carrier`,
  `resample_to_fixture_rate`, `write_fixture`).

## Operational Limits

- `--iq-capture` and `--iq-replay` are mutually exclusive in one invocation.
- Single-segment v1 captures continue to replay unchanged.
- A WAV recording replays as one segment with no events, as a virtual `cf32` capture: its byte counts and offsets (in
  `--iq-info`'s duration and a re-plan's resume) count 8 bytes per frame whatever its encoding.
- CU8 metadata with `combine_rotate_enabled: false` selects the two-pass byte rotation and bias-128 widening so captures
  made under that transform policy replay identically.
- Retuned captures are replayable only when they include a v2 event timeline. Older retuned v1 captures with
  `contains_retunes: true` and no `events` array are rejected because they do not preserve enough ordering data to replay
  safely.
- `RETUNE` events update replay-visible center frequency state. `RESET` events apply the same demod reset/purge/output
  handling used by live retunes, from the center the `RETUNE` before them left, as the live retune did. `MUTE` events
  emit no samples, but advance replay phase accounting, realtime virtual sample time and the decode clock by
  `duration_bytes`.
- Replay applies an event, and an `--iq-loop` rewind, only once the decoder has read everything demodulated before it.
  The decoder then meets each event at the same point in fast and realtime replay, and a `RESET` drops nothing a slow
  decoder has not read. It decodes from the first sample demodulated after a `RESET`, or after a symbol profile or
  CQPSK change it asked for, where a live stream discards the samples read across such a change.
- `--iq-loop` rewinds the event cursor and replay timing so the event schedule repeats each pass. A pass that handed
  the demodulator no samples is not rewound: the replay logs a warning and ends there, as it does at the end without
  `--iq-loop`, but without the end-of-capture notice below.
- A pass that reads to the end of the capture with every chunk handed to the demodulator logs
  `IQ replay: end of capture after N samples`, where N is the capture's end position in complex samples at its own
  rate (before any resampling), counted from the capture's start: the whole capture, also for a replay that resumed
  partway through after a re-plan. It is logged once the decoder has read everything the pass decoded to: when the
  stream stops after a replay the decoder read to its end, just before `soft stopping...`, and under `--iq-loop` once
  per pass, just before the `--iq-loop rewound` line. A replay that stops early, fails to read, or cannot hand a chunk
  on does not log it, nor does an `--iq-loop` pass that handed the demodulator nothing, so a log without it did not
  replay the whole capture.
- Only the metadata-scheduled replay events retune a replay. The retunes a user asks for are refused during one, from
  the terminal, Qt/Android and the control API alike, with "An I/Q replay cannot retune: it plays the tuning it
  recorded.", as a failed command rather than a tune that never lands: a manual tune, a frequency entry, the tuner
  release, the return to the control channel (`return_cc`), and the channel cycle (`channel_cycle` and
  `channel_cycle_prev`, the terminal's `L` and `J`: the next or previous LCN, P25 control channel candidate or `-Y`
  row; `--trunk-scan` refuses a replay input altogether). The terminal hides its `Frequency...` row during a replay
  rather than open a prompt whose answer is refused. Commands whose main effect is not a retune still act: the scan
  hold and avoid, skip and lockout. The retunes trunking and the conventional scanner ask for are ignored, as
  described above.
- The tuned frequency the frontends show (the terminal `FRQ:` field, in MHz, the `FREQ` reading that opens the
  Qt/Android Monitor screen's signal strip, the Qt Spectrum label, the Android notification) follows the capture's
  recorded `RETUNE` events: it reads the centre the samples being decoded were captured on, the capture's opening
  centre until the first `RETUNE` and again after an `--iq-loop` rewind. The centre option the trunking paths read as
  the current channel keeps the opening centre, as before, so replay decoding is unchanged.
- Event timelines currently require a constant sample rate through the capture. Metadata with event sample-rate changes is
  rejected until segment-rate replay is supported.
- Replay converts `cu8`, `cf32` captured as the driver delivered it (`capture_stage: "post_driver_cf32_pre_ring"`),
  little-endian `cs16` stamped `post_mute_pre_widen`, and two-channel WAV I/Q recordings. `--iq-replay` refuses any
  other capture when it opens it, naming the sample format and stage, and `dsd-neo` exits with status 1: a `cf32` or
  `cs16` sidecar stamped with another stage. `--iq-info` still describes such a capture and reports `Replay compatible:
  no`.
- Direct `-i iqreplay:...` is intentionally rejected; use `--iq-replay <path>`.
- Replay currently feeds the RTL radio path and reuses existing demod processing/state handling.
- A replay with no known centre (a WAV recording with neither an `auxi` chunk nor a frequency in its name) opens,
  decodes and loops without one; the frequency check a live RTL start makes does not apply to a replay.
- `base_decimation` is capped at 1024 (10 half-band passes); metadata requesting more is rejected.
- A replay's rate follows its rate plan (see [Rate Chain And Resampling](#rate-chain-and-resampling)). A sidecar that
  keeps its recorded chain keeps its complex rate (the DSP bandwidth, for a chain the live I/Q rate step ran), and its
  rate and forced flag decide `digital_resample = "auto"` as live: a capture that runs below 48 kHz is resampled after
  the demodulator to the default 48,000 Hz target, forced or not. Above that, or toward a `DSD_NEO_RESAMP` target of your
  own, a forced capture whose rate yields a non-integer
  samples-per-symbol (for example an Airspy's at a 72 kHz DSP bandwidth, 7.5 samples per symbol at 9600 sym/s) is
  resampled to the resampler target, one that was not forced is not. A
  replay the plan resamples or decimates runs as forced. Set `digital_resample = "off"` to never resample. See
  `docs/soapysdr.md` for the full policy.

## Backend Notes

- Capture is available on live radio inputs only: RTL USB, RTL-TCP, Airspy (`cf32`), and SoapySDR (`cf32`).
- RTL USB / RTL-TCP captures are `cu8`.
- `--iq-capture-format cf32` is only valid on an Airspy or SoapySDR input.
- A SoapySDR capture is always `cf32`: while it records, the stream runs CF32, whatever the driver prefers or
  `soapy_stream_format` says. A driver that does not list CF32 at the programmed sample rate (one that only provides
  `CS16`, or offers CF32 only at other sample rates) refuses the capture before its file is touched. One that stops
  listing it by the time the stream is set up refuses the stream (`SoapySDR: the I/Q capture records CF32, but the RX
  stream offers [CS16]; the stream does not start.`) and the start fails; the capture file was opened as the stream
  started, so it is left empty, as with any start that fails after that (issue #1059). Such a driver still works for
  live decode without a capture.
- The metadata parser and public sample-format helpers recognize `cs16` metadata with 4-byte sample alignment. Replay
  converts little-endian interleaved `cs16` captured at `post_mute_pre_widen` to normalized float IQ by dividing by
  32768. That matches the live Soapy CS16 backend for a radio whose full scale is 32768 or 32767; the live backend
  divides by the driver's own full scale instead (2048 on PlutoSDR and bladeRF, see
  [SoapySDR guide](soapysdr.md#signal-levels-on-a-cs16-stream)), so a 12-bit capture replays 24 dB lower unless its
  samples are shifted up to 16 bits first. `--iq-replay` refuses a `cs16` sidecar at any other capture stage at open
  (Operational Limits). Live IQ capture still writes only `cu8` and `cf32`, so a `cs16` sidecar is written by hand or
  by another tool, as `tests/fixtures/iq/tetra_scbs_real_air_50k.cs16.json` is for an unmodified upstream capture.
- If requested capture format does not match the format the active backend records, startup fails with a clear
  error. `--iq-capture-format auto` never mismatches: it takes `cu8` or `cf32`, whichever the backend records.
