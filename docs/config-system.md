# DSD-neo Configuration System

This document describes the configuration file system in `dsd-neo`, covering
file format, options, profiles, validation, and CLI integration.

The goal is to let users avoid re-entering common options on every run. Config
loading is opt-in, CLI arguments override loaded values, and documented
`DSD_NEO_*` environment variables remain runtime-only controls.

---

## Goals

- **Persist user preferences** such as input source, output backend, decode
  mode, trunking basics, and UI behavior.
- **Stable precedence** for existing command-line workflows:
  - If no config file exists, behavior is identical to current releases.
  - For keys covered by the config file, CLI arguments override config file
    values.
  - Existing `DSD_NEO_*` environment variables remain separate runtime knobs;
    only documented keys are persisted in user config files.
- **Simple INI-style format** that's easy to read and edit.
- **Rollback-tolerant**: Unknown keys/sections are ignored on load so a config
  used during a staged deployment remains readable after rollback (use
  `--validate-config` to report warnings).
- **Validation** with helpful diagnostics including line numbers.
- **User experience enhancements**:
  - Template generation (`--dump-config-template`).
  - Path expansion (`~`, `$VAR`, `${VAR}`).
  - Profile support for switching between configurations.
  - Include directive for modular configs.

---

## Config File Format

We use a minimal INI-style format:

- Sections: `[section-name]`. The name is the text inside the brackets, with
  ASCII white space around it trimmed (spaces, tabs, and the other C white
  space characters; `[ profile.night ]` is `profile.night`). A name longer
  than 63 bytes after that trim is no section: it is ignored with a warning, and
  so are its lines, which never join the section before it. `--validate-config`
  reports it; a save keeps it as it is. Section and key names, and keyword
  values (`true`, `rtl`, `dirwatch`), match without regard to the case of the
  ASCII letters A-Z, whatever the system's locale; any other byte, in a profile
  name too, must match exactly (`[profile.Café]` is not `--profile CAFÉ`).
- Key-value pairs: `key = value`
- Comments: lines starting with `#` or `;`, plus quote-aware inline comments
  introduced by either character.
- Lines: at most 8191 bytes each, not counting the line ending (LF or CRLF, read
  alike). A longer line, or one holding a NUL byte, is ignored whole, with a
  warning that quotes none of it. A line of a key the loader holds whole
  instead fails the whole load, its key alone read, wherever its `=` is: an
  audio device (`pulse_source`, `pulse_sink`, `if_device`), `rtltcp_host`,
  `tcp_host`, `udp_addr`, the `soapy_*` text keys, `dmr_lrrp_ports`,
  `dmr_udp_comp_ports` and the `[radioreference]` `username` and `app_key`;
  `--validate-config` reports it as an error against the file it is in,
  an included one too. A read error part way through
  any file of a load (the config, an include, a profile) fails the whole load:
  nothing of it is used, and the file is named once. `--validate-config` reports
  it as an error.
- Values:
  - Strings (unquoted or double-quoted). A string is never cut to fit its key. A value
    longer than its key holds refuses the whole config, as a device name too long does:
    `rtltcp_host` and `tcp_host` (127 bytes), `udp_addr` (63), `soapy_args` (255),
    `soapy_profile` (31), `soapy_stream_format` (15), `soapy_antenna` and `soapy_clock`
    (63), `soapy_settings` (1023), `soapy_gains` (511), `dmr_lrrp_ports` (63),
    `dmr_udp_comp_ports` (399), and `[radioreference]` `username` (127) and `app_key` (63),
    in the config, an include or a profile, or a line too long to read that names one. The
    log names the key, never its value; a start stops with exit status 1, a live load
    applies nothing, the API's `config_apply` refuses the key, and `--validate-config`
    reports an error; `if_device` refuses the config the same way. Other keys refuse a
    value too long in their own way, with a warning: `rtl_freq`, the I/Q stream fields
    (`iq_host`, `iq_rate`, `iq_format`, `iq_freq`), the rdio-scanner URL and key, and the
    paths keep their previous value; `rtl_serial` drops the serial and refuses the RTL-SDR
    input until it is fixed; `if_freq` holds a value the IF audio input refuses to start
    with.
  - Integers (parsed with `strtol`).
  - Booleans (`true` / `false`, `yes` / `no`, `on` / `off`, `1` / `0`).
  - Paths (support `~` and `$VAR` expansion).
  - Frequencies (support K/M/G suffix, e.g., `851.375M`).

Design principles:

- **Whitespace is ignored** around keys, the `=` sign, and values.
- **Case-insensitive booleans** (e.g., `True`, `YES`, `0`).
- **Unknown sections/keys are ignored** during normal startup; `--validate-config`
  reports them as warnings.

Example:

```ini
[input]
source = "rtl"              # pulse / rtl / rtltcp / soapy / airspy / file / tcp / udp / iqtcp / iqudp / ifaudio
rtl_device = 0
# rtl_serial = "00000001"   # or name the dongle by its USB serial; wins over rtl_device
rtl_freq = "851.375M"       # supports K/M/G suffix or raw Hz

[output]
backend = "pulse"           # pulse / null
frontend = "terminal"       # none / terminal

[alerts]
enabled = false             # map to -a / call alert toggle
voice_start = true
voice_end = true
data = true

[trunking]
enabled = true
chan_csv = "~/dsd-neo/dmr_t3_chan.csv"   # path expansion supported
group_csv = "$HOME/dsd-neo/group.csv"
src_csv = "$HOME/dsd-neo/src.csv"         # source radio ID names (and optional radio policy)
p25_bandplan_csv = "~/dsd-neo/p25_bandplan.csv"
allow_list = true

[mode]
decode = "auto"             # auto / p25p1 / p25p2 / dmr / nxdn48 / ...
dmr_mono = false             # true enables the single-slot DMR decoder
```

---

## Path Expansion

Configuration values of type `PATH` support shell-like expansion:

- `~` expands to the user's home directory (`$HOME` on Unix,
  `%USERPROFILE%` on Windows).
- `$VAR` expands to environment variable `VAR`.
- `${VAR}` expands to environment variable `VAR` (braced form).
- Missing variables expand to empty string (no error).
- A config file's path (and an include's) is expanded once: a variable whose value holds `$NAME` or `~` names a file
  with that text in its name, so the file a start loads, or finds missing, is the file its exit autosave writes.
  `--validate-config` checks the same files.
- A config path that names a `DSD_NEO_*` variable (`$DSD_NEO_...` or `${DSD_NEO_...}`) gets no autosave, with a
  warning: dsd-neo sets some of those variables from the config itself, so at exit the path could name another file
  than the one loaded. It is still the session's config, which an explicit save writes.
- `--validate-config` and `--list-profiles` expand every path they read (the config's, its includes', its path keys')
  with the environment the start's config load read: a `DSD_NEO_*` value the config or the command line sets in the
  session (`--p25-p1-err-hold-pct 67` sets `DSD_NEO_P25P1_ERR_HOLD_PCT`) does not change which files they read, so
  they read the files the load read. Limit: a variable an embedding host changes for the whole process while a start
  runs is read as it is when they run.
- An explicit config path (`--config` or `DSD_NEO_CONFIG`) is kept as given for the autosave, so one longer than 1023
  bytes is refused at the start (`Config path is too long (at most 1023 bytes)`). A start reads `DSD_NEO_CONFIG`
  once and uses that value for every check and for the load. Limit: the Qt and Android start checks leave its length
  to the start (the apps never set it).

Path expansion is applied to:
- Explicit config paths passed through `--config`, a single positional
  `*.ini`, `DSD_NEO_CONFIG`, and interactive config load/save prompts
- `[input] file_path`
- `[trunking] chan_csv`
- `[trunking] group_csv`
- `[trunking] src_csv`
- `[trunking] p25_bandplan_csv`
- `[trunk_scan] targets_csv` and `targets_csv_2` … `targets_csv_8`
- `[logging] event_log`
- `[logging] frame_log`
- `[logging] p25_sm_log`
- `[recording] per_call_wav_dir`
- `[recording] static_wav`
- `[recording] raw_wav`
- Include directive paths

---

## Profile Support

Profiles allow defining multiple named configurations in a single file.
Use `--profile NAME` to activate a specific profile.

### Syntax

Profiles are defined using `[profile.NAME]` sections with dotted key syntax:

```ini
[input]
source = "pulse"

[mode]
decode = "auto"

[trunking]
enabled = false

[profile.p25_trunk]
# Dotted syntax: section.key = value
mode.decode = "p25p1"
trunking.enabled = true
trunking.chan_csv = "~/p25/channels.csv"

[profile.local_dmr]
input.source = "rtl"
input.rtl_device = 0
input.rtl_freq = "446.5M"
input.rtl_gain = 30
mode.decode = "dmr"

[profile.scanner]
mode.decode = "auto"
output.frontend = terminal
```

### Usage

```bash
# Load base config
dsd-neo --config config.ini

# Load base config with profile overlay
dsd-neo --config config.ini --profile p25_trunk

# List available profiles
dsd-neo --config config.ini --list-profiles
```

The terminal Config menu also supports `Load profile...`, which lists profiles from
the active config path and applies the selected overlay to the running session.

Both lists show each profile once: sections whose names differ only in ASCII letter case are one profile (all of
them apply, in file order) and are listed by the first spelling. Each shows 32 at most; past that, `--list-profiles`
adds `(N more not shown: this list holds 32 at most)` and the chooser's status line says `N more not shown`; load one
of those with `--config PATH --profile NAME`. N counts the
`[profile.NAME]` sections left out, so a profile spelled twice past the list counts twice. `--validate-config` composes at most 64 profiles (each reopens the file) and
reports an error for the sections it did not check, so such a file never validates as OK.

### Behavior

- Base config is loaded first.
- Profile keys override base config values.
- `--profile NAME` reads the profile from the config the start loads: `--config [PATH]` or `DSD_NEO_CONFIG`. With
  neither, the start stops (exit code 1) before anything runs, `-h` and the one-shots included: `--profile (argument
  N): needs a config file to read the profile from; add --config [PATH] or set DSD_NEO_CONFIG`. The Qt app and the
  Android app refuse such extra options in their start check, before a session is stopped or a receiver taken.
- If the profile is not in the config, the start stops: `Profile NAME not found in config file PATH`. A config that
  did not load is never reported as a missing profile: one that is not there says `does not exist`; one that is there
  but did not open (a folder, a file that is not regular, no permission), has a `version` other than 1, or could not
  be read says `could not be read (see above)`, after the loader's own line naming the file and why.
- Every `--profile` on the command line must name a section a config can have: at most 55 bytes, no `]` or line feed,
  no white space at the end (a header's name is trimmed). Another is refused before anything runs, by its position,
  never its text. A name may start with white space, hold a tab, `=`, `#`, quotes or UTF-8, and start with `-`.
- With `--profile`, `--validate-config` checks the config the profile loads from: give it no path, or the config's
  path written exactly as `--config` (or `DSD_NEO_CONFIG`) has it. Another path, or any path when the profile comes
  from the default config, is refused before the load (`--validate-config (argument N): with --profile it checks the
  config the profile loads from; ...`). A missing profile fails the validation run as it fails a start.
- A config naming a device the loader refuses (see "Value Rules") stops a `--profile` start even with
  `--validate-config`: the profile asked for did not load.
- Profile sections do not affect base loading (they are skipped unless
  `--profile` is specified).
- A name read from the file (`--list-profiles`, the terminal's Load profile, its status line, the "Profile loaded"
  notice, `--validate-config`'s lines) is shown with each control character as `?`; the name looked up is the
  file's own.

---

## Include Directive

Config files can include other files using the `include` directive:

```ini
# Main config file
include = "/etc/dsd-neo/system.ini"
include = "~/.config/dsd-neo/local.ini"
include = "site-overrides.ini"  # relative to this config file's directory

[input]
source = "rtl"  # overrides anything from includes
```

### Rules

- Include directives must appear **before** any section headers.
- Paths support expansion (`~`, `$VAR`, `${VAR}`).
- Three include hops are accepted (root → level 1 → level 2 → level 3, four
  files total). Runtime loading skips a deeper include and continues with the
  including and root files; `--validate-config` reports the excess depth.
- Optional includes that are missing, unreadable, empty, unresolvable, or use
  an unsupported persisted version are skipped during normal startup so they
  cannot discard the root configuration. `--validate-config` still reports
  these problems as errors.
- An include whose path is longer than 1023 bytes, as written or once resolved
  (expanded, and joined to the including file's folder when it is relative), is
  invalid: it is skipped with a warning naming the file and line, never opened cut
  to a path that names another file, and `--validate-config` reports it as an error.
  An include that cannot be resolved for another reason is skipped with the same
  warning.
- Circular includes are detected and silently skipped.
- Included files are processed first; main file values override includes.
- Profile sections in included files are ignored (profiles are only read
  from the main config file).

---

## Config Discovery and Locations

Config loading is **opt-in**. By default, no config file is loaded unless
explicitly requested.

### Enabling Config

- CLI: `--config` (uses default path) or `--config /path/to/config.ini`. `--config=PATH` is no form dsd-neo takes: it
  is refused (exit code 1), as is `--validate-config=PATH`.
- Convenience: `dsd-neo /path/to/config.ini` (single positional `*.ini`) is treated as `--config /path/to/config.ini`.
- Environment: `DSD_NEO_CONFIG=/path/to/config.ini`
- Explicit paths may be absolute, relative to the current working directory, or use `~`/environment expansion.

`--no-config` is still accepted from older command lines, but it does nothing: dsd-neo prints a NOTICE saying so. To
start without a config, leave out `--config` and any `.ini` argument, and unset `DSD_NEO_CONFIG`.

When multiple config-path sources are present, explicit CLI paths win:

1. `--config PATH` or a single positional `*.ini`
2. `DSD_NEO_CONFIG`
3. Default path, only when bare `--config` is passed and no environment path is set

If the file cannot be read or parsed:

- Log a warning (path + reason): a file that is not there says `Config file PATH does not exist yet` (when the
  autosave may create it) or `does not exist`; one that is there but did not open, or has another `version`, is named
  with why (`Config: PATH could not be opened (permission denied); the config is not loaded`). An included file that is
  missing, does not open or has another `version` is skipped whole, with everything it includes, and the load goes on.
- Proceed without applying any user config values (defaults + env + CLI).
- If config loading was enabled (`--config` or `DSD_NEO_CONFIG`) and the file is not there, autosave stays enabled for
  decode runs and the effective settings may be written on exit (this creates the file), once the run has processed
  its input (a start that fails creates none). A file that is there but did not
  load (a read error, a `version` this build does not know, a file it may not open) is left as it is: autosave is
  turned off for the run, with a warning, so the exit does not replace it with the session's settings.
- If `--profile NAME` is specified and that profile is missing, or its config did not load, startup fails instead of
  falling back silently (see "Profile Support").

### Default Path

When `--config` is passed without a path argument, the default per-user
config location is used:

- On Unix-like systems:
  - If `$XDG_CONFIG_HOME` is set:
    - `${XDG_CONFIG_HOME}/dsd-neo/config.ini`
  - Else:
    - `${HOME}/.config/dsd-neo/config.ini`
- On Windows:
  - `%APPDATA%\dsd-neo\config.ini`

If the default file does not exist, it will be created when settings are saved
(DSD-neo autosaves on exit whenever config loading is enabled and the config loaded or was not there, and the run
processed its input).

### When the exit autosave writes nothing

The exit autosave writes the session's settings only when the run got as far as processing its input: the live
decoder's first pass, the first MBE frame played (`-r`), the M17 decoder's first receive past its UDP bind, the M17
stream encoder's first audio block read (a Pulse input once a sample arrives), the M17 packet encoder past its UDP
setup, or the BERT generator's start (issue #1024).
A start that fails before that (an input file that is not there, a device that does not open, a replay whose metadata
does not read, an import that fails, a frontend that does not start) exits with status 1 and leaves the config file
byte for byte as it was, its comments included; a missing config stays missing. So does a start stopped before the
decoder's first pass, and a `-r` playback that plays no frame. A `-r` playback with a file that is not there, cannot be
read, is empty or holds no voice frame the reader plays exits with status 1 (the other files still play); a Stop exits
with status 0, or 1 after a file that failed. The autosave rule is the same either way: it follows whether a frame
played, not the exit status, so a playback whose files all failed leaves the config as it was, and one that played a
frame and then met a failed file still autosaves. The log says `NOTICE: Configuration not autosaved: the session processed no input, so <path> is
left as it is.` A run that processed its input and then failed (a receiver lost mid-run) still autosaves: settings
changed during the session are kept.

The exit autosave is also held while a config file load the session started has not applied (terminal Config >
Load or Load profile): one refused where the file is read (a `version` this build does not know, a refused device
name, a file that is not there), one the decoder refuses (`Config not applied: ...`), one that cannot read the file's
profile list, or one still queued when the session ends. The refused file is often the session's own autosave file,
which Config > Load offers, edited by the operator; the hold leaves it, and every other config file, as it is, whatever
is said about it. What is said depends on where the load stopped: a file that did not read says `Failed to load config
(exit autosave held, see log): <path>` (`Failed to load profile (...): <name> from <path>`, `Failed to read profiles
(...): <path>`) and logs `Config: <path> did not load. The exit autosave is held, ...`; a load the decoder refused
while autosave is on says `; exit autosave held (see log)` after its reason and logs the same; a load still queued at
the end says nothing of its own. A later load that applies in full, or Save as / Save as default config (which name
the file the session then autosaves to), releases the hold; Save current writes its file and keeps the hold. At exit,
with autosave on, the log says `NOTICE: Configuration not autosaved: a config load did not apply, so <path> is left as
it is.` A refused load of a
file other than the autosave file holds the autosave too: the rule does not compare paths. The hold is for loads of a
config file; a config the control API's `config_apply` hands over that is refused before it changes anything holds
nothing (it names no file), and the API's `config_metadata_set` does not release a hold.

During an I/Q replay that keeps a receiver's IF audio `[input]` for its saves, the exit autosave is also held while the
config the session would save is one a save refuses: the replay runs a width, mode or DSP bandwidth that `[input]`
cannot carry (see `source = "ifaudio"`). This hold is its own: a load that applies does not release it, and a change
that fits releases only it. At exit, with autosave on, the log says `NOTICE: Configuration not autosaved: the [input]
this replay saves cannot carry the session's analog monitor (see the warning above), so <path> is left as it is.`

A config loaded into a running session (terminal Config > Load, Qt, the API `config_apply`) cannot change what only
startup sets: the frontend, `[trunk_scan] enabled`, `[trunking] chan_csv`, an Airspy input chosen over audio input, and
under a running trunk scan its lists (`targets_csv`, `targets_csv_N`, `lists_off`), `idle_dwell_ms` and
`activity_hold_ms`. The session keeps running the
values it started with, the status line says a restart is needed, and every save (the exit autosave included) writes
the loaded values, so the next start runs them.

A config whose next start the trunk-scan rules below would refuse (a global `chan_csv` or `p25_bandplan_csv`, or the
`-Y` scanner with trunking off, beside an enabled trunk scan, or a trunk scan without `targets_csv` or with lists that
break the list rules below) is not applied at
all, and the status line gives the rule; a rule the session's own save already breaks does not refuse a config that
keeps it or fixes it. The same rules refuse a channel-map or P25 band-plan import, the `-Y` scanner toggle and a
RadioReference import while a trunk scan waits for the next start. A config whose new input does not start is rolled
back to the input that ran, and like a refused one ("Config not applied") it leaves nothing waiting for the next start.
The device error such a failed open reports does not end the session with exit status 1 once an input opens again (the
input put back, or a later one); a receiver that ended or a stream that failed still does.
A value waiting for the next start, an earlier config's or this config's own, that would then sit beside something the
session keeps (the scanner, a paused `-Y` scan, a band plan) in a way the next start refuses is dropped, and the status
line and log say so. Two startup refusals are not checked here, because the saved config alone cannot tell: a trunk
scan needs an RTL-family input or rigctl tuning (`-U`, which no config key holds), and `frontend = terminal` needs a
build with the terminal UI.

A config loaded while a radio runs (an RTL-SDR, rtl_tcp, Airspy or SoapySDR device, or an I/Q stream or replay) whose
`[input]` selects Pulse, file, TCP or UDP audio is not applied at all, since a loaded config never switches the input
type: the status line says `Refused: this config selects Pulse audio while the radio runs; use Switch source, or stop
the receiver first`, and the receiver and any I/Q capture run on untouched. Open that input with Switch source, or
stop the receiver, then load the config. A receiver's IF audio input is the exception: running or stopped, its own
rule answers (`Refused: IF audio settings change only at a restart`, see `source = "ifaudio"` below). An `[input]` for the running radio applies live (an RTL-SDR source without
`rtl_freq` applies its settings only), and one naming another radio input reopens the receiver on it.

An I/Q stream input (`source = "iqtcp"` or `"iqudp"`, or `-i iqtcp:` / `-i iqudp:`) decodes the one channel another
program sends, and nothing can retune it (issue #743). So `[trunking] enabled`, `[trunking] scanner` and
`[trunk_scan] enabled` cannot be on beside one, by one rule everywhere:

- `--validate-config` reports each as an error (`trunking.enabled cannot be used with an I/Q stream input; it decodes
  only the channel the sending program streams`).
- Startup stops with exit status 1, before anything connects, when the input that starts is a stream and the loaded
  config's own setting is on, even when the command line would have turned that setting off for this run:
  `[trunking] enabled: an I/Q stream cannot retune; it decodes only the channel the sending program streams. Turn
  [trunking] enabled off in the config file, or start without that file (no --config, no .ini file argument, and
  DSD_NEO_CONFIG unset).` This holds for a config loaded through `DSD_NEO_CONFIG` too.
- A config loaded into a running session that would leave a stream beside one of them is not applied, whether it
  changes the input, the trunking keys or both, and so is a switch back to a remembered stream while one is on.
- A config that names a stream `[input]` while a `-Y` scan or trunk scan runs is not applied either. The log says
  `Config not applied: an I/Q stream input cannot run a scan; stop the scan first.`, and the status line
  `Config not applied: stop the scan first`.

Terminal Config > Load points the autosave at the file it loads, and a profile load turns the autosave off, only once
the config is applied; a load that is not applied leaves the autosave target as it was and holds the exit autosave
(see "When the exit autosave writes nothing"), so exit writes no config file.

A load (a profile load, or a config applied over the control API) that does not apply in full turns autosave off for
the rest of the session, as a profile load does. One whose audio input does not open, such as a two-channel WAV,
applies the rest of the file and keeps the input that ran before, if it can (`Config loaded except its input, which did
not open; autosave off for this session (see log)`); the command fails, and the log says which input, if any, runs. One
whose recording file, Pulse output or radio input fails says that failure on the status line with `; autosave off for
this session` after it; the radio input's is the one shown when the output fails too. When the input and another part of the same load both fail, the status line says both
(`Config loaded except its input and other failed settings; ...`), and the log has each reason. A restart-only
setting the load staged still waits, and the status line and log say so beside it. The session then runs a mix that
no file holds, so the exit autosave writes nothing: neither the previous autosave file nor the file loaded (the same
file when it was a reload). Nothing turns autosave back on during the session: not a later load that applies in full,
nor a save. Save, Save as, Save as default config and the API's `config_metadata_set` still write or name the file the
user picks; autosave stays off until the next start. The same holds when a config applied and something of it was put
back after it: the rigctl peer refused its analog width, a scan scope did not resume, or, while an I/Q replay runs, its
`[input]` could not be kept for the replay's save (issue #1024). Once a config file has loaded in a session, any
receiver refusal that puts a mode or width back (refused at once or where the request landed, during a scan row's
resume or not) turns autosave off for the session too: the setting put back may be the file's, and no request says
whose change it carries, so a refused manual edit after a load counts as well (the log says autosave is off; the status
line keeps the receiver's reason). Exiting while such a request is still unanswered writes the configured values,
which are the ones the file set. A load the
decoder refuses before it changes anything leaves autosave on its target and holds the exit autosave, so the refused
file, often the session's own autosave file, is left as edited (issue #1024).

A frequency entry, a tuner release (Qt/Android **Explore from here**, the API's `tuner_release`) and `y` under a trunk
scan pause a scan instead of stopping it (issue #671; see `docs/cli.md` and `docs/trunk-scan.md`); an entry on a row of
the scan holds it there instead (issue #644), and no save writes that hold. A save made while a
scan is paused writes the scan as configured, so the next start runs it from the beginning: `[trunking] scanner = true`
for a paused `-Y` scan, and for a paused trunk scan `[trunk_scan] enabled = true` with the configured trunking setting
(`[trunking] enabled`), not the one a parked target ran. A `-Y` scan stopped with `y` saves `scanner = false`. A config
loaded over a paused `-Y` scan settles it last: without a `[trunking]` section the pause stays, trunking on (`enabled =
true`) or `scanner = false` stops the scan, `scanner = true` resumes it, and a config whose input does not start keeps
the pause. Under a trunk scan, running or paused, a loaded `[trunking] enabled = true` becomes the configured setting,
which the scan puts back at shutdown and a save writes. A loaded `enabled = false` leaves that setting as it was, as it
leaves trunking on in any other session: only `[trunking] scanner = true` takes the tuner from trunking, and that is
refused beside a trunk scan.

Autosave is disabled when an explicit `--profile NAME` is loaded successfully, because saving the effective config would
write the profile overlay's values into the base sections. Any save (the exit autosave, or a save from the terminal menu
or the app) writes the session's settings and keeps the file's `[profile.NAME]` sections as they are, byte for byte, as
the loader reads where each section starts and ends. A save fails and leaves the file as it was when the file is there
but cannot be read, when a write falls short, or when a setting holds a line break that would read as a profile header.

A save writes every text value quoted (`key = "value"`), and only a value the loader reads back as it is (issue #1027):
a value holding a line break, or a `"` that leaves a `#` or `;` outside the quotes on the written line (`x"#y`, which
would read back as `x`), cannot be written, and neither can a path key's value (`file_path`, the `[trunking]` and
`[trunk_scan]` CSV paths, the log paths, `per_call_wav_dir`, `static_wav`, `raw_wav`) holding a `$VAR`, `${VAR}` or a
`~` path component, which the loader would expand into another path, or an `rtl_serial` the serial rule refuses (one set
by a program through the API; a serial refused at load saves as its marker, below). Nor can an input value longer than
its key holds, which the session runs whole: a `-i` file path over 1023 bytes, a SoapySDR argument string over 255, an
rtl_tcp or TCP host over 127, a UDP address over 63, an RTL-SDR frequency field over 63 (unless the session tuned to a
frequency it holds as a number, which the save writes instead). The save fails, the log naming the key (never its value,
which may be a credential), and leaves the file as it was (the exit autosave too, with a warning); `--print-config`
leaves the key out, saying so. Values written by name (`decode`, `digital_resample`, the squelch mode) read back as the
policy they name. Numbers are written at the precision their key's writer uses (`input_warn_db` to one decimal place,
for example), which is not always the precision they were set with. An Airspy `[input]` whose `airspy_serial` was
refused at load saves `airspy_serial = ":"`, a serial the loader refuses again, so the Airspy input stays refused until
the config names its serial, as `rtl_serial` does.

An input switch in the terminal UI (Input > Switch source, Replay last, Stop replay, a TCP connect) names the input it
opened the way `-i` and `[input]` spell it (`udp:127.0.0.1:7355`, `tcp:host:port`, `pulse:<device>`, a file path), so
autosave records the input that runs. A switch to an audio input keeps the radio spec it replaced only for the session's
own `RTL-SDR` row; it is not saved. A file the switch opened by its `-i` extension rule (`.raw`/`.sym` as symbol
streams, `.bin` as a capture) is saved by its path, so startup opens it the same way.

An I/Q replay (`--iq-replay`) has no `[input]` form. A session that runs one saves (the exit autosave, Save,
`--print-config`) the `[input]` of the config it loaded, exactly as loaded (but with no squelch key while
`--squelch-analog-default` stands, see `rtl_sql_mode`), or no `[input]` when it loaded none. When
that `[input]` is an I/Q stream (`iqtcp` or `iqudp`), the save writes `[trunking] enabled`, `[trunking] scanner` and
`[trunk_scan] enabled` off, even if the replay ran trunking or a scan (`-T`, `-Y`, `--trunk-scan`): the next start of
the saved file runs the stream, which cannot run beside them. A config file loaded during the replay (Config > Load) whose `[input]` leaves the replay running is saved in its place. A
config patch (the API's `config_apply`) changes only the `[input]` keys it names: one that sets `input_warn_db` alone
keeps the saved source and its endpoint, and the `digital_resample` policy the replay runs. A config applied while
the program runs (a patch, or Config > Load) whose `[input]` does not name `digital_resample` keeps the policy that
runs (a loaded file's `[input]` that replays save in its place names that policy). One that names another policy
restarts a running RTL-SDR, rtl_tcp, SoapySDR or Airspy receiver on it (see the
table of what applies when, under `[analog]`), and is refused whole while
an I/Q replay, a raw I/Q stream or the IF audio input runs, as those streams take the policy only when they open (a
config that also moves the I/Q stream to another endpoint is refused too): it takes effect at a restart, or with a
config that replaces the replay or I/Q stream by such a receiver. A config without an `[input]`, or one that is not applied, keeps the saved one.
Once the session leaves the replay, it saves the input it runs again; the RTL-SDR row that returns it to the replay
keeps saving the input it left. An input running a value its key cannot hold whole, such as a `-i` path over 1023
bytes, has no `[input]` the replay could save: the row refuses to return to the replay from it, naming the key, and the
input runs on. An `[input]` no config can start (a file input whose `file_path` is an `iqreplay:...`
spec) is never kept for a save, and `--validate-config` reports such a `file_path` as an error. A config patch that
would leave the saved `[input]` one no config can start (a sourceless `file_path = "IFAUDIO"` over a saved file input,
or `source = "file"` over a saved Pulse input that kept such a `file_path`) is refused whole before any of it applies,
naming the reason (`Config not applied: [input] file_path is an IF audio input ...`); so is one that would make a
refused `rtl_serial` or `airspy_serial` the device the saved `[input]` opens (`source = "rtl"` over a saved file input
that held a refused serial, or a sourceless refused `airspy_serial` over a saved Airspy). A serial refused already
stays through a patch that does not touch it, and a patch that names its own device replaces the replay. A bare `-i tcp` or
`-i udp` is saved as the `tcp` or `udp` source it opens (the session's endpoint, `localhost:7355` or `127.0.0.1:7355` by
default).

An I/Q stream (`-i iqtcp:` or `-i iqudp:`) is saved as its own `iqtcp` or `iqudp` source, its fields as it runs them
(`iq_rate` and `iq_freq` in Hz), with `rtl_bw_khz`, the squelch keys and `rtl_volume`, but no gain, PPM or frequency
key. A `file_path` that holds an `iqtcp:`, `iqudp:`, `iqreplay:` or `ifaudio` spec, its scheme in any case, is an
error for `--validate-config`: a file input cannot start one. A start whose input is the config's refuses it too, with
exit status 1, before any input opens and saving nothing; `./ifaudio` is a file. The same holds for a `file_path`
that starts with `-` (issue #1037): `-` alone is stdin, as `-i -` is, and anything else starting with `-` names no input
(write the file as `./-name`); a config applied while dsd-neo runs (the terminal's load, the API's `config_apply`)
refuses `-` too, since only a start can read stdin. The other path keys (`event_log`, `static_wav`, the CSV paths and
the rest) are taken as written, a leading `-` included: the command line refuses such a value, but a live setting (the
terminal's event log, recording or per-call folder fields) can still set one, and a save keeps it. The files and
folders the output keys name (`static_wav`, `raw_wav`, `per_call_wav_dir`, `event_log`, `frame_log`, `p25_sm_log`), like
those the command line names, open only when the run starts, so a refused start leaves them as they were (see
"Recording & Files" in `docs/cli.md`, issue #1023).

---

## Precedence Rules

For the keys covered by this user config system:

1. **Built-in defaults**
2. **User config file** (explicit or default path, when enabled)
3. **CLI arguments** (highest priority)

Environment variables are separate advanced runtime knobs (some CLI flags set
`DSD_NEO_*` variables). Most are not persisted in the user config file, but a
small subset is exposed as config keys for convenience: `[input] auto_ppm`,
`[dsp] iq_balance` and `[dsp] iq_dc_block`. At the start an option wins over an
exported variable, and either wins over the key. While DSD-neo runs, the last
change wins: a config loaded then sets each of these keys it names, over a menu
choice, an option or an exported variable, and the running receiver takes it
without a restart. A key the config does not name keeps the setting that runs.

---

## Configuration Reference

**[input] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `source` | ENUM | Input source type (`pulse|rtl|rtltcp|soapy|airspy|file|tcp|udp|iqtcp|iqudp|ifaudio`) | `pulse` |
| `pulse_source` | STRING | PulseAudio source device, up to 511 bytes (a longer one refuses the whole config) | (empty) |
| `pulse_input` | STRING | Deprecated read alias for `pulse_source` | (empty) |
| `rtl_device` | INT (0-255) | RTL-SDR device index. Indexes follow USB enumeration and can change between boots; `rtl_serial` names a dongle that keeps its place | `0` |
| `rtl_serial` | STRING | The RTL-SDR's USB serial, exactly as `dsd-neo --rtl-list` shows it (case and spaces count; no prefix match). It wins over `rtl_device` and builds the spec `rtl:serial=<sn>:...`, so a serial of digits (`1090`) stays a serial. Up to 127 printable characters with no `:` or `"` and no space at either end; always quote it (`rtl_serial = "00000001"`), since `#` and `;` outside quotes start a comment. A serial outside that rule is refused, never cut or trimmed: the load warns, `--validate-config` reports an error, a live apply is refused, and the RTL-SDR input does not start (it never opens `rtl_device`'s index instead); a save of such a config writes `rtl_serial = ":"`, which stays refused until it names the dongle. A save of a session writes the serial when the running spec names one, else `rtl_device`; a config naming both keeps `rtl_device` beside the serial through a save, as the fallback a cleared serial selects. Like the other `[input]` keys it builds the input only with `rtl_freq` set. Under a running I/Q replay, a patch naming `rtl_device` alone selects that index and drops a retained serial, and one naming neither key keeps it | (empty) |
| `rtl_freq` | FREQ | RTL-SDR frequency in Hz, or with a K/M/G suffix (`851.375M`). A number without a suffix is Hz, as in `-i`: the terminal `Frequency...` prompt's MHz rule does not apply here. A value of 64 characters or more is refused with a warning (`too long`) rather than cut, and the key keeps the value it had (unset unless an earlier line set it). Saving during trunking or scanning records the accepted tune target, not the startup frequency | `851.375M` |
| `rtl_gain` | INT (0-49) | RTL-SDR tuner gain: `0` is automatic (the tuner's automatic gain where it has one, plus the RTL2832U's digital AGC unless `DSD_NEO_RTL_AGC=0`), `1`-`49` a manual gain in dB run at the nearest step the tuner has (over rtl_tcp, the nearest step of the server's tuner, or the gain as written when the server's tuner is not one librtlsdr lists gains for; see `docs/cli.md`). A save writes the configured gain (`0` when it is automatic), and a load applies it like any other gain (an omitted key keeps the gain running). Loading a config applies its gain even when its `[input]` is otherwise the input that runs: the input restarts on the new gain at the frequency and DSP bandwidth it runs (a SoapySDR `[input]` too, whose spec names no gain; its own frequency and bandwidth wait for an `[input]` that reopens the device) | `0` |
| `rtl_ppm` | INT (-1000-1000) | Frequency correction. Not used under an `airspy` source, whose saves write none | `0` |
| `rtl_bw_khz` | INT (4, 6, 8, 12, 16, 24, 48 or 72) | DSP bandwidth (72 for TETRA) of every radio input: an `rtl` or `rtltcp` source halves its rate to it, and a `soapy` or `airspy` device's own rate is halved and resampled to it exactly; `--validate-config` warns about any other value, which runs at the default. Set under an `rtl`, `rtltcp`, `soapy` or `airspy` source, it is also the DSP bandwidth an `--iq-replay` started with this config plans its rate chain for, ahead of the bandwidth the capture's sidecar recorded (a decode-mode preset on the command line, such as `-fT`, replaces it); loaded into a running replay that it leaves running, it re-plans the replay (see `docs/iq-capture-replay.md`). Under an `iqtcp` or `iqudp` source it is the DSP bandwidth the stream's rate is planned to, and loaded into a running stream it re-plans it through a restart | `48` |
| `rtl_sql` | INT (-120-0) | Squelch threshold in whole dB; `0` switches squelch off (a disabled squelch is saved as `0`; the unset default is -110 dB, saved as `-110`; not saved while `--squelch-analog-default` stands, see `rtl_sql_mode`; the level beneath the default then comes back as Off, no squelch as -110 dB is). A save or `--print-config` writes a level that is not a whole dB from -120 to -1 (`--squelch -65.5`, a linear power) as the nearest one, an active level never as `0` (0 dB and above save as `-1`, under -120 dB as `-120`), and warns that it rounded (`The squelch level -65.50 dB is saved as rtl_sql = -66 ...`); before, a level was cut toward 0, so `-0.25` dB saved as `0`, off. The default a scan row's `--squelch-db` overrides and every row without one inherits; a save during a row override writes this default, not the row's value. Under `rtl_sql_mode = auto` or `noise` it is kept as the level a switch back to `level` returns to. The three squelch keys are read and written under the audio sources too (`pulse`, `file`, `tcp`, `udp`): a save writes them (off as `rtl_sql = 0`) unless `--squelch-analog-default` stands, and a load applies them only when the section sets one, so a config saved before audio input had a squelch leaves the running one alone, and an `rtl_sql` left in such a section by hand now applies | `0` |
| `rtl_sql_mode` | ENUM (`level`, `auto`, `noise`) | `level` gates on `rtl_sql`; `auto` is the [auto squelch](cli.md#auto-squelch---squelch-auto), which opens `rtl_sql_margin_db` over the noise floor the demodulator learns on each analog channel; `noise` is the [noise squelch](cli.md#noise-squelch---squelch-noise), which opens an FM channel at `rtl_sql_margin_db` of quieting (as auto on AM). Auto runs on radio inputs; noise runs on radio inputs and, from a reference it learns, on audio input ([noise squelch on audio input](cli.md#noise-squelch-on-audio-input)). Both are off on digital channels. Written only when it is not `level`; `--squelch` and a spec's `sql` field win over it. A section that sets any of the three squelch keys is an explicit squelch, which ends `--squelch-analog-default` for the session; that option has no key, and a save never writes the analog default: while it stands (no squelch set this session) the save writes none of the three keys, for any source, so the next start runs it again; once a squelch was set (an Off included) it writes the session's own ([cli.md](cli.md#analog-default-squelch---squelch-analog-default)) | `level` |
| `rtl_sql_margin_db` | INT (3-30) | The auto squelch's margin over the learned noise floor, or the noise squelch's quieting, in dB; written with `rtl_sql_mode = auto` or `noise` | `10` |
| `rtl_volume` | INT (1-3) | RTL monitor/non-symbol gain multiplier | `2` |
| `auto_ppm` | BOOL | Enable carrier/error-based RTL auto-PPM correction. Read under an `rtl` or `rtltcp` source; a config loaded while DSD-neo runs that names none keeps the setting | `false` |
| `rtl_auto_ppm` | BOOL | Deprecated read alias for `auto_ppm` | `false` |
| `rtltcp_host` | STRING | RTL-TCP hostname | `127.0.0.1` |
| `rtltcp_port` | INT (1-65535) | RTL-TCP port | `1234` |
| `soapy_args` | STRING | SoapySDR device selection args (from SoapySDRUtil `--find`/`--probe`) | (empty) |
| `soapy_profile` | ENUM | SoapySDR capability profile (`auto|generic|airspy|sdrplay|hackrf|lime|pluto|rtlsdr|uhd|sddc`) | `auto` |
| `soapy_stream_format` | ENUM | SoapySDR RX stream format (`auto|cf32|cs16`) | `auto` |
| `soapy_antenna` | STRING | SoapySDR RX antenna name | (empty) |
| `soapy_clock` | STRING | SoapySDR clock source name | (empty) |
| `soapy_settings` | STRING | SoapySDR driver settings (`key=value`, `rx:key=value`) | (empty) |
| `soapy_gains` | STRING | Named SoapySDR gain stages (`NAME:dB`) | (empty) |
| `soapy_bandwidth_hz` | INT (-1-20000000) | SoapySDR hardware bandwidth (`-1` profile/default, `0` driver auto) | `-1` |
| `digital_resample` | ENUM | Resample the digital FSK stream to the resampler target (`auto|on|off`; empty, or any other value, is `auto`, which resamples every rate below 48 kHz while the target is the default 48 kHz, and a device-forced one with no whole number of samples per symbol). Every source supports it, and a save always writes it, for every source, by the name of the policy it runs, `auto` included (`off"#` runs and saves as `auto`). At the start an `[input]` that names none runs `auto`; a config applied while the program runs keeps the running policy then, and one that names another policy restarts a running receiver on it | `auto` |
| `file_path` | PATH | Input file path (WAV/BIN/RAW/SYM; `-` is stdin, and an `m17udp:` spec from `-i m17udp` is saved here as the input it is) | (empty) |
| `file_sample_rate` | INT (8000-192000) | File sample rate (WAV/RAW). A WAV's header rate replaces it for that file, and the decoder's symbol timing is set for the rate the file opens at | `48000` |
| `tcp_host` | STRING | TCP PCM input host | `127.0.0.1` |
| `tcp_port` | INT (1-65535) | TCP PCM input port | `7355` |
| `udp_addr` | STRING | UDP bind address | `127.0.0.1` |
| `udp_port` | INT (1-65535) | UDP port | `7355` |
| `iq_host` | STRING | I/Q stream (`iqtcp`, `iqudp`): the TCP server to connect to, or the address to bind for UDP | `127.0.0.1` |
| `iq_port` | INT (1-65535) | I/Q stream port | `1234` |
| `iq_rate` | STRING | I/Q stream sample rate, complex samples per second: whole Hz, or with a `k` or `M` suffix (`48k`), from 8000 to 3200000. Saved in Hz | `240k` |
| `iq_format` | ENUM | I/Q stream sample format (`cu8|cs8|cs16|cs32|cf32`), interleaved I then Q, little-endian | `cs16` |
| `iq_freq` | FREQ | I/Q stream receiver (centre) frequency, in Hz or with a K/M/G suffix; empty when unknown. Saved in Hz. Nothing is tuned to it; TETRA needs it to tie trunked calls to their allocations | (empty) |
| `if_device` | STRING | IF audio input (`ifaudio`): the sound card input by its whole name, as `-O` lists it; empty for the system default input. Held as `pulse_source` is: one longer than 511 bytes, or on a line too long for the loader, refuses the whole config, and a save of a name the INI cannot hold back unchanged fails. Limit, as for `pulse_source`: a key that starts past the first 8191 bytes of its line is not seen, and the line is ignored like any other overlong line | (empty) |
| `if_freq` | FREQ | IF audio input: the frequency the receiver is tuned to, in Hz or with a K/M/G suffix; empty or `0` when unknown. Saved in Hz | (empty) |
| `if_hz` | INT | IF audio input: the centre of the receiver's IF output in Hz (a `k` suffix reads too); it must leave 8 kHz of channel at the sound card's 48 kHz | `12000` |
| `if_spectrum` | ENUM | IF audio input: the IF's orientation against RF (`upright|inverted`) | `upright` |
| `if_channel` | ENUM | IF audio input: the channel the IF is read from (`mix|left|right`; `mix` averages both) | `mix` |
| `input_warn_db` | DOUBLE (-200-0) | Low input-level advisory threshold in dBFS. An ordinary load moves a value outside the range into it without a word and ignores one that is no number (`nan`: the default stays); `--validate-config` warns about the first and fails on the second. Saved with full precision (`-40.05`), an integral value as `-55.0`. The command line's `--input-level-warn-db` refuses both instead | `-40.0` |

**[output] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `backend` | ENUM | Audio output backend (`pulse|null`) | `pulse` |
| `pulse_sink` | STRING | PulseAudio sink device, up to 511 bytes (a longer one refuses the whole config) | (empty) |
| `pulse_output` | STRING | Deprecated read alias for `pulse_sink` | (empty) |
| `frontend` | ENUM | Frontend implementation (`none|terminal`); deprecated `native` values load as `none`. The command line's `gui` is no value here: the desktop window is chosen before a config is read | `none` |
| `terminal_mouse_wheel` | BOOL | Terminal mouse wheel steps channels while a `-Y` or `--trunk-scan` list runs (Menu -> Display -> Mouse wheel steps channels) | `false` |
| `ncurses_ui` | BOOL | Deprecated read alias; `true` selects `terminal`, `false` selects `none` | `false` |

**[mode] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `decode` | ENUM | Decode mode preset | `auto` |
| `dmr_mono` | BOOL | Enable the single-slot DMR decoder without changing `decode` | `false` |
| `dmr_lrrp_ports` | STRING | Extra UDP ports decoded as DMR LRRP, comma-separated, at most 8 (same as `--lrrp-extra-port`; a CLI list replaces this one) | (empty) |
| `dmr_udp_comp_ports` | STRING | UDP ports linked to the manufacturer-specific DMR compressed-UDP port indices 95-127, comma-separated `<index>=<port>` pairs such as `"97=4005,98=4007"`; one port per index, a bad entry is skipped with a warning (same as `--dmr-udp-comp-port`; a CLI list replaces this one) | (empty) |
| `edacs_addressing` | ENUM | EDACS addressing mode, without changing `decode`: `none` (ProVoice alone, as `-fp`), `standard` (as `-fh`) or `extended` (as `-fe`). Wins over `edacs_ea` when both are present | (unset) |
| `edacs_ea` | BOOL | Older form of `edacs_addressing`, read only when that key is absent: `true` is extended addressing, `false` standard | `false` |
| `edacs_esk` | BOOL | Apply the EDACS ESK `0xA0` scrambling mask, without changing `decode` | `false` |
| `demod` | ENUM | Demodulator path | `auto` |

**[trunking] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `enabled` | BOOL | Enable trunking | `false` |
| `chan_csv` | PATH | Channel map CSV, imported at startup; a config applied to a running session keeps the map it loaded, says a restart is needed, and saves the new path for the next start | (empty) |
| `group_csv` | PATH | Group list CSV, imported at startup whether or not trunking is enabled (as `-G` is). With trunking or trunk scan on, a file that does not load stops the start; with trunking off the start goes on with a warning, and dsd-neo writes nothing over the file: a missing file is created by the first saved change (one that appears there with rows first is not overwritten), and a file that cannot be read or has no usable rows is not saved to | (empty) |
| `src_csv` | PATH | Source ID list CSV (`--src-csv`; names, optional radio policy columns; loads regardless of trunking) | (empty) |
| `p25_bandplan_csv` | PATH | P25 band plan CSV (`--p25-bandplan`; see `docs/csv-formats.md`) | (empty) |
| `allow_list` | BOOL | Use as allow list | `false` |
| `tune_group_calls` | BOOL | Follow group calls | `true` |
| `tune_private_calls` | BOOL | Follow private calls | `true` |
| `tune_data_calls` | BOOL | Follow data calls | `false` |
| `tune_enc_calls` | BOOL | Follow P25 encrypted grants without key-aware lockout; `false` silently classifies and follows only usable matching keys | `true` |
| `persist_tg_lockouts` | BOOL | Save quick `!`/`@` and Qt/Android **Lock out** actions to the configured global groups file; `false` keeps temporary avoids in memory and labels the Qt/Android button **Avoid TG**. **Skip** is unaffected | `true` |
| `scanner` | BOOL | Use the channel map as a conventional scanner (`-Y`) instead of following a control channel. A save writes `true` for a scan the operator paused, so the next launch runs it | `false` |
| `scan_voice_only` | BOOL | Step `-Y`/conventional scan on unless decoded voice holds the row | `false` |
| `scan_skip_silent` | BOOL | Leave a silent conventional trunk-scan target or `-Y` row as soon as a quick signal check finds it silent (`--scan-skip-silent`; session-wide, never a row option; see [Skipping silent channels](trunk-scan.md#skipping-silent-channels)) | `false` |
| `scan_skip_silent_ms` | INT (0, 10-500) | Experts: how long the skip-silent check reads a channel (`--scan-skip-silent-ms`; session-wide). `0` is the calibrated reading, 9 slices of 10 ms (90 ms or a little more, by sample rate); other values round up to whole 10 ms slices. Fewer than nine slices (settings 10-80 ms) are not calibrated: a weak or fading signal can read silent and be skipped; DMR-capable channels are read for at least 6 slices; more than nine slices (settings over 90 ms) skip less often. Any other value is refused. See [Reading length (experts)](trunk-scan.md#reading-length-experts) | `0` |
| `scan_voice_qualify_ms` | INT (100-600000) | Window after sync in which voice must appear or the scan moves on | `1000` |
| `scan_voice_hold_ms` | INT (100-600000) | Time to stay after the last voice frame | `2000` |
| `scan_max_visit_ms` | INT (0-3600000) | Maximum time on one `-Y`/trunk-scan target per visit; can cut an ongoing call short; `0` disables, else `1000..3600000` | `0` |
| `p25_prefer_candidates` | BOOL | Prefer learned P25 control-channel candidates when hunting (`-^`) | `false` |

Loading a configuration during a session with a different `group_csv` imports that file before making it the
save destination. If the import fails, the configuration is rejected and the previous list and destination stay
in place. An unchanged path preserves temporary avoids and unexpired call skips. During scan-row visits, this
updates the global list while retaining the row's own list, avoids and call skips.

Qt/Android **Settings → Listening → Save avoided talkgroups** controls `persist_tg_lockouts`. Explicit list edits
still save; **Skip** never saves or changes the list. See [Skip lifetimes](cli.md#trunking--scanning).

**[trunk_scan] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `enabled` | BOOL | Enable single-tuner trunk scan | `false` |
| `targets_csv` | PATH | Scan target list CSV (list 1) | (empty) |
| `targets_csv_2` … `targets_csv_8` | PATH | Lists 2 to 8, scanned in the same session | (empty) |
| `lists_off` | STRING | Lists that start switched off, by number (`2, 3`) | (empty) |
| `idle_dwell_ms` | INT (250-600000) | Default idle dwell per target | `3000` |
| `activity_hold_ms` | INT (250-600000) | Conventional digital activity hold (DMR, P25, NXDN, YSF, D-STAR, dPMR, M17, TETRA DMO) and analog (`nfm-conventional`/`am-conventional`) carrier tail | `1200` |

**[radioreference] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `username` | STRING | RadioReference account username | (empty) |
| `app_key` | STRING | RadioReference application key (ignored when a key is baked into the build) | (empty) |

The password has no key here and never will: the terminal UI asks for it once per program run and holds it in
memory only. The Qt and Android app does not read this section; it keeps its own settings, and on Android it can keep
the password encrypted, outside any settings file. See `docs/radioreference-import.md`.

**[logging] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `event_log` | PATH | Event history log file path | (empty) |
| `event_log_file` | PATH | Deprecated read alias for `event_log` | (empty) |
| `frame_log` | PATH | Frame trace log file path | (empty) |
| `p25_sm_log` | PATH | P25 state-machine health log file path | (empty) |

**[alerts] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `enabled` | BOOL | Enable audible call-alert beeps | `false` |
| `call_alert` | BOOL | Deprecated read alias for `enabled` | `false` |
| `voice_start` | BOOL | Beep when a voice call starts | `true` |
| `start` | BOOL | Deprecated read alias for `voice_start` | `true` |
| `voice_end` | BOOL | Beep when a voice call ends | `true` |
| `end` | BOOL | Deprecated read alias for `voice_end` | `true` |
| `data` | BOOL | Beep when a data call is logged | `true` |

A transmission the decoder loses and regains is one call, so it beeps `voice_start` once at the
start and `voice_end` once at the end. The end alert is held for roughly half a second after sync
is lost, since the call may still resume; a terminator alerts immediately. Conventional analog calls (NFM, AM, or analog
audio input) sound no alert.

**[recording] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `per_call_wav` | BOOL | Enable per-call WAV output: decoded voice, and conventional analog calls | `false` |
| `per_call_wav_dir` | PATH | Per-call WAV output directory; empty means the default (a save leaves an empty one out, so it reads back as `./WAV`; a live reload of an empty one keeps the directory in use) | `./WAV` |
| `static_wav` | PATH | Static decoded voice WAV output file | (empty) |
| `raw_wav` | PATH | Raw (48 kHz) audio WAV output file; input at another rate is converted to 48 kHz | (empty) |
| `unknown_talkgroups_only` | BOOL | Record only calls whose talkgroup has no row in the group list (`--record-unknown-only`) | `false` |
| `analog_max_gap_ms` | INT | Longest pause, 0 to 10000 ms, that keeps one conventional analog call in one recording and one history row; the pause is saved as silence (its end as heard while `analog_preroll_ms` is on); 200 or less is off; works only with `per_call_wav` on (`--analog-record-max-gap-ms`) | `200` |
| `analog_preroll_ms` | INT | Audio, 0 to 1000 ms, heard just before a conventional NFM call that each new recording of it starts with; only audio the tone filter allows; 0 is off; works only with `per_call_wav` on (`--analog-record-preroll-ms`) | `200` |
| `rdio_mode` | ENUM | rdio export mode: off/dirwatch/api/both; any other value, an empty one included, is refused with a warning and the mode already loaded stays | `off` |
| `rdio_system_id` | INT | rdio-scanner numeric system ID, 0 to 2147483647 (`--rdio-system-id`) | `0` |
| `rdio_api_url` | STRING | rdio API base URL, up to 1023 bytes; a longer one is refused with a warning (`too long`) and the value already loaded stays; empty means the default: a session with none uploads to the default, and a save leaves an empty one out, so it reads back as the default (a profile that sets it empty clears the base config's URL: leave the key out to keep it; a live reload of an empty one keeps the URL in use); a URL without a scheme is http, except one whose host starts with `ftp.`, `imap.` and the like, or that has a user name and password, which needs `http://` or `https://` in front; a URL with a query or fragment (`?`, `#`) is refused at upload; `--rdio-api-url` replaces it, and leaving that option out keeps it | `http://127.0.0.1:3000` |
| `rdio_api_key` | STRING | rdio API key, up to 255 bytes; a longer one is refused with a warning (`too long`) and the value already loaded stays | (empty) |
| `rdio_upload_timeout_ms` | INT | rdio API timeout per call in ms | `5000` |
| `rdio_upload_retries` | INT | rdio API upload attempts per call | `1` |
| `rdio_api_delete_after_upload` | BOOL | Delete per-call WAV after successful API-only upload; files are kept while a run's `--wav-journal` is set, whose owner manages retention (the value is unchanged) | `false` |
| `rdio_analog_system_id` | INT | rdio-scanner system ID for analog calls (NFM, AM, or an audio input's analog calls; EDACS analog and ProVoice calls follow the digital rule), 0 to 2147483647; 0 uses `rdio_system_id` (`--rdio-analog-system-id`) | `0` |
| `rdio_analog_talkgroup` | INT | rdio-scanner talkgroup for analog calls with no known frequency (audio input with no `-Y` or `--trunk-scan` landing), 0 to 2147483647; 0 leaves them unexported (`--rdio-analog-talkgroup`) | `0` |
| `rdio_unknown_talkgroup` | INT | rdio-scanner talkgroup for digital calls with no talkgroup and no known frequency (audio input, or an SDRTrunk `.mbe` call played with `-r`), 0 to 2147483647; 0 leaves them unexported (`--rdio-unknown-talkgroup`) | `0` |
| `rdio_system_by_frequency` | BOOL | Export each call whose frequency is known to the rdio-scanner system numbered by that frequency in kHz, rounded down, with the `short_name` `System <kHz>`; a call with no known frequency keeps `rdio_system_id`, and an analog call keeps `rdio_analog_system_id` when that is set (`--rdio-system-by-frequency`, `--no-rdio-system-by-frequency`) | `false` |

Note: `per_call_wav` and `static_wav` are mutually exclusive (same as `-P` vs `-w` on the CLI).
`unknown_talkgroups_only` treats every call a group list row matches (an exact, range or digit-pattern row other
than the `*` catch-all; a private call when either radio has an exact row) as that row's `record=off`: the per-call
and static WAVs and MBE capture skip it, and a held talkgroup still records. Learned radio-ID aliases, mode `D` rows
and radio ID list (`--src-csv`) rows do not count as rows. Tuning and playback are
unchanged. Applying a config in a running session changes it at once.
`analog_max_gap_ms` outside 0 to 10000, or not a whole number, is refused with a warning, and the value already loaded
stays (the default, 200, for a base file); `--validate-config` reports it as an error. A config applied in a
running session changes it from the next block of audio: a lower value, or off, ends an analog call already paused
longer than that. The hold works only while `per_call_wav` is on; with it off, analog calls end as before. How pauses
are counted, and the limits, are in `docs/cli.md`, "Pauses in an analog recording".
`analog_preroll_ms` outside 0 to 1000, or not a whole number, is refused with a warning, and the value already loaded
stays (the default, 200, for a base file); `--validate-config` reports it as an error. A config applied in a running
session that changes it drops the audio held so far at once; otherwise a config drops that audio only as any other
change would (a recording switch or folder change, a retune, an input switch, a fresh tone check). It works only while
`per_call_wav` is on. What it holds, and the limits, are in `docs/cli.md`, "Where an NFM recording starts".
`rdio_system_id`, `rdio_analog_system_id`, `rdio_analog_talkgroup` and `rdio_unknown_talkgroup` outside their ranges,
or not whole numbers, are refused with a warning, and the value already loaded stays; `--validate-config` reports them
as errors.
An analog call with a frequency is exported under it in kHz; how analog calls are exported, and the limits, are in
`docs/cli.md`, "Analog calls in rdio-scanner". A digital call with no talkgroup is exported under its frequency in kHz
too, and `rdio_unknown_talkgroup` numbers only such calls heard with no frequency; which calls, and the limits, are in
`docs/cli.md`, "Digital calls with no talkgroup in rdio-scanner". A saved config writes `rdio_unknown_talkgroup` only
when it is above 0, and `--rdio-unknown-talkgroup 0` on the command line turns a config's value off.
A saved config writes `rdio_system_by_frequency` only when it is on, and `--no-rdio-system-by-frequency` on the command
line turns a config's `true` off. Which calls it moves, how each rdio-scanner server takes the systems, and the limits,
are in `docs/cli.md`, "One rdio-scanner system per frequency".
For RAM-backed rdio API staging, set `per_call_wav_dir` to a tmpfs/RAM-disk path and enable
`rdio_api_delete_after_upload`. DirWatch modes keep files for watcher ingestion.
Rdio API uploads do not follow HTTP redirects. Configure `rdio_api_url` as the final trusted HTTP/HTTPS endpoint.

**[dsp] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `iq_balance` | BOOL | Enable RTL IQ balance (image suppression; kept off while AM runs: it would cancel a carrier at 0 Hz). A config loaded while DSD-neo runs that names neither key of this section keeps both settings, and one that names one changes that one | `false` |
| `iq_dc_block` | BOOL | Enable RTL I/Q DC blocker (kept off while AM runs: it would remove a carrier at 0 Hz) | `false` |

**[receive] section:**

This section persists global receive filters and service names. All filters default to disabled; names default
to an empty table. Each of `slot`, `dcc`, `ran` and `nac` has `<kind>_enabled` (boolean), `<kind>_allow` and
`<kind>_block` (slash-separated identifier lists). An empty allow list means every validated identifier;
an empty block list blocks none. Block wins. A present empty section restores those defaults; an omitted
section leaves the current settings alone. A malformed receive setting refuses the section as a whole.

```ini
[receive]
slot_enabled = true
slot_allow = 1/2
dcc_enabled = true
dcc_allow = 4/7
dcc_block = 4
ran_enabled = false
nac_enabled = true
nac_allow = 293/0xA12
names = --slot-name "1=Dispatch" --dcc-name "7=Hospital" --tone-name "141.3=20R Traveler"
```

`names` uses the same naming-option grammar as the CLI and CSV row options, including quoted names with
spaces. As everywhere in the file, only double quotes keep a `#` or `;` from starting a comment, so quote a name that
contains one with double quotes (saving always does). Limits and identifier ranges are in [Receive filters and service names](cli.md#receive-filters-and-service-names).
Saving while a scan row is active writes the configured defaults, not that row's effective overrides.
A row replaces each filter kind it specifies in full, or its entire naming table; omitted kinds inherit.
Explicit `--no-<kind>-filter` and `--no-service-names` override enabled/named defaults. Leaving the row
restores configured defaults.
A name for an identifier the `[receive]` filters or the `[analog]` tone filter reject is kept but never shows;
`--validate-config` reports it as a warning (so `--strict-config` exits 2), for the base settings and for each profile
it checks (at most 64; see "Profile Support").

**[analog] section:**
| Key | Type | Description | Default |
|-----|------|-------------|---------|
| `nfm_bandwidth_hz` | INT (8000-25000) | NFM channel-filter width in whole Hz: the full RF passband the analog monitor (`decode = "analog"`) keeps, not the tuner, DSP or audio bandwidth. On audio input with a rigctl peer (`-U`), which demodulates it, the FM passband the peer is asked for, in place of `-B`, while the FM monitor runs. Same as `--nfm-bandwidth-hz` | (unset: `16000`; on audio input with a rigctl peer, `-B`, or the peer's own passband with `-B` 0) |
| `am_bandwidth_hz` | INT (5000-20000) | AM channel-filter width in whole Hz, likewise, for native AM (`decode = "am"`); on audio input with a rigctl peer, the AM passband an `am` row or `am-conventional` target without its own width asks the peer for. Same as `--am-bandwidth-hz` | (unset: `6000`, with a rigctl peer too) |
| `tone_filter` | ENUM (`off`, `allow`, `block`) | CTCSS/DCS receive policy on the analog FM monitor and `nfm` scan rows: `allow` hears only traffic carrying a `tone_list` tone or code, `block` mutes it. Same as `--tone-allow`/`--tone-block`/`--no-tone-filter` | `off` |
| `tone_list` | STRING (`/`-separated, at most 1023 bytes) | The tones and codes `tone_filter` uses: supported CTCSS tones and DCS codes, e.g. `"67.0/100.0/D023N"` (a bare `D023` is `D023N`) | (empty) |

The `[analog]` keys are written only when set explicitly: a save leaves `nfm_bandwidth_hz` out while the default is in
force, so within the section the key left out and the default are the same thing, and a later default reaches the
config. An explicit `16000` is saved, because it differs from the default: an explicit width always runs the channel
filter, while the unset default keeps the historical rule and runs it only at DSP rates of 20 kHz or more. The generated
template's `# nfm_bandwidth_hz = 16000` shows the width the default resolves to on a radio input; uncommenting it makes
the width explicit. On audio input with a rigctl peer (`-U`) the unset NFM width is not 16 kHz: the peer is asked for
`-B` in its place, or keeps its own passband when `-B` is 0, so leaving the key out there asks for `-B` rather than
16 kHz, while an explicit `16000` asks for 16 kHz; an unset AM width there is the 6 kHz default, as on a radio.
`am_bandwidth_hz` is saved the same way, an explicit `6000` included, though AM always runs its channel filter, so its
unset default is held to the DSP rate like an explicit width. A section that is present sets every key it owns, so a
save always writes the `[analog]` header, even with no key under it: loading a config saved at the default puts the
default back over an explicit width the session had, from the Config menu's load and a profile switch alike. An
`[analog]` section whose width the loader refused leaves the default too. A hand-written config with no `[analog]`
section leaves both widths as they were. A save during a scan writes the configured widths, never the one an `nfm`
channel-map row or `nfm-conventional` target sets for itself with `--nfm-bandwidth-hz`, nor the one an `am` row or
`am-conventional` target sets with `--am-bandwidth-hz`, and an `am` row never saves `[mode] decode = "am"` (see
[csv-formats.md](csv-formats.md#analog-rows)).

A value outside its range, or anything but whole Hz (`12.5k`, `12500Hz`), is refused, never clamped: startup logs a
warning and keeps the default, and `--validate-config` reports an error with the same text the CLI prints. With
`[input] source = "rtl"` or `"rtltcp"` (with `rtl_freq`, which is what builds the input with `rtl_bw_khz`), `"soapy"`
or `"airspy"`, `--validate-config` also reports an error when the width the decode preset runs does not fit the DSP
rate `rtl_bw_khz` gives, as startup does: an explicit `nfm_bandwidth_hz` under `[mode] decode = "analog"` (for example
`25000` needs `rtl_bw_khz = 48`), and `am_bandwidth_hz`, the 6000 default included, under `decode = "am"` (`AM bandwidth
20 kHz does not fit the 16 kHz DSP rate ...`); see the DSP-rate table in `docs/cli.md`, Analog reception. A SoapySDR or
Airspy device runs at `rtl_bw_khz` too, since its own rate is resampled to it; whether a SoapySDR device can deliver a
rate that resamples to it is known only when it opens.

`tone_filter` and `tone_list` (issue #527) set the configured receive policy, a setting the frontends show apart from
the tone or code the monitor receives (see "Tone filter" in `docs/cli.md`). `off` keeps the list, so switching between
`allow`, `block` and `off` never loses it. A save writes `tone_filter` when it is not `off` and `tone_list` whenever the
list is not empty, each list entry as it was written (an inverted code stays inverted; tones with one decimal); a key
left out of a present `[analog]` section is `off` and an empty list. A save during a scan writes the configured policy,
never the one an `nfm` channel-map row or `nfm-conventional` target sets for itself with `--tone-allow`, `--tone-block`
or `--no-tone-filter` (see [csv-formats.md](csv-formats.md#analog-rows)). A list with a comma, an empty entry, a value
that is not a standard CTCSS tone or DCS code, or one signal twice (`D023N/D047I` included) is refused by entry number:
startup logs a warning and the filter stays off, and `--validate-config` reports an error. So does `tone_filter = allow`
or `block` with no list. The filter applies only where the monitor detects tones (the analog FM monitor and `nfm` scan
rows); set for AM or a digital mode without a scan list (a `-Y` scan with no channel map included), or with a scan list
that has no `nfm` row or `nfm-conventional` target, the session warns once that it has no effect. A config loaded into a
running session applies the policy from the next read of the monitor's audio; while an `nfm` row with its own policy is
on air, the loaded policy becomes the configured default and applies when the row leaves. The live tone-filter editor
(the terminal's Audio > Tone filter... row and the Qt/Android monitor's `TONE FILTER` row) edits the same configured
policy, checked by the same list parser, so what it sets is what the next save writes.

When `[analog]` changes apply (the full table, with the terminal and Qt controls, is in `docs/cli.md`, Analog
reception, "When changes apply"):

| Change | When it applies |
| --- | --- |
| `nfm_bandwidth_hz`, `am_bandwidth_hz` at startup | When the stream opens. A radio input (RTL-SDR, rtl_tcp, SoapySDR or Airspy) whose DSP bandwidth cannot filter the width in use stops startup before the device opens; an I/Q replay is held to the rate it runs at when the stream starts. |
| `nfm_bandwidth_hz`, `am_bandwidth_hz` in a config loaded into a running session | Live, on the next DSP block of the analog monitor of that kind; no reopen. A width the DSP rate it will run at cannot filter, or any explicit width (or AM at all) while `DSD_NEO_CHANNEL_LPF=0`, leaves the whole config unapplied, with a message naming the width, the rate and the fix. A width the front end refuses where it lands (a retune moved its rate after the check) is put back, with the same message. While an analog scan row that sets its own width of the loaded kind is on air (an `nfm` row's `--nfm-bandwidth-hz`, an `am` row's `--am-bandwidth-hz`), the loaded width becomes the configured default and takes effect when the row leaves (or with the next row of that kind that has no width of its own). On a session whose preset does not run that kind (a digital one, or the other analog kind) the width is held to the DSP rate the same way while the scan has an analog row or target of that kind without a width of its own, which runs it when it comes on air: the NFM width for an `nfm` row or `nfm-conventional` target, the AM width, its 6 kHz default included, for an `am` row or `am-conventional` target. The width of the kind not in use is stored for the next switch to it. On audio input with a rigctl peer no DSP rate holds the width: once the config is applied, a width that changes the passband in force is asked of the peer, and one the peer refuses, or whose reply is lost, is put back, the peer is asked again for the passband the session then runs, and the load fails with the rest of the config applied (`Config applied; the rigctl peer refused AM 10 kHz: the AM width stays 8 kHz`); a config that changed what runs rather than the width (a `[mode]` onto the monitor) stays applied and fails the same way (`Config applied; the rigctl peer refused NFM 12.5 kHz (see log)`). A `[mode]` that leaves the monitor for a digital mode puts the peer back on `-B`, or on its own passband with `-B` 0, where the monitor ran a passband this client set (a width, or `-B` standing in), best-effort as a tune's `-B` is: a refusal there is a warning (`Rigctl peer refused NFM 12.5 kHz (see log)`), and the config applies without failing. |
| `[input] rtl_bw_khz` in a config loaded into a running session | Reopens the device at that DSP bandwidth (a value that is not a DSP bandwidth runs, and is checked, at the 48 kHz default, as at startup) when the `[input]` builds a radio input other than the running one (another bandwidth, frequency or device, or another kind of radio), a SoapySDR or Airspy one included. A bandwidth the explicit NFM width, or the AM width (its default included), in use cannot run at leaves the whole config unapplied: the config's or the session's on an analog session, the configured width of a kind the preset does not run while the scan has an analog row or target of that kind without a width of its own (the NFM width for `nfm`, the AM width, its default included, for `am`), and the own width of an `nfm` or `am` scan row on air. The width is checked at the bandwidth the reopen runs at, not the running one. An `[input]` that builds the input already running changes no rate. An `airspy` source over a running Airspy reopens it for a new sample rate, serial or `rtl_bw_khz`, held to the bandwidth it reopens at like any other reopen, and for a new frequency, gain or bias tee setting, at the rate it runs. A receiver restarted at the rate it runs now (for a gain, a bias tee setting, an Airspy's frequency, `digital_resample` or a SoapySDR device setting) has the running front end check the width first, the configured one even when the config leaves it unchanged, since the reopened stream opens on it (also while a digital scan row that leaves it unused is on air). On an Airspy a new `rtl_volume` alone reopens nothing; an RTL-SDR or rtl_tcp `[input]` with `rtl_freq` names the volume as part of the input, so there it reopens the device. A reopened stream that does not start, or that still cannot run the analog scan row on air once it resumes (a config that turns the scanner off leaves the row, so it is not checked), puts the running input back, with the `[mode]`, `[demod]` and `[analog]` settings it ran (the tone filter, the EDACS variant and the extra LRRP ports included), started again on what its stream ran (the scan row's profile while a row is on air), and the config is not applied to the receive side (see "When changes apply" in `docs/cli.md`). |
| `[input] digital_resample`, or a SoapySDR device setting (`soapy_profile`, `soapy_stream_format`, `soapy_antenna`, `soapy_clock`, `soapy_settings`, `soapy_gains`, `soapy_bandwidth_hz`), in a config loaded into a running session | The receiver reads them only when it opens, so a value other than the running one restarts a running RTL-SDR, rtl_tcp, SoapySDR or Airspy receiver on it, as a new `rtl_gain` (which beside `source = "rtl"` or `"rtltcp"` and no whole input waits for the next receiver while an Airspy runs), or an Airspy's own gain its gain mode uses, bias tee setting or frequency, does: once for all of them, at the frequency and DSP bandwidth it runs, with a short gap. An `[input]` that names another radio input than the one last opened (another device, or for an RTL-SDR or rtl_tcp with `rtl_freq` another frequency, bandwidth, gain or volume than it was opened with, not than it was tuned to since) opens that one with them instead (so one that repeats the `[input]` an RTL-SDR or rtl_tcp was opened with does not undo a bandwidth, squelch or volume changed since; a gain it does), and an `airspy` one opens on its own `rtl_freq` and `rtl_bw_khz` (but not on an `rtl_freq` that cannot be read: it stays on the frequency it runs; with a rigctl peer, `-U`, the frequency of any receiver a config opens goes to the peer first, in place of an I/Q replay or raw I/Q stream too, and one it does not confirm leaves the config unapplied); a `soapy` one with the running `soapy_args`, or an `[input]` that names no whole input, moves neither, and a frequency set through `--rtl-udp-control` stands. While a `-Y` or trunk scan has the tuner and goes on, no config's `rtl_freq` moves it, on any radio: an input a config opens, a stopped receiver included, opens on the scan's row, also when the frequency is all that differs from the `[input]` last opened (a short gap; an Airspy then reopens nothing), and a save writes the row's frequency; a paused scan, or a `-Y` scan the config turns off, leaves the frequency to the config (the `--rtl-udp-control` one does not stand beside a rigctl peer, `-U`, or while a `-Y` scan runs; see [udp-control.md](udp-control.md)). A trunked P25 Phase 2 call it follows, once the receiver has settled on it, keeps its symbol rate, so the rest of the call can be heard after the gap, unless the config changes the receiver, the frequency or the decode mode; any other signal on a symbol rate its decode mode does not start on is found again. A running I/Q capture ends, its file kept. `digital_resample` does so whichever source the `[input]` names, or none (a gain needs its source named); a SoapySDR setting, in a `soapy` `[input]`. These values start no stopped receiver, which takes them at its next start (an `airspy` `[input]` applied over a stopped Airspy opens it, as it does without them); an I/Q replay or a raw I/Q stream the config leaves running, and the IF audio input, refuse a new `digital_resample`. While a tune is unanswered (trunking, a scan or a manual one) a config that restarts or reopens the receiver, for these or anything else its `[input]` names (another frequency or receiver included), or that names an Airspy's frequency, even the one being tuned to, is refused whole (`Config not applied: a tune is in progress; load it again`), but not for an Airspy's `rtl_freq` a running scan overrides, which moves nothing; during a fast scan it may need loading more than once. A device that does not open or start puts the running input back on what it ran, and the config is not applied to the receive side; when that input does not start again either, the message says so (`Config not applied; no input running: ...`). A SoapySDR device sets up its stream after that, so a `soapy_stream_format` or setting it refuses there ends the session with the device's error, as at startup. |
| `tone_filter`, `tone_list` in a config loaded into a running session | From the next read of the monitor's audio: a policy that differs from the one in force starts the transmission on air over, muted for a fresh check. A present `[analog]` section without either key turns the filter off. While an `nfm` scan row with its own policy is on air, the loaded policy becomes the configured default (what a save writes) and applies when the row leaves. |
| Tone filter from the live editor (terminal or Qt/Android) | As for a loaded config. A refused list, or `allow` or `block` without one, changes nothing. The edit is the configured policy, which the next save writes as `tone_filter` and `tone_list`; a scan row's own policy is never saved. |
| `[mode] decode = "analog"` or `"am"` in a config loaded into a running session | Live receive-family switch, or a switch between FM and AM on the monitor. With an explicit NFM width, or an AM width (its default included), the DSP rate cannot filter, the whole config is left unapplied. A `[mode]` section without a `decode` key keeps the session's mode, and an analog session's width is held as above. `decode = "am"` on a PCM input applies, and the session runs the Analog monitor instead, saying why (see `[mode]` below). |

Note: The defaults shown match the generated template (`--dump-config-template`).
Missing keys generally mean “leave the engine default unchanged”; some input
sources require specific keys to actually switch the input at startup (see
Notes on Input Sources).

---

## Validation

The config system validates files and reports issues with line numbers:

- **Error**: Invalid enum value, type mismatch, parse failure, an `[analog]` width outside its range or one the
  configured RTL DSP bandwidth cannot filter (for an `rtl`/`rtltcp` input with `rtl_freq` under `decode = "analog"` or
  `"am"`), a refused `[analog] tone_list`, or `tone_filter = allow` or `block` without a list; for an I/Q stream
  `[input]`, a key that builds no spec, an `iq_rate` no rate chain reaches, and `[trunking] enabled`,
  `[trunking] scanner` or `[trunk_scan] enabled` beside it
- **Warning**: Unknown key or section, integer out of range; `rtl_gain`, `rtl_ppm`, `auto_ppm` or `rtl_freq` under an
  I/Q stream `[input]`, which does not use them

```bash
# Validate a config file
dsd-neo --validate-config /path/to/config.ini

# Validate with strict mode (warnings become errors)
dsd-neo --validate-config /path/to/config.ini --strict-config
```

Exit codes:
- `0`: No errors (may have warnings)
- `1`: Errors present
- `2`: Only warnings (strict mode only)

`--validate-config` with no path checks the config the start loads (`--config PATH`, `DSD_NEO_CONFIG`, else the
default config); a file that is not there is named (`Config path must name an existing regular file: PATH`), exit
code 1. With `--profile`, see "Profile Support".

A validation that cannot keep a diagnostic (out of memory) still counts it, says `PATH: validation incomplete: N
diagnostics could not be kept (out of memory)` and exits 1; it never prints `OK`.

Diagnostics are only printed when you run `--validate-config`. During normal
startup, DSD-neo logs a notice when a config is loaded and warns if loading
fails; unknown keys are ignored without warnings.

---

## Template Generation

Generate a commented config template with all options:

```bash
dsd-neo --dump-config-template > config.ini
```

Output format:

```ini
# DSD-neo configuration template
# Generated by: dsd-neo --dump-config-template
#
# Uncomment and modify values as needed.
# Lines starting with # are comments.
#
# User-config precedence: defaults < config file < CLI arguments
# Selected DSD_NEO_* environment variables are separate runtime overrides.

[input]
# Input source type
# Allowed: pulse|rtl|rtltcp|soapy|airspy|file|tcp|udp|iqtcp|iqudp
# source = "pulse"

# RTL-SDR device index (0-based)
# Range: 0 to 255
# rtl_device = 0

# RTL-SDR USB serial (exact, as --rtl-list shows it; wins over rtl_device; empty selects by index)
# rtl_serial =

# RTL-SDR frequency (supports K/M/G suffix)
# Frequency (supports K/M/G suffix)
# rtl_freq = "851.375M"
...
```

---

## Notes on Input Sources

- **RTL-SDR (`source = "rtl"`)**: Uses the `rtl_*` keys for frequency,
  gain, PPM correction, bandwidth, squelch, monitor gain, and auto-PPM.
  Omitted values use sensible defaults. To switch the input to RTL at
  startup, set at least `rtl_freq` (and optionally `rtl_device`, or
  `rtl_serial`, which wins over it). A section with `rtl_serial` but no
  `rtl_freq` builds no spec and leaves the input as it was.
  Digital RTL decode uses direct DSP output: FSK feeds centered discriminator
  samples into the sample-domain symbolizer, while CQPSK feeds symbol-rate
  samples.
  `rtl_volume` affects only the separate monitor/non-symbol audio path.

- **RTL-TCP (`source = "rtltcp"`)**: Uses `rtltcp_host`/`rtltcp_port`
  for the network endpoint, plus the same `rtl_*` tuning keys. To switch
  the input to RTL-TCP at startup, set at least `rtltcp_host`.

- **SoapySDR (`source = "soapy"`)**:
  - Requires SoapySDR 0.8.1 or newer when the backend is enabled.
  - Uses `soapy_args` for device selection only (same semantics as CLI `-i soapy[:args]`).
  - CLI also supports optional shorthand tuning:
    `-i soapy[:args]:freq[:gain[:ppm[:bw[:sql[:vol]]]]]`.
  - Reuses existing `rtl_*` tuning keys (`rtl_freq`, `rtl_gain`, `rtl_ppm`, `rtl_bw_khz`, `rtl_sql`, `rtl_volume`)
    so trunking and retune behavior remains unchanged.
  - Digital decode uses the same FSK discriminator and CQPSK symbol contracts as RTL USB, RTL-TCP, and IQ replay.
  - `rtl_volume` remains a monitor/direct-output gain key; it does not scale RTL-family digital decode samples.
  - `rtl_device`, `rtl_serial` and `rtltcp_*` endpoint keys are not used in Soapy mode.
  - Set `rtl_freq` explicitly for predictable startup frequency with non-RTL radios.
  - If frequency resolves to `0`, radio startup fails with `Please specify a frequency.`
  - Verify Soapy install and plugin discovery with `SoapySDRUtil --info`.
  - Use `SoapySDRUtil --find` / `SoapySDRUtil --probe="<args>"` to discover valid `soapy_args`.

- **PulseAudio (`source = "pulse"`)**: Use `pulse_source` to specify
  a particular input device. The older `pulse_input` spelling remains a
  read-only compatibility alias. A device name (`pulse_source`, and
  `[output] pulse_sink`) is read literally, `%` and all, up to 511 bytes.
  A config that names a longer one, or whose `pulse_source`, `pulse_sink`
  or `if_device` line is longer than the 8191 bytes a line may hold or holds
  a NUL byte,
  is refused whole, whatever its `source` and `backend` say: the key of such
  a line is its first word after any indent (spaces, tabs or other
  whitespace), up to whitespace or `=`, wherever the `=` is. Limit: a key
  that starts past the first 8191 bytes of its line, after an indent that
  long, is not seen, and the line is ignored like any other overlong line.
  The same holds for an alias, an include, and a profile's
  `input.pulse_source` or `output.pulse_sink`. The log names the key, never
  the value. A start stops with that reason (exit status 1), opening no
  device and saving nothing; a live load (Config > Load, a profile) applies
  nothing, keeps the running input and output and the autosave target, and
  the command fails; `--validate-config` reports an error (it runs even when
  `DSD_NEO_CONFIG` names such a config, since it opens no device, unless a
  `--profile` was asked for: that profile did not load, which stops the start). A save
  writes a name literally, quoted, when the loader reads its line back
  unchanged: a tab, `#`, `;` and `"` inside the quotes, `%`, and spaces at
  either end are kept, so `"50% ; mix"` and `"Receiver#2"` survive. Limit: a
  name holding a line break, or one that puts a `#` or `;` outside quotes on
  the written line (after an odd number of `"` in the name, as in
  `Receiver"#1`), which the loader cuts at, cannot be written: the save
  fails, saying so in the log, and leaves the file as it was (the exit
  autosave too, with a warning), and `--print-config` leaves the key out.

- **TCP (`source = "tcp"`)**: Set `tcp_host` (port optional) to switch
  the input to TCP PCM audio (raw PCM16LE mono). Sample rate uses the
  global `-s` CLI setting (default 48000).

- **UDP (`source = "udp"`)**: Set `udp_addr` (port optional) to switch
  the input to UDP PCM audio (PCM16LE datagrams). Sample rate uses the
  global `-s` CLI setting (default 48000).

- **I/Q stream (`source = "iqtcp"` or `"iqudp"`)**: Raw I/Q that another program streams over the network (see "Raw I/Q
  Over The Network" in `docs/iq-capture-replay.md`). `iq_host`, `iq_port`, `iq_rate` and `iq_format` build the spec
  `iqtcp:iq_host:iq_port:iq_rate:iq_format[:iq_freq]` (or `iqudp:...`) that `-i` takes, and all four are needed;
  `iq_freq` is optional. Fields that build no spec stop startup with exit status 1, naming the key at fault, as a bad
  `-i` spec does
  (`Invalid I/Q stream input: [input] iq_port: iqtcp: PORT '0' is not a port number from 1 to 65535 ...`), unless `-i`
  or `--iq-replay` on the command line names the input to run, whichever it names. A config loaded into a running
  session with such fields is not applied at all, and `--validate-config` reports an error on the same key, as it does
  for an `iq_rate` no rate chain reaches at the DSP bandwidth the config runs (TETRA's under `[mode] decode = "tetra"`).
  `rtl_bw_khz` is the DSP bandwidth request, and the squelch keys and `rtl_volume` apply as on any radio input.
  `rtl_gain`, `rtl_ppm`, `auto_ppm` and `rtl_freq` are not used, since the sending program runs the radio;
  `--validate-config` warns about each. A stream cannot run beside `[trunking] enabled`, `[trunking] scanner` or
  `[trunk_scan] enabled` (see "Config Discovery and Locations"), so a save with a stream `[input]` writes those three
  off. A save writes the stream's fields as it runs them (`iq_rate` and `iq_freq` in Hz) and no gain, PPM or frequency
  key.

- **IF audio (`source = "ifaudio"`)**: A receiver's IF output on a sound card (see "A Receiver's IF Output" in
  `docs/iq-capture-replay.md`). `if_freq` and `if_device` build the spec `ifaudio[:if_freq[:if_device]]` that `-i`
  takes; both are optional (an unknown frequency, the default input). `if_freq` is a frequency on its own (a `:` in it
  is no separator), and one longer than its 63 bytes is no frequency either. An `if_freq` that is no frequency stops
  startup with exit status 1 (`Invalid IF audio input: [input] if_freq is not a frequency: ...`) unless `-i` or
  `--iq-replay` names the input to run, and `--validate-config` reports an error on that key; neither quotes the
  value, which may hold anything pasted there. `if_hz`, `if_spectrum` and `if_channel` set the
  IF as `--if-hz`, `--if-spectrum` and `--if-channel` do (a command-line option wins). The five IF keys (`if_device`,
  `if_freq`, `if_hz`, `if_spectrum`, `if_channel`) belong to this source only: an `[input]` section that names one
  without naming `source = "ifaudio"` itself is refused, naming the key. That holds for the root's `[input]`, an
  included file's, and a profile's `input.*` keys, so a profile that sets an IF key names the source again
  (`input.source = "ifaudio"`). The start stops with exit status 1, `--validate-config` reports an error, a live load
  applies nothing, and a save leaves the file as it was. A section that names another source drops the IF keys an
  earlier one set (a profile switching to `pulse` keeps none of the root's). An IF recording's replay
  (`--iq-replay-if`) takes its IF from the command line only. An IF centre the sound card's 48 kHz cannot convert,
  and an `if_freq` that is no frequency, stop the start (exit status 1) before the input opens, and `--print-config`
  the same way. An NFM or AM monitor
  wider than the channel the IF carries at 48 kHz (a 6 kHz IF carries 10 kHz) is an error for `--validate-config` and
  stops the start the same way where the width is certain from the config alone: an explicit width, the AM default,
  the filtered 16 kHz NFM default at a planned DSP rate of 20 kHz and up, and below that rate an NFM default that
  neither the older filter nor none can fit (a 6 kHz IF at a 16 kHz DSP bandwidth: 13.2 kHz filtered, 16 kHz
  unfiltered). Limits: `--validate-config` does not read the environment, so it judges as if `DSD_NEO_CHANNEL_LPF` were
  unset; and below a 20 kHz rate a default one of the two fits is left to the open, as `DSD_NEO_CHANNEL_LPF` decides
  which runs. In both cases the open checks the width and refuses the start. `rtl_bw_khz`, the
  squelch keys and `rtl_volume` apply as on any radio input; `rtl_gain`, `rtl_ppm`, `auto_ppm` and `rtl_freq` are not
  used (the receiver runs the radio), and `--validate-config` warns about each. Like an I/Q stream it cannot run
  beside `[trunking] enabled`, `[trunking] scanner` or `[trunk_scan] enabled`, and a `file_path` that holds an
  `ifaudio` spec is an error. A save writes `if_freq` in Hz, `if_device` (both empty when set empty), and the three IF
  settings, and no gain, PPM or frequency key; a save whose `if_freq` builds no spec, whose `if_hz` the sound card's
  48 kHz cannot convert, or whose IF lane or orientation is no value the config can hold, leaves the file as it was. An `[input]` of
  this source whose keys build no spec, or whose `if_hz` the sound card's 48 kHz cannot convert, which a replay
  overrode at the start, is not kept for the session's save; the replay saves a loaded IF `[input]` as it is otherwise.
  The replay can run a mode, width or DSP bandwidth that `[input]` cannot carry (its IF band, or a width the rate its
  `rtl_bw_khz` plans cannot filter, an `[analog]` reset to the default included); nothing is refused for it, but while
  the config the session would save is one a save refuses, the status line says `Exit autosave held: the replay's
  saved IF input cannot carry the analog width (see log)` (or adds `; exit autosave held: ...` to the change's own
  message, a receiver's `Refused: ...` included), the exit autosave writes nothing and Save and Save as refuse it. A
  change that makes it whole again (a width that fits, a mode with no analog monitor, an `[input]` that replaces the IF
  one) says `Exit autosave resumes: the saved config can be written again` (or adds `; exit autosave resumes`), or,
  while a config load that did not apply still holds the exit autosave, `; the config saves again (exit autosave still
  held, see log)`. A start already in that state (a
  digital IF config with an unused 25 kHz width replayed with `-fA`) is held from the start and logs it, also with
  `--frontend none`; a frontend says so at once. A save of such a config is refused outside a replay too (issue #1027). A build
  whose audio backend is AAudio or none, or without the radio pipeline, refuses the source at startup with exit status
  1.
  - IF audio settings change only at a restart; a live load that would change them is refused. A config loaded into a
    running session (Config > Load, a profile, the API's `config_apply`) never starts, stops or restarts an IF audio
    input. While one runs, a config that would change it is refused whole and changes nothing: one that names another
    source (even `source = "file"` with no `file_path`, which would leave the device as it is: a load that names
    another source is refused), names another `if_device` or `if_freq`, changes `if_hz`, `if_spectrum` or `if_channel`
    from the running values, or needs the input reopened or re-planned (another
    `rtl_bw_khz`, `decode = "tetra"` and its 72 kHz, or another `digital_resample`). Reloading a config whose input and
    IF settings match the running ones applies, and so do settings that apply to the running chain without a reopen:
    the squelch keys, and an analog width the running IF band carries. A width it cannot carry is refused whole before
    any section applies, an `[analog]` section without the width included (it resets the width to the default). While
    the IF audio input is selected but stopped, every width is held to that band at the rate the input is planned to,
    as the RTL-SDR row that reopens it holds it: a config load, the NFM and AM width commands (a reset to the default
    included), Analog entered with no width, and a DSP bandwidth change are refused before anything is stored, and a
    bandwidth change whose reopen fails puts the bandwidth back. A config naming another input (`source = "pulse"`,
    say) gets this restart rule, running or stopped, never "stop the receiver first". While
    another input runs, a config that selects the IF audio input is refused the same way: its own `if_hz`, or the
    next start's 12 kHz default when it names none (never an I/Q replay's `--if-hz`), is checked first, then the
    restart rule answers, ahead of a scan's "stop the scan first". The message says to restart
    dsd-neo with the config; the Input menu's switches are not config loads. A refused load holds the exit autosave, so
    the file just loaded is left as it is (issue #1024). While an I/Q replay runs,
    a live load that names an IF key is refused too, with or without `source = "ifaudio"`: the replay's session keeps
    the IF audio `[input]` its config named for its save, and changing that input's IF keys means editing the config
    the next start reads. A load that names none of them (an `input_warn_db` alone) still applies.

- **File (`source = "file"`)**: Set `file_path` to switch the input to a file
  input (WAV/BIN/RAW/SYM). Use `file_sample_rate` for PCM16 WAV/RAW inputs that
  are not 48 kHz (symbol capture formats ignore it). Persisted discriminator
  captures that use a `.wav` suffix without a WAV header are opened as raw
  PCM16LE; remove this mislabeled-file fallback after those captures are
  migrated or their support window ends.

### Decode Modes

The `decode` key in `[mode]` configures the frame types and modulation.
Supported values: `auto`, `p25p1`, `p25p2`, `dmr`, `dmr_mono`, `nxdn48`,
`nxdn96`, `x2tdma`, `ysf`, `dstar`, `edacs_pv`, `dpmr`, `m17`, `tdma`,
`analog`, `am`, `tetra`. `dmr_mono` selects the same single-slot decoder as
CLI `-fr`, and `tetra` the TETRA decoder of CLI `-fT` (`--tetra-net` and
`--tetra-uplink` stay command-line options). TETRA needs an I/Q radio input at
a DSP rate that is a multiple of 18 kHz from 36 to 144 kHz (`rtl_bw_khz = 72`
on an RTL-SDR, rtl_tcp, SoapySDR or Airspy input; an I/Q replay is re-planned to
one), or a symbol capture; on a PCM input `tetra` stays the mode and the session logs
that nothing decodes there.
`am` is native AM (CLI `-fM`), which needs an I/Q radio input: RTL-SDR,
rtl_tcp, SoapySDR, Airspy or an I/Q replay. On a PCM input the session logs
`AM demodulation needs an I/Q radio input; monitor externally demodulated AM
audio with -fA`, runs the Analog monitor instead, and turns autosave off so
the saved `decode = "am"` is kept; a toast says so in the terminal and the
Qt/Android app, since no other change the session makes is saved either. A
runtime config apply with `am` on a PCM session (terminal Config > Load)
applies the rest of the config and runs the Analog monitor with the same
reason and autosave off, as a start does, so the loaded file keeps its
`decode = "am"`. An explicit save still writes what the session runs
(`analog`). A live switch of a running AM session's input to a PCM one falls
back to the Analog monitor too, with autosave left on: it saves the new input
with the mode the session runs there.
Persisted compatibility values `p25p1_only`, `p25p2_only`, `edacs`,
`provoice`, and `analog_monitor` are translated to their canonical modes when
read. Generated configurations always use the canonical values above.

The independent `dmr_mono = true` key preserves the CLI `-nm` override without
changing the selected frame mask. This allows shared presets such as `auto` and
`tdma` to use the single-slot DMR decoder while retaining their non-DMR
candidates.

`decode = "auto"` enables every digital candidate in the five-profile hunt
matrix below (every digital mode except TETRA, so NXDN48 and NXDN96 too), exactly
as CLI `-fa` and the interactive Auto choice do. Auto is also the default: a
`[mode]` section without a `decode` key, or no `[mode]` at all, leaves a session
on the decoder set it starts with, which is this one. All three entry points
select the same decoder set; only `-fa` additionally resets the
demodulator to C4FM and the audio layout to stereo, because on the config path
those belong to the `demod` and `dmr_mono` keys, which are applied after the
preset and therefore win. The hunt matrix:

| Hunt profile | Symbol rate | Levels | Candidates |
| --- | ---: | ---: | --- |
| 0 | 4800 | 4 | P25 Phase 1 (C4FM/CQPSK), X2-TDMA (C4FM/CQPSK), DMR, NXDN96, YSF, M17 |
| 1 | 2400 | 4 | NXDN48, dPMR |
| 2 | 9600 | 2 | ProVoice, EDACS |
| 3 | 6000 | 4 | P25 Phase 2 (CQPSK) |
| 4 | 4800 | 2 | D-STAR |

Profiles without an enabled candidate are skipped. A successful sync retains
the active rate, level count, symbol timing, and RTL-family channel profile.

Autosave records the decoder set only when a preset reproduces it exactly: an
`-fa` session, and one that never named a mode, saves `decode = "auto"` and
reloads with every decoder enabled, while a session whose decoder set matches
no preset saves no `decode` key at all and reloads with the decoder set it
starts with left alone. An autosave written before Auto became the default
(without a `decode` key) therefore reloads as Auto. Independent keys such as
`dmr_mono` are still saved either way.

The EDACS addressing mode is saved apart from `decode`, because the one
`edacs_pv` preset stands for all five EDACS/ProVoice selectors and selects
standard addressing. Any of `edacs_addressing`, `edacs_ea` and `edacs_esk`
sets the mode after the preset; `edacs_esk` defaults to `false` then. A session
with an addressing mode, and every session saved as `edacs_pv`, writes
`edacs_addressing` and `edacs_esk`: a `-fp` session saves
`edacs_addressing = "none"` and reloads as ProVoice alone, not as `-fh`. A
session with no addressing mode under any other preset writes neither key, so
its reload leaves the mode unselected. Generated configurations write only
`edacs_addressing`, so a file holds one answer for the mode; an older file's
`edacs_ea` still loads (`true` extended, `false` standard) and is written back
as `edacs_addressing` on the next save. When a file has both, `edacs_addressing`
wins wherever the two keys sit.
Passive analog monitoring, native AM and already-framed M17 UDP input are
outside this frame-sync hunt.

The optional `demod` key selects a demodulator path (`auto`, `c4fm`, `gfsk`,
`qpsk`). When set, it locks demodulator selection similarly to the `-m*`
CLI modulation options.

If you choose RTL/RTLTCP/Soapy input and omit specific tuning fields, DSD-neo
falls back to its built-in radio defaults: center frequency 850 MHz, DSP
bandwidth 48 kHz, and monitor gain multiplier 2. The template still shows
851.375M as the example frequency.

### Soapy Config Usage

```ini
[input]
source = "soapy"
soapy_args = "driver=sdrplay,serial=123456"
soapy_profile = "sdrplay"
soapy_stream_format = "auto"
soapy_settings = "rfnotch_ctrl=true,dabnotch_ctrl=true,biasT_ctrl=false,agc_setpoint=-30,rfgain_sel=4"
soapy_gains = "IFGR:35"
soapy_bandwidth_hz = 200000

# Soapy tuning reuses rtl_* keys
rtl_freq = "851.375M"
rtl_gain = 22
rtl_ppm = -2
rtl_bw_khz = 24
rtl_sql = 0
rtl_volume = 2
```

If you omit `soapy_args`, DSD-neo uses the default Soapy device args (equivalent to `-i soapy`).
For multiple identical devices, prefer including a stable selector like `serial=...`.
Soapy-specific keys are optional: profiles default to `auto`, stream format defaults to `auto`,
`soapy_settings` is applied only when present, named gains are only applied when `soapy_gains` is present, and
`soapy_bandwidth_hz = 0` leaves bandwidth selection to the driver.
`soapy_settings` accepts comma/semicolon-separated `key=value` items for device settings, plus `rx:key=value` or
`rx0:key=value` for RX channel 0 settings. Startup fails if an item is malformed, the scope is unknown, the key/value
is rejected by Soapy metadata, or the driver rejects `writeSetting`.

### Soapy Troubleshooting

- If device discovery is empty, run `SoapySDRUtil --find` first and verify SoapySDR 0.8.1 or newer plus your hardware
  module are installed.
- If Soapy devices/modules are not discovered, confirm plugin discovery path via `SOAPY_SDR_PLUGIN_PATH`.
- Driver capabilities differ by hardware: some devices may not support PPM correction, bandwidth selection, or manual
  gain range controls.
- Native SDRplay/Airspy APIs are not used by this backend; driver-specific controls are exposed through Soapy settings
  when the installed Soapy module provides them. Airspy R2 and Mini also have a native input of their own
  (`source = "airspy"`, below).
- Expected sample-rate and gain behavior can vary by driver; requested values may be quantized/clamped to supported
  ranges.
- See `docs/soapysdr.md` for a full non-RTL setup flow.

### Trunking

`[trunking] src_csv` is the global source ID alias list, equivalent to `--src-csv <file>`. When set, it loads
regardless of whether trunking is enabled, so conventional decode also gets source names. A plain `id,name[,tags]`
file supplies labels only; one whose header has `mode` as its third column also blocks, mutes or stops recording
calls by radio (`docs/csv-formats.md`). Source labels prefer this list and fall back to the active group list's
exact row, with OTA alias text untouched.
A load failure logs a warning and lets decoding continue. A successfully read file with zero usable rows installs
an empty list, matching live imports from the terminal and Qt/Android.

When `[trunking] enabled = true`:

- Trunking is activated for the selected mode.
- CSV paths (`chan_csv`, `group_csv`, `p25_bandplan_csv`) are passed to the decoder.
- CSV paths in the config are applied the same as passing `-C`/`-G`/`--p25-bandplan` and are
  loaded when trunking is enabled (`p25_bandplan_csv` loads whenever P25 can be decoded).
- CSV formats and examples are documented in `docs/csv-formats.md` and `examples/`.
- If you start DSD-neo with any CLI args and you do not explicitly set trunking
  or scan mode (`-T`/`-Y`), trunking inherited from the config is disabled for
  that run.

When `[trunk_scan] enabled = true`:

- `targets_csv` is required and must use the target format in `docs/csv-formats.md`.
- Several lists (issue #697): `targets_csv_2` … `targets_csv_8` add lists 2 to 8 to the same session, and
  `lists_off = 2, 3` names the lists that start switched off (each a list number, once). List numbers have no gaps
  (`targets_csv_3` needs `targets_csv_2`), every `lists_off` number needs its list, and at least one list must start
  on; startup and `--validate-config` refuse a config that breaks these rules, checked on the result of includes and
  profiles, whatever order the keys come in. How the lists behave in a session is in
  [Several lists](trunk-scan.md#several-lists).
- Each key is its own setting: an include or profile that names `targets_csv_2` replaces list 2 only, and one that
  leaves out `lists_off` keeps the off states it inherits. An empty `targets_csv_N = ""` clears list N and every later
  list an included file, or the file under a profile, left, off states included; a list the same file or profile sets
  itself stays, so `targets_csv_2 = ""` beside `targets_csv_3 = "..."` is a gap and is refused. An empty
  `lists_off = ""` switches every list on. A config loaded into a running session follows the same rule: an empty
  `targets_csv_N` removes list N and every later one, with their off states, from the lists the session is configured
  with (a running scan takes them at its next start, below). A list switched on or off while the session runs is never
  saved: a save writes the configured lists, an empty key after the last one (`targets_csv_3 = ""` after two lists,
  `targets_csv = ""` when there are none) and `lists_off` (`""` when every list starts on), so loading the save over a
  session with other lists gives exactly the saved set, none included.
- A path that cannot be expanded, or whose expansion does not fit its key (1024 bytes, 512 for
  `[recording] per_call_wav_dir`, NUL included), is refused with a warning and the key keeps its earlier value (for
  every path key), never cut short to another file's name; `--validate-config` reports it as an error.
- Global `[trunking] chan_csv` and `[trunking] p25_bandplan_csv` are rejected; each trunk target must name its own
  `chan_csv` / `p25_bandplan_csv` if it needs a channel map or a band plan.
- `[trunking] scanner = true` is rejected unless `[trunking] enabled = true` (trunking wins over the scanner): the `-Y`
  scanner and a trunk scan both own the tuner.
- The group policy remains global, so `[trunking] group_csv`, `allow_list`, and tune controls apply uniformly across all
  scan targets.
- `[trunking] src_csv` is also global and allowed under trunk scan (`--src-csv` on the CLI). It is not swapped
  with scan rows; the source-label fallback uses whichever group policy table is active.
- One tuner is rotated across targets. Calls on systems that are not currently parked can be missed.
- Runtime still needs a retuning path, either RTL-family input opened by DSD-neo or rigctl tuning. IQ replay is rejected.
- While a trunk scan runs, a loaded config leaves `[trunk_scan]` (`enabled`, the lists, `idle_dwell_ms`,
  `activity_hold_ms`) and the global `[trunking] chan_csv` / `p25_bandplan_csv` as the scan started with them; a change
  to any of them takes effect at the next start. The lists wait as one: a config naming only `lists_off` is put over
  the lists already waiting for the next start, not the running ones, so it keeps an earlier config's new paths.
- Full user workflow, examples, and troubleshooting: `docs/trunk-scan.md`.

Example:

```ini
[input]
source = "rtl"
rtl_freq = "851.0125M"
rtl_gain = 22
rtl_bw_khz = 48

[mode]
decode = "tdma"

[trunking]
group_csv = "~/radio/group.csv"

[trunk_scan]
enabled = true
targets_csv = "~/radio/trunk_scan_targets.csv"
# targets_csv_2 = "~/radio/hospital.csv"
# lists_off = 2
idle_dwell_ms = 3000
activity_hold_ms = 1200
```

Config/CLI interaction:

- `--validate-config` reports an error when `trunk_scan.enabled = true` lacks `targets_csv`, when the list numbers
  have a gap, when `lists_off` names a list number with no list or is not a list of list numbers, and when every list
  starts off.
- `--validate-config` reports an error when trunk scan and `[trunking] chan_csv` are both enabled, and the same for
  `[trunking] p25_bandplan_csv` and for `[trunking] scanner = true` with trunking off.
- `--validate-config` reports a warning when `[trunking] scan_max_visit_ms` is `1..999`. Config loading is range-free
  by design, so such a value loads, but the decoder treats anything below `1000` as disabled; use `0` to disable the
  per-visit cap or `1000..3600000` to set one. The CLI switch rejects `1..999` outright.
- If trunk scan is inherited from a config file, one-off CLI arguments that select another input, mode, channel map,
  file/replay input, trunking mode, or conventional `-Y` scan mode disable the inherited scan for that run; the exit
  autosave then records the scan as off, as it records the input that run used (the effective settings are written
  back on exit). UI-only flags such as `--frontend terminal` and trunk-scan timing overrides keep the inherited scan
  enabled. A `--trunk-scan` or `--trunk-scan-off` on the command line replaces the config's lists as a whole.
- `[trunking] scan_skip_silent` is one session-wide setting. `--scan-skip-silent` and `--no-scan-skip-silent` win over
  it; a config loaded during a session without the key turns it off; a save and the exit autosave write the value
  the session runs, including one the terminal's `Silent channel skip` row changed. On without `-Y` or trunk scan, the
  start warns `[trunking] scan_skip_silent has no effect without -Y or --trunk-scan`.
- `[trunking] scan_skip_silent_ms` is session-wide too, and `--scan-skip-silent-ms` wins over it. The loader refuses
  a value other than `0` or `10..500` and keeps the one it had, and `--validate-config` reports it as an error, in a
  profile as well. Set without `-Y` or trunk scan, the start warns that it has no effect without `-Y` or
  `--trunk-scan`; set under a scan with skip-silent off, it warns
  `[trunking] scan_skip_silent_ms has no effect without --scan-skip-silent`.
- `--trunk-scan-hold <target-id>` (start held on one target) has no key: it is a one-shot start option, and no save
  or exit autosave writes it.
- Explicit profile runs preserve the profile's trunk scan settings and disable autosave for that process, like other
  profile-based runs.

---

## Startup Behavior

1. Config is loaded early, before CLI argument parsing.
2. Config values are applied, then CLI arguments override them.
3. One-shot commands (`--dump-config-template`, `--validate-config`,
   `--list-profiles`, `--print-config`) execute and exit immediately.
   Before `--print-config` renders, Soapy shorthand input specs are normalized
   into `soapy_args` plus shared `rtl_*` tuning keys, and an `rtl:`/`rtltcp:`
   spec's tuning is read into the `rtl_*` keys as the engine reads it when the
   input opens. Explicit `soapy_settings` values are rendered under their
   normalized key.
4. If no CLI args and no config is loaded, the list of your [saved systems](cli.md#saved-systems) comes up, and the
   interactive bootstrap wizard runs when nothing is saved, unless the start opens the desktop window instead
   ([docs/cli.md](cli.md#the-window-or-the-terminal)), `DSD_NEO_NO_BOOTSTRAP` is on, or standard input or output is no
   terminal.
5. When a config is loaded: interactive bootstrap is skipped unless
   `--interactive-setup` is specified.

### File Sample Rate

When using `source = "file"` with a non-48 kHz sample rate:

- Set `file_sample_rate` to match your input file.
- Symbol timing is adjusted automatically.

---

## Interactive Bootstrap

The interactive bootstrap wizard (`--interactive-setup`) guides you
through selecting input, mode, trunking, and UI options. Its AM receiver entry
(15) needs an RTL-SDR or rtl_tcp source; on any other source it is refused with
the reason and the mode question is asked again.

### Auto-Saving

- When the wizard completes, settings are automatically saved to the
  config path (default or explicit).
- Auto-save only occurs when config is enabled (`--config`, `DSD_NEO_CONFIG`, or a single positional `*.ini`).
- Outside the wizard, the app also auto-saves the effective settings at exit
  whenever a config path is in use. To avoid having your file rewritten,
  run without `--config`, without `DSD_NEO_CONFIG`, and without a single positional `*.ini`.
- Explicit profile runs (`--profile NAME`) disable autosave for that process.

### Config and CLI Interaction

- A no-arg run only loads a config if you enable it via `DSD_NEO_CONFIG`.
- If config is enabled and loads successfully and no other CLI args are provided:
  skip the wizard, use config settings.
- If CLI args are provided: config is loaded first, then CLI overrides it. This holds for
  list-valued keys too: the first `--lrrp-extra-port` empties the `mode.dmr_lrrp_ports` list
  before adding its own port, and the first `--dmr-udp-comp-port` empties the
  `mode.dmr_udp_comp_ports` list before adding its own pair.
- CLI:
  - `--interactive-setup` forces running the wizard even if a config
    exists; the resulting setup is automatically saved to the current
    config path.

---

## CLI Flags Reference

### Config Loading

| Flag | Description |
|------|-------------|
| `--config [PATH]` | Enable config loading; optionally specify path (uses default if omitted) |
| `--print-config` | Print effective config (as INI) and exit; `rdio_api_key`, `rdio_api_url` and `[radioreference] app_key` are left out (a saved config keeps them) |

### Template and Validation

| Flag | Description |
|------|-------------|
| `--dump-config-template` | Print commented template with all options |
| `--validate-config [PATH]` | Validate config and report diagnostics |
| `--strict-config` | Treat warnings as errors (with `--validate-config`) |

### Profiles

| Flag | Description |
|------|-------------|
| `--profile NAME` | Load named profile (overrides base config) from the config `--config` or `DSD_NEO_CONFIG` loads |
| `--list-profiles` | List the profile names in the config file (at most 32, the rest counted) |

### Bootstrap

| Flag | Description |
|------|-------------|
| `--interactive-setup` | Force interactive wizard even if config exists |

---

## Your Saved Lists

The terminal program and the desktop window share one set of saved systems, scan lists, decryption profiles, search
ranges and settings. It lies beside the default config file, in `$XDG_CONFIG_HOME/dsd-neo` (`~/.config/dsd-neo` when
that is not set) on Linux and macOS and in `%APPDATA%\dsd-neo` on Windows:

| Name | What it holds | Keys in it |
|------|---------------|------------|
| `library/` | The lists and the shared settings, with the key files of the decryption profiles and your RadioReference user name and application key | **yes** |
| `imports/` | Imported files of both programs: talkgroup lists, channel maps, target lists, key files | **yes**: channel maps and target lists can hold keys too |
| `library.sessions/` | What a running session needs, and lists that are being made | **yes** |
| `config.ini`, `dsd-neo-app.ini` | What `--config` loads and saves; the window's own settings | some, such as an API key |

Nothing of this is encrypted. **Never attach `library`, `imports` or `library.sessions` to a report**, and leave them
out where others can read a copy of your home folder, such as a repository for dotfiles. Call history, recordings,
captures and detections are in the window's own data folder, and so are its lists from before these, with their keys.
Settings → **Backup and lists** in the window shows where your lists are.

### The first start after an update

- **Keep a way back first.** In the desktop window save a backup (Settings). If you use the terminal, keep a private
  copy of the folder above too: the window's backup does not have its imports and `config.ini`.
- **Close every older DSD-neo.** An older version goes on with its own lists of that day, and what it saves does not
  come over. But it uses the same imported files of the terminal: do not refresh or delete an import with it,
  nor import a site again.
- **If you have used the window, open it once.** It copies what you have there and adds the terminal's RadioReference
  imports as saved systems. Until then the terminal program says: "The desktop window has to bring your saved data here
  first."
- **If you have only used the terminal,** the next `dsd-neo --systems` makes the lists of your RadioReference imports,
  on the receiver that `config.ini` names. With `DSD_NEO_CONFIG` or `DSD_NEO_API_PORT` set it makes none: unset them for
  this one start.
- **Start services again** once the lists are there, and before you change an import: a session from before does not
  know of them.

Each program says once what came of it. An import stays a file when it does not say how to receive its system, or when
`config.ini` names the receiver by a number other than 0 or by a serial that is not valid: correct that, and import the
system again. No import is saved with antenna power that it did not have in the terminal. But if the window has one
receiver chosen for all systems, each of them starts on that one, with the antenna power set for it: look at that before
the first start. Your old lists stay as they are. Do not delete your old files by hand, since some are still used.

### What `config.ini` has to do with them

- When `config.ini` names an input, it is an entry of the list itself, and so is each of its profiles. In the window
  these stand under **From config.ini**. They start exactly as the file says, and such a session does not save into it.
- **This is how to start a sound card or a SoapySDR radio from the list,** in both programs: neither can be chosen as
  the receiver of a saved system. An entry of `config.ini` cannot be made a saved system.
- A saved system starts with what is saved with it and the settings that both programs share, and with no config file.
- `DSD_NEO_CONFIG` names the file that stands in the list in place of `config.ini`. `dsd-neo` without options still
  loads it and starts, without showing the list. A new setup (`n` in the list) writes into that file. The window no
  longer takes its settings from that file, and says so once: look at recording and upload before you listen.

### Different folders in a terminal and on the desktop

If `XDG_CONFIG_HOME` is set in your shell and not for the desktop, or the other way round, each program has lists of its
own. Where both use one data folder they say so once, and neither removes old recordings then. To have one set again,
set the variable the same for both, back up the lists that you will leave, copy the recordings that you want to keep,
and choose **Go on with what is here** under **What was left out**.

Do not sync these folders between computers while DSD-neo runs on one of them: programs take turns on one computer only.

### When something is missing or damaged

- **A list cannot be read:** the others are used, and the damaged file is kept. Restore a backup, or choose **Go on with
  what is here** under **What was left out** (in the window in Settings, in the terminal in **Systems...**). Until then
  nothing is removed that could belong to what was lost.
- **The folder `library` was deleted:** the next start of the window or of `dsd-neo --systems` begins with empty lists
  and says so. Restore a backup. The file `library.made` tells that there were lists: leave it there.
- **The first start was stopped:** the next one makes the lists. After a power cut look whether all is there.
- **"Saved lists are unavailable. Try again.":** another DSD-neo is busy with them, or the folder cannot be read now.

**Restoring a backup** is done in the window. **Add** keeps your lists and settings. **Replace everything** removes your
saved systems, scan lists and profiles and takes the backup's settings, search ranges and avoided frequencies. Imported
files stay. Recordings over the storage limit of the backup are removed, and so are detections over its limits.

---

## Persisted Config Compatibility

Newly rendered and generated config files do not contain a schema-version key.
Older DSD-neo releases generated a top-level `version = 1` line, so the loader
retains a narrow read-only exception for those user-owned files: integer value
`1` is accepted but is neither stored nor emitted again. Non-integer values and
every other version are rejected. Remove this exception after the support window
for configs generated by those releases ends, or after a migration tool that
strips the line is provided and required.

Deprecated key and decode-value aliases listed above are likewise translated
directly into current settings while loading existing files and profiles. They
are not emitted by template or config writers; saving through a current writer
therefore migrates the file's settings to canonical spellings without retaining
separate legacy state. A save keeps `[profile.NAME]` sections as they were
written, so a deprecated spelling inside a profile stays until the profile is
edited.

Older releases also wrote per-system P25 control-channel candidate files under
`DSD_NEO_CACHE_DIR`. The current decoder can read those files, controlled by
`DSD_NEO_CC_CACHE`, but does not write or update them. Remove this read-only
loader and both environment variables after the cache support window ends or a
migration imports the saved frequencies into current channel-map inputs.

The terminal UI's RadioReference import (`docs/radioreference-import.md`) persists
exactly two keys here, `[radioreference] username` and `[radioreference] app_key`.
The Qt frontend keeps the same two in its own settings store instead. The
**password never goes into this file**: it is held in wizard memory for one
program run, and there is no schema row, no `dsdneoUserConfig` field and no
`dsd_opts` field for it. A build that bakes in an
application key (`DSD_RR_APP_KEY`) ignores a stored `app_key` outright, and the
key row is not offered.

Separately, normal loading ignores unknown keys and sections so configuration
introduced during a staged deployment can survive rollback to an older binary;
`--validate-config` recursively checks included files and reports each unknown
entry as a warning.

---

## Terminal UI Config Menu

When running with the terminal UI (`frontend = "terminal"` or `--frontend terminal`), the
**Config** menu provides:

- **Load config...**: Load a config file and apply it to the running session.
- **Load profile...**: Load a named profile from the active config without enabling autosave.
- **Save config**: Save current settings to the active config path (loaded via `--config` or **Load config...**).
- **Save config as...**: Save to a custom path.
- **Save as default config**: Save current settings to the default config path and enable autosave (unless a load
  that did not apply in full turned autosave off for the session).

### Live Reload

The following can be changed without restarting:

- PulseAudio input/output device: a config whose `[output]` says `backend = "pulse"` moves a running Pulse output to
  its `pulse_sink` (none: the default device); a sink that does not open leaves the output playing where it was, and
  the load fails (`Config applied, audio output unchanged: ...`) with autosave off for the session. A `pulse_sink`
  without `backend = "pulse"` changes nothing live, and a live load does not switch a UDP or null output to Pulse. A
  device chosen during the session (the terminal chooser, the API's `pulse_out_set`) is what a save writes as
  `pulse_sink`.
- RTL-SDR, RTL-TCP, and Soapy tuning parameters (frequency, gain, PPM, etc.)
- The NFM and AM channel widths (`[analog] nfm_bandwidth_hz`, `am_bandwidth_hz`), applied to a running analog monitor
  of that kind without a reopen (see "When `[analog]` changes apply" above)
- The tone filter (`[analog] tone_filter`, `tone_list`), from the monitor's next read of audio
- The analog recording pause limit (`[recording] analog_max_gap_ms`), from the next block of audio
- The NFM recording pre-roll (`[recording] analog_preroll_ms`), at once
- TCP/UDP connection parameters
- File input path

Switching between different input types (e.g., Pulse → RTL) requires a
restart to take full effect.

---

## Summary

- INI-based config with clear user-config precedence (defaults < config file < CLI arguments).
- Platform-specific default paths when config loading is explicitly enabled.
- Validation with line-number diagnostics.
- Template generation for discoverability.
- Path expansion (`~`, `$VAR`, `${VAR}`) for portability.
- Profile support for switching configurations.
- Include directive for modular configs.
- Interactive bootstrap can persist user choices automatically.

### Decoder settings while scanning

Channel-map `mode` cells and trunk-scan target types are temporary decoder constraints. `[mode] decode` and demod
settings continue to describe the configured global settings. Saving from a frontend or shutdown while parked on a
typed row writes those configured settings. A global mode/modulation command updates that baseline and reapplies the
current row constraint. Clearing/replacing the map, leaving the scanner, or manually tuning away restores configuration.
Filter and source-monitor toggles show and edit the configured baseline, even when a row's decoder preset constrains
their effective values. Changing source monitoring alone preserves the active call and decoder acquisition.

P25 scan mode enables both phases; it is a scan class rather than a new global `decode` value. No CLI preset or
persisted decode enum changes. Channel numbers and frequencies remain decimal integer channel numbers and Hz.

The native Airspy backend uses `[input] source = "airspy"`, shared radio tuning fields, and `airspy_*` receiver settings. `airspy_sample_rate = 0` preserves automatic selection separately from the actual rate. See [the complete Airspy configuration](airspy.md#receiver-settings).
