# DSD-neo Control & Telemetry API

DSD-neo can expose a control and telemetry API over TCP using newline-delimited
JSON (**NDJSON**): one JSON object per line, in both directions. It wraps the
app-control command queue the built-in frontends use, and streams the same
decoder state they display, so another process can drive the decoder and
consume live call, event, system and RF data.

The API is part of the desktop CLI. It is not built on Android (`DSD_ENABLE_API`
is forced off there), and a CLI built with `-DDSD_ENABLE_API=OFF` refuses `--api`
with an error.

## Quick start

```bash
# Listen on 127.0.0.1:9911 and decode as usual.
dsd-neo -i rtl:0:851.375M:22:2:24:0:1 --api 9911

# Require a shared secret.
dsd-neo ... --api 9911 --api-token-file ~/.config/dsd-neo/api.token

# Listen on every interface: a token is mandatory off loopback.
dsd-neo ... --api 9911 --api-bind 0.0.0.0 --api-token-file ~/.config/dsd-neo/api.token
```

| Option | Meaning |
| --- | --- |
| `--api <port>` | Enable the API on port 1..65535 of the bind address (`127.0.0.1` by default). `0` disables it. |
| `--api-bind <ipv4>` | Bind to this numeric IPv4 address. A non-loopback bind **requires** a token. |
| `--api-token <secret>` | Shared secret (1..255 bytes) required before any other command. It is visible in the process list; prefer a token file. |
| `--api-token-file <path>` | Read the token from a file holding one line of 1..255 bytes (trailing whitespace dropped). A missing, unreadable, empty or longer file is an error, never a server without the token. |

Each option has an environment fallback, read only when the CLI did not give the
option and only when the API is enabled. An explicit `--api 0` disables the API
even when `DSD_NEO_API_PORT` is set. A token may start with `-`; it is still the
option's value.

| Variable | Meaning |
| --- | --- |
| `DSD_NEO_API_PORT` | Listening port (`--api`). |
| `DSD_NEO_API_BIND` | Bind address (`--api-bind`). |
| `DSD_NEO_API_TOKEN` | Shared secret (`--api-token`). |
| `DSD_NEO_API_TOKEN_FILE` | Token file (`--api-token-file`). |

Token precedence: `--api-token`, then `DSD_NEO_API_TOKEN`, then
`--api-token-file`, then `DSD_NEO_API_TOKEN_FILE`. An invalid value in any of
them is an argument error (exit status 1). If the server cannot start once
decoding has begun (the port is taken, say), DSD-neo logs why and keeps
decoding without it, as it does for the RTL UDP retune control.

## Architecture

```
                         decode thread
  DSP / protocol ──▶ telemetry publish ──▶ API feed (telemetry observer)
                                                 │ encodes call/event/system/metrics/quality/status
                                                 ▼
  TCP client ◀── session thread ◀── per-session outbox
      │
      └─ NDJSON request ─▶ command table ─▶ app-control command queue ─▶ decoder thread
```

* The feed is a multi-consumer telemetry observer
  (`<dsd-neo/app_control/telemetry_observers.h>`). It runs on the decode thread at
  the points the frontend snapshots are published, encodes what clients asked
  for, and appends the lines to the subscribed sessions' outboxes. It never
  blocks on a socket. While no client is authenticated it returns after one
  atomic load.
* Commands enter the same bounded app-command queue the terminal and Qt
  frontends use, and are applied on the decoder thread. A response of
  `"status":"queued"` means the queue admitted the command, not that the decoder
  accepted it: the decoder can still refuse it when it is applied, which it
  reports in the notice line (`status.message`). A command that needs the P25
  state machine (for example `scanner_toggle`, `scan_resume`, `tuner_release`,
  `rtl_set_freq` and `config_apply`) waits for the frame or watchdog step it is
  working on rather than run beside it.
* While MBE files play (`-r`) the decoder takes `quit`, `toggle_mute` (not with
  `-o null`), `gain_set`, `gain_delta`, `again_set`, `again_delta`,
  `ui_msg_clear`, `config_metadata_set`, `toggle_compact`, `payload_toggle`,
  `history_cycle`, `eh_next`, `eh_prev`, `eh_toggle_slot` and the `ui_show_*`
  toggles. It refuses every other command with the notice
  `Not available while files play` and changes nothing.
* A publication that meets a P25 watchdog step is put off, never dropped, and
  goes out at the next decoder pass with the state as it is then. On a silent
  UDP or RTL input that comes shortly after the step ends; on a connected TCP
  or stdin input that has gone quiet it waits for the next sample or command.
* Without the terminal frontend (no `--frontend terminal`), the CLI
  opens the shared frontend runtime for the API: the command session, and the
  20 Hz snapshot publish the terminal frontend also runs.
* The CLI starts the server before decoding begins and publishes once right
  away, so the event feed has its starting point before any row can be
  committed. At the end of a run the decoder commits and publishes the last
  call before it stops the server, and the server sends each client what is
  still queued (for up to a second) before it closes the connections.

Limits:

| Limit | Value |
| --- | --- |
| Concurrent clients | 8 (a connection beyond that receives a `busy` error line and is closed) |
| Request line | 256 KiB (a longer one gets `line_too_long` and the connection is closed) |
| Request document | 32 levels of nesting, 4096 values |
| Outbound backlog | 1 MiB per client; a client that stops reading is disconnected rather than sent a stream with gaps |
| Authentication | 10 s to authenticate after connecting, when a token is required |

An authenticated connection has no idle timeout. Telemetry is never dropped from
a connected client's stream; a client that cannot keep up is disconnected and can
reconnect, then `get` the current state.

## Wire protocol

### Framing

Every message is one JSON value on one line, terminated by `\n`, in UTF-8. A
trailing `\r` is tolerated and blank lines are ignored. The parser is strict
RFC 8259: no comments, no trailing commas, no leading `+` or zeros, and strings
must be valid UTF-8 without NUL (`\u0000`). A line that is not valid JSON, or
that holds a raw NUL byte, gets one `parse_error` response and the connection is
closed: nothing that follows it is read as a request. That also means a web page
cannot drive the API by aiming an HTTP request at the port, since an HTTP request
line is not JSON.

### Handshake

On connect the server sends:

```json
{"type":"welcome","protocol":1,"auth_required":false,
 "topics":["call","event","system","metrics","quality","status","result","positions"],
 "commands":184,"max_line":262144}
```

When `auth_required` is `true`, only `hello`, `ping` and `auth` are accepted
until the client authenticates. A wrong token gets `unauthorized` and the
connection is closed; so does a connection that has not authenticated within
10 s.

```json
{"id":7,"cmd":"auth","params":{"token":"..."}}
{"id":7,"ok":true,"authenticated":true}
```

### Requests and responses

A request is an object with a `cmd` string, an optional `id` (number or
string), and for most commands a `params` object. The session commands `auth`,
`subscribe`, `unsubscribe` and `get` also take their fields at the top level.

```json
{"id":1,"cmd":"manual_tune","params":{"value":851375000}}
```

Every request gets exactly one response, with the request's `id` echoed (a
number exactly as sent, `null` when there was none):

```json
{"id":1,"ok":true,"cmd":"manual_tune","status":"queued"}
{"id":2,"ok":false,"cmd":"manual_tune","error":{"code":"invalid_params","message":"missing, out-of-range or over-long parameters"}}
```

`status` is `queued` or `coalesced` (folded into an identical command already
waiting). Error codes:

| Code | Meaning |
| --- | --- |
| `parse_error` | The line is not valid JSON (the connection is then closed). |
| `line_too_long` | The line exceeds 256 KiB (the connection is then closed). |
| `bad_request` | Not an object with a `cmd` string, or `params` is not an object. |
| `unauthorized` | Not authenticated yet, or a wrong token (the connection is then closed). |
| `unknown_command` | No such command. |
| `invalid_params` | A parameter is missing, of the wrong type, out of range, or too long for its field, or a stream key's value is not in its key's format, or a decryption request's `profile` is no reference. Nothing was submitted. |
| `rejected` | The command queue did not admit the command: no decoder session is open. |
| `queue_full` | `scan_list_set` only: the command queue is full. Nothing was submitted and no result follows; try again. (Other commands make room by dropping the oldest queued one.) A request refused just as a decoder session opens can read `queue_full` where `rejected` was meant; nothing was submitted either way, so trying again is safe. |
| `internal_error` | The server could not build the response. |
| `busy` | Sent in place of `welcome` when all client slots are in use; the connection is then closed. |

Responses and telemetry share the stream: dispatch on `type` (telemetry) and
match responses by `id`.

### Parameter values

* Integer parameters take JSON integers. `5.0` and `5e0` are not integers.
* 64-bit values -- key words, `policy_context`, `wacn`/`sysid`/`cc`,
  `tune_generation`, `key_epoch`, and the scan avoid `instance`, `list_rev`
  and `frequency_hz` -- also take a string holding a decimal value or a
  `0x`-prefixed hexadecimal one, so a client whose JSON numbers are doubles
  can send every bit. The server writes 64-bit identifiers as decimal strings
  for the same reason.
* The other unsigned parameters take the same strings: `policy_generation`,
  `id_start`/`id_end`, `count` (`tg_selection_set`), `tune_hz`
  (`rr_apply_import`), `session` (`scan_row_edit`, `scan_avoid_remove` and
  `scan_list_set`), `offset` and `limit` (`get scan_avoids`), and `after` and
  `limit` (`get scan_list_results`). Signed parameters, such as a scan row's
  `row`, and small ranges such as `scan_list_set`'s `list` and `enabled`, are
  JSON integers only.
* Booleans take `true`/`false` or `0`/`1`.
* A string longer than the command's field is refused with `invalid_params`,
  never cut short. Each string command's limit is in its catalog entry (most
  paths: 1023 bytes; `m17_user_data_set`: 49).

### Session commands

| Command | Params | Response |
| --- | --- | --- |
| `hello` / `ping` | – | `{protocol, authenticated}` |
| `auth` | `{token}` | `{authenticated:true}`, or `unauthorized` and the connection closes |
| `subscribe` | `{topics:[...]}` | `{topics:[now subscribed]}` |
| `unsubscribe` | `{topics:[...]}` | `{topics:[still subscribed]}` |
| `get` | `{what}`: `status` (default), `snapshot` (same), `call`, `system`, `metrics`, `quality`; `scan_avoids` with optional `offset` and `limit`; or `scan_list_results` with optional `after` and `limit` | `{what, data}`: the latest record of that topic, `null` until the first telemetry update (see below); for `scan_avoids`, one page of the avoided scan channels (see [Scan avoids](#scan-avoids)); for `scan_list_results`, the `scan_list_set` results after a sequence number (see [Scan lists](#scan-lists)) |
| `list_commands` | – | `{commands:[{name,id,params}, ...]}` |

Topics: `call`, `event`, `system`, `metrics`, `quality`, `status`, `result`,
`positions`, or `all`. An unknown topic name is `invalid_params`. `get` works without a
subscription.

The unit activity log (registrations, talkgroup joins, denies and radio
commands: the apps' Activity screen and the terminal's Unit Activity section)
is not on the API: no topic streams it and `get` does not serve it. The
`ui_show_unit_activity_toggle` command only shows or hides the terminal
section.

`get` answers from the records the server keeps current with its telemetry
updates: every 250 ms while a client is connected. It never serves a record
from a previous decoder run or from before a stretch with no client connected:
with no client the server keeps no records, and a restarted decoder replaces
them at its first publish. Until the first update after the decoder starts,
restarts, or a client connects to a server that had none, `data` is `null`;
that update runs at the decoder's next publish.

## Telemetry

Subscribed topics stream objects with a `type` and a `seq` that increases by one
per telemetry line across all topics. `call`, `status`, `system`, `metrics` and
`quality` are sent at most every 250 ms, except once when the decoder stops: the
update that carries the end of its last calls is sent at once. `event` lines are
sent as rows are committed to the event history, and `position` lines (topic
`positions`) as position reports are kept.

### `call`: per-slot calls

```json
{"type":"call","seq":12,"slots":[
  {"slot":0,"state":2,"name":"Dispatch","tg_text":"101","src_text":"Unit 7 (7)",
   "src_id":7,"src_label":"Unit 7","tg_label":"Dispatch","protocol_label":"P25p1",
   "analog_mode":"","channel":"Site 1","service_label":"Hospital","receive_kind":3,
   "receive_value":659,"receive_known":true,"tg_id":101,"elapsed_ms":1815,"kid":0,"algid":0,
   "emergency":false,"priority":0,"enc":false,
   "frequency_hz":851375000,"protocol":2,"kind":2,"ota_source_id":7}]}
```

`state` is a `DSD_APP_CALL_LINE_*` value (`1` idle, `2` active, `3` ended); a
slot with nothing to show is omitted. The fields are documented in
[`include/dsd-neo/app_control/call_view.h`](../include/dsd-neo/app_control/call_view.h).
`tg_text` and `src_text` are empty, never `"0"`, for a party that has not decoded.
`src_id` is the source radio's id (`0` when none decoded) and `src_label` its label
alone; `tg_label` is the target's own label (a private call's: the other radio's),
whatever `name` headlines. `protocol_label` is the protocol's display name (`TETRA`,
`ProVoice`, `X2-TDMA`, `P25p2`, `DMR`, ...; empty for analog), what a client can
headline a call no party named with; a DMR call whose IDs could not be read is shown
that way (`state` `2`, empty texts, `tg_id` `0`) while its voice is heard. Whether
such a DMR call is shown is decided when a telemetry update is built: the first update more
than half a second of decode time after its last voice frame reports it idle, and one after
it ended reports it idle at once. A call of which only the source is known, and that has no
service or channel name, has its protocol as its `name` (`DMR call`; empty for a private
call), and so does a played ProVoice or YSF recording that names no target (`ProVoice call`,
`YSF call` or `Private call`); `tg_text` is empty and `tg_id` `0`. The `call` topic is rebuilt only while the decoder runs,
so a stalled input leaves the last record in place. `analog_mode` is a conventional analog call's
mode, as on its event row below (`nfm`, `am` or `unknown`); empty for any other call.
An analog call with no service or channel name is named by its mode: `NFM`, `AM`, or
`Analog` when the mode is unknown. `kind` is the call's `dsd_call_kind` (`0` unknown, `1` voice,
`2` group voice, `3` private voice, `4` data); a private call's target is a radio.
`service_label` is the name selected by the validated received identifier; `channel`
keeps the base channel label. Receive identity fields use the same values as event rows below.

### `event`: event history rows (alpha tags, aliases, system info)

```json
{"type":"event","seq":31,"update":false,"row":{
  "slot":0,"push":42,"ring":"9314705728061123445","systype":0,"subtype":27,
  "severity":2,"category":2,"crc_invalid":0,"crc_ras":0,"sys_id1":0,"sys_id2":0,
  "sys_id3":659,"sys_id4":0,"sys_id5":0,"sysid_string":"P25_293","analog_mode":"","gi":0,
  "emergency":0,"priority":0,"enc":0,"enc_alg":128,"enc_key":0,"mi":"0","svc":0,
  "source_id":1,"target_id":1,"src_str":"","tgt_str":"","t_name":"1",
  "s_name":"","t_mode":"","s_mode":"","channel_label":"","service_label":"Hospital",
  "receive_kind":3,"receive_value":659,"receive_known":true,"receive_slot":0,
  "channel":0,"freq_hz":851012500,"access_code_kind":2,"access_code":659,
  "event_time":1760000000,"event_start_time":1760000000,"alias":"","gps":"",
  "text":"","event":"...","internal":"","channel_kind":"none",
  "site":{"family":2,"wacn":781824,"sysid":659,"rfss":1,"site":7},
  "site_text":"P25 · SYS 293 · RFSS 1 · SITE 7 · WACN BEE00"}}
```

A row is identified by `ring`, `slot` and `push`, which stay the same for its
life. Each new committed row is sent once (`"update":false`). When a committed
row changes in place -- a talker alias, GPS or text that arrives after the call
ended, or a reacquired call merged into its row -- it is sent again with
`"update":true`. A subscriber is sent every row committed or changed after its
`subscribe` response (and possibly one committed in the instant before it), but
not the history from before.

| Field | Meaning |
| --- | --- |
| `systype`, `subtype` | Protocol and message kind. |
| `severity`, `category` | Protocol-neutral classification the frontends colour by. `severity`: `1` debug, `2` info, `3` warning, `4` error (`0` unclassified). `category`: `1` status, `2` voice, `3` data, `4` control, `5` system (`0` unclassified). |
| `crc_invalid`, `crc_ras` | CRC provenance, each `0` or `1`. `crc_invalid`: a CRC or checksum the row's content depends on failed and the content was accepted anyway (`-F`, or DMR's separate relaxed-CRC configuration); the row is marked `[CRC ERR]` and has warning severity. `crc_ras`: DMR content `-F` accepted as Motorola RAS, whose standard CRC could not be verified; marked `[RAS]` when `crc_invalid` is `0`, with the row's ordinary severity. Both can be `1`. `0`/`0` is not a verification guarantee for every protocol. A row whose provenance changes after it committed (a later failure on the same call) is sent again with `"update":true`. |
| `sys_id1..5`, `sysid_string` | System identity, most significant first. P25: WACN, SYS, NAC, RFSS, SITE (`WACN:SYS:NAC:RFSS:SITE`). DMR: `sys_id1` is the Tier III system code, `sys_id2` the colour code. NXDN: `sys_id1` is the site code, `sys_id2` the system code, `sys_id3` the RAN. EDACS: `sys_id1` site, `sys_id2` area, `sys_id3` system. TETRA: `sys_id1` MCC, `sys_id2` MNC, `sys_id3` is `1` for a direct mode carrier. Parts the call was not heard with are `0`. An analog row's `sysid_string` is its mode, `NFM` or `AM`, or `ANALOG` when the mode is unknown (audio input). `sysid_string` prints `--` for a DMR or dPMR color code, an NXDN RAN or an M17 CAN that never decoded (`DMR_CC_--`, `NXDN_RAN_--`, `M17_CAN_--`), and for an NXDN value that is not a RAN (an IDAS area, DCR's fixed 7); a P25 NAC the call was not heard with prints `---`, three wide like the code (`P25_---`, `P25_45564006---_10_10`). The DMR, P25, M17 and dPMR codes there are the row's `access_code` (so `--playfiles`, which takes none, prints `DMR_CC_--`). The slots that hold an access code (DMR `sys_id2`, NXDN and P25 `sys_id3`) carry the row's code, or a "not decoded" value (DMR `16`, NXDN `4294967295`, P25 `0`), not the decoder's raw value. |
| `analog_mode` | A conventional analog row's mode (`systype` `39`): `"nfm"` or `"am"`, the demodulator dsd-neo ran when the reception began, or `"unknown"` on audio input (stdin, files, UDP/TCP PCM, a rigctl peer), where another receiver demodulated the audio. Empty (`""`) on every other row. A row whose mode changes in place is sent again with `"update":true`. |
| `channel_kind`, `site`, `site_text` | The numbering of `channel` and the site the call was heard on, added after the keys above. `channel_kind` is `"lsn"` (Capacity Plus, Hytera XPT), `"lpcn"` (Tier III), `"lcn"` (Connect Plus) or `"none"` (another protocol, or no channel). `site` is the system and site parts the carrier sent while the call was heard; `family` (`0` none, `1` DMR, `2` P25, `3` NXDN, `4` dPMR, `5` M17, `6` TETRA, `7` EDACS) is always there and every other key only when that part was received: P25 `wacn`, `sysid`, `rfss` and `site` (together), `lra`; DMR `dmr_trunk` (`1` Tier III, `2` Capacity Plus, `3` Connect Plus, `4` XPT), `dmr_t3_model` (Tier III), `dmr_net` (absent for Capacity Plus), `dmr_site`, `dmr_t3_syscode`, `dmr_site_text` and `dmr_brand` (UTF-8); NXDN `nxdn_category`, `nxdn_sys` and `nxdn_site` (together), `idas_area`, `idas_site_type` and `idas_site_code`, `nxdn_typed_sys` and `nxdn_typed_site`; EDACS `edacs_site`, `edacs_area`, `edacs_system` and `edacs_ea_mode`; TETRA `tetra_mcc`, `tetra_mnc` and `tetra_colour` (together), `tetra_la`. Numbers are the raw values the protocol sent (a Tier III network and site are one less than the text shows, except on a network recognised as Motorola Capacity Max, whose text names it and shows them as sent). `site_text` is the same line the History screens show, the protocol, the site parts and the channel (`DMR · Cap+ · Site 2 · Capacity Plus · LSN 5`); empty when the row has neither. A row whose site or channel numbering changes later is sent again with `"update":true`. |
| `source_id`, `target_id` | Source and target/group identifiers; `0` for one not known, as a played ProVoice or YSF recording that leaves it out. |
| `src_str`, `tgt_str` | Text identities (M17, YSF, D-STAR, dPMR callsigns; `All call` for an EDACS system all-call, `Group 0` for a call to group 0 with extended addressing; with standard addressing that call has its AFS text, `000_AFS_00_000`). |
| `t_name`, `s_name`, `t_mode`, `s_mode` | Group/source names and modes from the imported CSVs. |
| `alias`, `gps`, `text` | Talker alias, GPS report and text message. |
| `pos` | Present only while the row carries a checked position report (the one its `gps` text shows): `lat` and `lon` (degrees, seven decimals), `err_m` (metres, `0` when unknown), `flags` and `rev`, as in the [`positions`](#positions-verified-position-reports) topic. A data report (LRRP, LOCN, LIP, NMEA, NXDN GPS, TETRA LIP) is on its own data row; a position sent during a call (embedded GPS, L3Harris, Motorola, M17, D-STAR) is on that call's row. A row whose position changes in place is sent again with `"update":true`. |
| `event`, `internal` | The event text, and DSD-neo's own notices. |
| `enc`, `enc_alg`, `enc_key`, `mi` | Encryption indicators: the algorithm, the key **id** and the over-the-air MI, never key material. |
| `channel`, `channel_label` | Trunk channel number and named scan channel. |
| `service_label` | Name selected by the received access code, CTCSS/DCS tone or slot. Empty when no naming rule matches; the base channel label and permanent target ID do not change. Completed rows keep their name. |
| `receive_kind`, `receive_value`, `receive_known`, `receive_slot` | Validated service identity, separate from the older `access_code_kind` enum. Kind: `0` slot, `1` DCC, `2` RAN, `3` NAC, `4` CTCSS, `5` DCS, `6` none. Value is decimal (NAC `293` is `659`), CTCSS in tenths of Hz, or canonical DCS code multiplied by two plus polarity (`0` normal, `1` inverted). `receive_known` is a boolean; an unknown value is not an admission match. `receive_slot` is `1`/`2` for TDMA, `0` for FDMA or analog. On an analog row they are the CTCSS or DCS tone the reception was confirmed on (kind `4` or `5`), or kind `6` when it carried none or none was confirmed. The `call` message uses its existing zero-based `slot` instead. |
| `freq_hz` | Frequency in Hz the call was heard on, `0` when unknown: the call's own frequency (a grant's channel, the voice channel a trunking receiver followed) when it has one, else the receiver's tuned frequency as it stood when the call was first seen live. Off a radio input (rigctl on an audio input included) and under `--playfiles`, only the call's own frequency is recorded, except that an analog call takes the frequency a `-Y` row or a conventional `--trunk-scan` target confirmed it tuned the rigctl peer to; a frequency changed on the peer itself is not seen. |
| `access_code_kind`, `access_code` | The access code the call was heard with. `access_code_kind`: `0` none known, `1` colour code (DMR 0-15, dPMR 0-63), `2` P25 NAC (Phase 1 or 2), `3` NXDN RAN, `4` M17 CAN; these values never change. `access_code` is the code (decimal; NAC 0x293 is `659`) and means nothing when the kind is `0`. Taken while the call is live, from decodes the protocol checked (a CRC or FEC; for a dPMR colour code the call's confirmation; for a P25 Phase 2 NAC a burst descrambled with it that passed its check, or a network status broadcast naming it, on the carrier the call is on; a call carried only by unscrambled control bursts records none), and frozen once it has ended; never taken under `--playfiles`. An NXDN IDAS (Type-D) or DCR call has none: neither carries a RAN. An analog call has none either (kind `0`): its CTCSS or DCS tone is in `receive_*`. |
| `event_time`, `event_start_time` | Unix time of the last activity and of the start. A `--playfiles` row has no `event_start_time` (`0`); its `event_time` is the recording's start, from the first valid frame `time` of its call. |

### `system`: site identity

```json
{"type":"system","seq":13,"protocol":"P25p1","vc_freq_hz":851375000,
 "cc_freq_hz":851037500,"center_freq_hz":851375000,"trunking":true,
 "synctype":0,"p25_neighbors":[
   {"freq_hz":851037500,"wacn":781824,"sysid":293,"rfss":1,"site":1,"lra":0,
    "current_cc":true,"candidate":false,"cfva":"...","last_seen":1767225600}]}
```

`p25_neighbors` lists the decoder's P25 neighbor table, most recently heard
first. `wacn` and `lra` are `null` when no announcement of that site carried
them (abbreviated and frequency-only announcements do not); `cfva` is `?`
when its flags are unknown; `last_seen` is the Unix time it was last announced.

### `metrics`: RF and decode health

`stream_active`, `rf_mod`, `snr_db`, `output_rate_hz`, `symbol_rate_hz`,
`symbol_levels`, `channel_profile`, `channel_bandwidth_hz`, `cfo_hz`,
`carrier_lock`, `tuner_gain_tenth_db`, `tuner_gain_is_auto`, `requested_ppm`,
`auto_ppm_enabled`, `auto_ppm_locked`, `auto_ppm_locked_ppm`, and
`decode_health` (`p25p1_fec_ok/err`, `p25p2_facch_ok/err`,
`p25p2_sacch_ok/err`, `p25p2_voice_err`). A reading that does not exist is
`null`: the RF fields need an RTL-family stream (`stream_active`), `snr_db` is
the estimator for the current modulation and is `null` until it has a
measurement, and the tuner gain needs a tuner that reports it. These are the
rules every DSD-neo frontend applies.

### `quality`: P25 decode quality

`valid`, `cc_fec`, `voice_fec`, `rs` (each `{valid,ok,err,ok_pct}`), `p1_voice`
and `p2_voice[2]` (each `{valid,errs_per_frame,samples}`).

### `status`: decoder status and command context

`available`, `protocol`, `vc_freq_hz`, `cc_freq_hz`, `center_freq_hz`,
`radio_input`, `tunable`, `trunking`, `trunk_tuned`, `lead_slot`, per-slot
`slots[{slot,state,name,src_text,tg_id,emergency,enc}]`, `synctype`, and:

* `tunable`: `true` while DSD-neo can tune the radio that feeds it (a live
  RTL-SDR, rtl_tcp, SoapySDR or Airspy input). It is `false` on an I/Q replay,
  on an I/Q stream (`-i iqtcp:` / `-i iqudp:`) and on a receiver's IF audio
  input (`-i ifaudio`, whose `radio_input` is `true`), whose channel is fixed,
  and on audio input, which has no radio of its own.
  * While MBE files play (`-r`) no receiver is read, whatever input the command
    line or the config names: `radio_input` and `tunable` are `false` and
    `center_freq_hz` is `0`. Nothing trunks or scans either: `trunking` and
    `trunk_tuned` are `false`, `scan.kind` and `scan_avoids.kind` are `none` and
    `scan_row` is `null`, and `protocol` is the playing file's own, empty for a
    raw `.amb` or `.imb`.
  * While `radio_input` is `true` and `tunable` is `false` (a replay or a
    stream), grey out tuning, gain and PPM controls: the decoder refuses those
    commands there.
  * On audio input (`radio_input` is `false`) `tunable` says nothing about those
    controls: a frequency still tunes a connected rigctl peer, and the gain and
    PPM settings set up the radio a later switch opens.
  * On an I/Q stream the decoder also refuses what would only ask for retunes:
    `trunk_toggle` and `trunk_set` turning trunking on, `scanner_toggle`
    starting or resuming a scan, `scan_resume`, `scan_list_set`,
    `rigctl_connect` and `rigctl_connect_cfg`. The reason in `status.message`
    is `An I/Q stream cannot retune: change the channel in the sending
    program.`, or, for gain, PPM, bias tee, the other tuner settings and
    `rigctl_set_mod_bw`, `An I/Q stream has no tuner controls: adjust the radio
    in the sending program.` Turning trunking or a scan off still works.

* `message`: `{text, expires}` while the decoder shows a notice (for example the
  reason it refused a queued command), else `null`.
* `scan`: `{kind, state, targets, hold, entry_hold, ordinal, count, session,
  lists_seq, list, lists}`, the scan the session has, as every frontend shows
  it.
  * `kind` is `none`, `channel` (the `-Y` conventional scan) or `trunk`
    (`--trunk-scan`); `state` is `off` (no scan), `running`, or `paused` (the
    operator took the tuner; `scan_resume` resumes it); `targets` is the trunk
    scan's target count, every list included and a target several lists hold
    counted once, or the `-Y` list's row count (`0` with no scan). A `-Y`
    resume still waiting for its row's tune reads `paused`.
  * `hold`: `true` while the operator holds the scan on the row or target on
    air (`scan_hold_toggle`); `false` with no scan.
  * `entry_hold`: `true` while that hold is the one a frequency entry set
    (`rtl_set_freq` on a row of the scan, below): `scanner_toggle` and
    `scan_resume` then let the scan continue from that row, and
    `scan_hold_toggle` lets it go too. It implies `hold`; `false` with no scan.
  * `ordinal` and `count`: the trunk scan's position, as the terminal shows
    `(2/14)`. `count` is the number of targets in the lists switched on,
    avoided ones included, a target several of them hold counted once;
    `ordinal` is the target on air's place among them, or `null` when it has
    none: no target is on air (paused), or every list holding it was just
    switched off and the scan leaves it as soon as another target can take it
    (the terminal shows `(-/14)`). Outside a trunk scan `ordinal` is `null`
    and `count` is `0`.
  * `session`, `lists_seq`, `list`, `lists`: the trunk scan's target lists
    (see [Scan lists](#scan-lists)). `session` is what `scan_list_set` must
    quote; `lists_seq` moves whenever a list changes; `list` is the number of
    the list that names the target on air, or `null`; `lists` holds one
    `{number, name, enabled, targets, has_active}` per list in list order
    (`enabled` is `0` or `1`, as `scan_list_set` takes it; `targets` is the
    number of targets the list's file holds; `has_active` is `true` for every
    list that holds the target on air, switched on or off). Outside a trunk
    scan `session` and `lists_seq` are `0`, `list` is `null` and `lists` is
    empty.

    A target id found in several lists' files is one target that all of them
    hold. It counts in each of those lists' `targets`, but only once in
    `scan.targets` and `count`, so the lists' `targets` can add up to more
    than either. `list` names the lowest-numbered list holding the target on
    air that is switched on, or the lowest-numbered list holding it when all of
    them are off.

  How many channels the scan avoids is in `scan_avoids.total`. `scan` is `null`
  until the decoder has published its options.
* `scan_avoids`: `{available, kind, total, instance, list_rev | session,
  revision}`, a summary of the channels the scan avoids this session; the
  entries themselves are paged with `get` (see [Scan avoids](#scan-avoids)).
  `null` until the decoder has published its options.
* `tg_policy`: `{context, generation}` of the talkgroup list. The list-editing
  commands must quote both; an edit naming an older list is refused.
* `decryption`: `{target_id, tune_generation, key_epoch}`, the context a
  `decryption_apply` with `"scope":1` (the scan target on air) must quote.
* `scan_row`: the scan row on air (`{scanner, session, row, mode, editable,
  edited, listed, opts_match, target_id, label}`), which `scan_row_edit` must
  quote, or `null` when no scan row is on air.
* `receive`: `{status, filters[{kind, enabled, allow, block}], names}`. `status`
  is the receive policy's verdict on current reception (`Filters off`, `Allowed`,
  `Checking received identifier`, `Rejected by receive filter`, or
  `Slot 1: ...; slot 2: ...` on a two-slot carrier). `filters` (kinds `0` slot,
  `1` DCC, `2` RAN, `3` NAC) and `names` are the configured defaults that
  `receive_set` edits, spelled as `receive_set` takes them, so a client can read
  one before it replaces it (`enabled` is `0` or `1`, as `receive_set` takes it). A scan row's own overrides are not
  shown here.

### `result`: asynchronous completions

```json
{"type":"result","command":"tg_list_export","sequence":3,"ok":true,"policy_context":"1","policy_generation":2,"path":"/tmp/tg.csv"}
{"type":"result","command":"decryption_apply","sequence":4,"request_id":"9223372036854775809","status":1,"ok":true,"scope":"defaults"}
```

Every completion of these two commands is reported. `scan_list_set` results
are not sent here: read them with `get` (see [Scan lists](#scan-lists)). A `decryption_apply`
response carries the `request_id` its result will have; results of decryption
requests made by a frontend rather than the API are not sent. The decoder keeps
the last 64 results of each kind; should more complete before the server reads
them, it says so instead of skipping them silently:

```json
{"type":"result_gap","command":"decryption_apply","missed":3}
```

A `decryption_apply` result's `status` is a `DSD_APP_KEY_*` value (`1`
applied, `-1` invalid, `-2` stale, `-3` unavailable, `-4` file error, `-5`
busy, `-6` cancelled). A request still queued when the decoder stops is
reported as cancelled (a `tg_list_export` as `"ok":false`) before the server
closes the connections.

### `positions`: verified position reports

```json
{"type":"position","seq":57,"pos_stream":"8141360775346327461","pos_seq":12,"rev":40,"kind":1,
 "protocol":10,"slot":0,"flags":4,"lat":22.5000000,"lon":45.0000000,"alt_dm":1234,"err_m":10,
 "speed_dkmh":500,"heading_ddeg":900,"age_class":null,"sats":null,"fix_time":1700000000,
 "source_id":1234,"target_id":99,"source_text":"","label":"Unit 12",
 "sender_scope":{"kind":2,"a":0,"b":0},"reception_scope":{"kind":2,"a":0,"b":0},
 "identity_freq_hz":0,"freq_hz":0,"rx_time":1700000003,"rx_clock":0}
```

One line per position report the decoder kept in its position feed. These are
the checked reports that History and `-L` take (only reports whose own check,
a CRC, FEC or checksum, passed), D-STAR and M17 included, which `-L` leaves out.
A report that repeats its radio's last kept one unchanged within 30 s is not
kept again. Unchanged means where it was heard too: the same fix on the other
slot, on another frequency, on another system, on the other P25 phase or under
a new label is kept. Where no system names the reception (`reception_scope`
kind `0`), only an uninterrupted reception is the same place: the same fix after
a colour code change, a retune or a change of P25 phase is kept.

* `pos_stream` names the decoder run (a decimal string, like every 64-bit
  identifier) and `pos_seq` numbers the run's kept reports from `1`. A new run is
  a new `pos_stream`, numbered from `1` again. The stream carries a random
  number drawn when the decoder process starts, so a restarted decoder names
  its runs differently too: a client that reconnects after a restart never
  meets a `pos_stream` and `pos_seq` pair it saw from the earlier process.
* A subscriber is sent every report kept after its `subscribe` response (and
  possibly one kept in the instant before it), never the reports from before:
  there is no backlog, and `get` does not serve positions.
* A gap in `pos_seq` means reports this connection was not sent: kept while it
  was not subscribed, or, during a burst of more than 1,024 reports between two
  decoder publishes, overwritten before the server read them. A client that does
  not read fast enough is disconnected rather than sent a stream with holes in it
  (see above).
* `seq` is the global telemetry sequence, as on every other line.

| Field | Meaning |
| --- | --- |
| `rev` | Increases with every report the decoder admitted since it started, kept or not; orders reports across runs of one process. |
| `kind` | The report format: `1` DMR LRRP, `2` DMR LOCN, `3` DMR embedded GPS, `4` DMR USBD LIP, `5` LIP over DMR or UDP, `6` NMEA, `7` P25 Motorola APX, `8` P25 L3Harris, `9` NXDN GPS, `10` D-STAR DPRS, `11` M17 GNSS, `12` TETRA LIP. The values never change. |
| `protocol`, `slot` | The protocol it was heard on (a `DSD_SYNC_*` value, as the event rows' `systype`) and its over-the-air TDMA slot (`0` for slot 1, `1` for slot 2; `0` otherwise). The single-slot DMR decoder reports the slot the burst's CACH proved; one heard while no slot is proven (an inbound burst carries no CACH) has `slot` `0` and flag `1024`. |
| `flags` | Bits: `1` the source is a hash, not a radio ID (DMR USBD), cleared as for `2`; `2` the source could not be checked, so `source_id`, `target_id`, `source_text` and `label` are cleared, and so is bit `4`; `4` `target_id` is a talkgroup (clear: a radio); `8` the position's check is weak (DMR embedded GPS: a 5-bit checksum); `16` `speed_dkmh` is a lower bound; `32` `err_m` is a lower bound; `64` the heading is ambiguous; `128` the radio may have had no fix, so the position may be old; `256` the format rests on fewer than two sources; `512` the report carried an emergency indication (an L3Harris report's emergency bit; a LIP short report whose reason for sending is 2, "Emergency condition is detected", over DMR or TETRA); `1024` the TDMA slot it was heard on is not known (`slot` is then `0`, and the report is never taken as a repeat of another). |
| `lat`, `lon` | Degrees, seven decimals, north and east positive. |
| `alt_dm`, `err_m`, `speed_dkmh`, `heading_ddeg` | Altitude in decimetres, position error in metres, speed in 0.1 km/h, heading in 0.1 degree (`0`-`3599`). `null` when the report did not carry it. |
| `age_class`, `sats` | The LIP "time elapsed" code and the satellites in use; `null` when not sent. |
| `fix_time` | The report's own UTC time (Unix seconds), `null` when it carried none. A date sent with a two-digit year (NMEA RMC, DMR LOCN) is read in the century that puts it closest to when it was received, so within 50 years of it (a replayed capture: of the capture's time); a date no century within 50 years gives (29 February of a year 00 received in 2080) is `null`. |
| `source_id`, `target_id`, `source_text` | The sending radio (`0` for none), the target (`0` for none, and always `0` for TETRA LIP: the address an SDS comes with does not say whether it is a radio or a group), and the callsign for D-STAR and M17 (empty otherwise). A report that carries no sender of its own (DMR embedded GPS, a P25 L3Harris or Motorola link control or MAC) names the radio a checked message of the same call named, on the same reception: after a colour code, NAC or system change without the call ending it is `0` until such a message names the radio again. For DMR the burst must also come from the same kind of sender on the same slot: a repeater-mode burst after a direct-mode call whose terminator was missed is `0` until a checked message of the new transmission names the radio, and so is a direct-mode burst after it. For P25, a change of phase on the carrier between the naming message and the report (Phase 1 frames between two Phase 2 messages of one call) is another reception too. A P25 special address (`16777212` to `16777215`; a packet from a network address takes its low 24 bits) is never a sending radio: `0`, the target kept. A P25 message that names the call's talker from such an address is no evidence for the talker before it either: a report after it is `0` until a checked message names a radio. The same holds for a P25 radio named only by its home ID from another system (or before the system is known), or by a link control that needs a Source ID Extension. On a P25 Phase 1 transmission that shows two radios under one call (the same number named both ways, any Source ID Extension naming a subscriber unit other than the one that filled the call's source and its exact repeats, one corroborating a local talker included, or any Tait FQ-SUID; an extension naming unit 0 or a special address counts for nothing), no two-part L3Harris update makes a report for the rest of the transmission, and a single-message Motorola report stays `0` for the rest of it, even after a checked voice user names a radio again. |
| `label` | The source's name from the imported lists or a learned alias when the report was kept; empty when none. |
| `sender_scope`, `reception_scope`, `identity_freq_hz` | The sender's system and the system the report was heard on: `kind` `0` none, `1` P25 (`a` WACN, `b` system ID), `2` DMR, `3` NXDN, `4` TETRA (`a` MCC, `b` MNC), `5` P25 NAC only (`a` NAC), `64` EDACS (`a` is `65536` plus the site, `b` `65536` plus the system, each `0` when not known), `65` a control channel (`a` its frequency in Hz), `66` a tuned frequency (`a` in Hz). They differ only for a TETRA radio of another network. `identity_freq_hz` is the tuned frequency when the sender scope is a NAC only (two systems can share a NAC), else `0`. A track is the protocol family, `sender_scope`, `identity_freq_hz` and `source_id` or `source_text`. |
| `freq_hz` | The tuned frequency it was heard on, `0` when unknown. |
| `rx_time`, `rx_clock` | When it was kept (Unix seconds) and on which clock: `0` the system clock, `1` an I/Q replay's capture clock. |

## Command reference

Commands whose parameters are shown as `–` take none. Commands shown with
`{value:...}` take `params.value`; the others take the named fields. The ranges
in the table are the decoder's; the API refuses only values that do not fit the
field, and the decoder refuses the rest when it applies the command.

`reload_group_list` and `reload_channel_map` re-read the file the session uses.
The decoder decides which file that is when it applies the command, after a
`-Y` row's or trunk-scan target's own group list is set aside, so a row's file
never becomes the session's list. With a `value`, the file is reloaded only when
it is the one in use (an exact path match); otherwise nothing changes and the
decoder only logs it (no notice). `reload_group_list` without a `value` reloads
the configured group file, and fails with a notice when none is set;
`reload_channel_map` needs a `value`. As for the imports, `"status":"queued"`
means only that the command was queued: the reload's outcome (rows loaded, an
empty list, or why the file was refused and the list kept) is in the notice line
(`status.message`). A group list reload that works clears temporary talkgroup
avoids and call skips, as an import does.

| Command | Parameters |
| --- | --- |
| `toggle_mute` | – |
| `toggle_compact` | – |
| `history_cycle` | – |
| `slot1_toggle` | – |
| `slot2_toggle` | – |
| `slot_pref_cycle` | – |
| `gain_delta` | `{value:int}` |
| `again_delta` | `{value:int}` |
| `trunk_toggle` | – |
| `scanner_toggle` | – |
| `payload_toggle` | – |
| `p25_ga_toggle` | – |
| `tg_hold_toggle` | `{value:slot 0\|1}` (releases a hold, else holds the slot's call when it has a talkgroup or radio ID; an M17, D-STAR or YSF call has none) |
| `lpf_toggle` | – |
| `hpf_toggle` | – |
| `pbf_toggle` | – |
| `hpf_d_toggle` | – |
| `aggr_sync_toggle` | – |
| `call_alert_toggle` | – |
| `call_alert_events_set` | `{value:event mask 0..255}` |
| `const_toggle` | – |
| `const_norm_toggle` | – |
| `const_gate_delta` | `{value:number}` |
| `eye_toggle` | – |
| `eye_unicode_toggle` | – |
| `mouse_wheel_toggle` | – |
| `eye_color_toggle` | – |
| `fsk_hist_toggle` | – |
| `spectrum_toggle` | – |
| `spec_size_delta` | `{value:int}` |
| `input_vol_cycle` | – |
| `eh_next` | – |
| `eh_prev` | – |
| `eh_toggle_slot` | – |
| `ppm_delta` | `{value:int}` |
| `invert_toggle` | – |
| `mod_toggle` | – |
| `dmr_reset` | – |
| `gain_set` | `{value:0=auto,0.001..50}` |
| `again_set` | `{value:0=auto,1..100}` |
| `input_warn_db_set` | `{value:dB}` |
| `input_monitor_toggle` | – |
| `cosine_filter_toggle` | – |
| `tcp_connect_audio` | – |
| `rigctl_connect` | – |
| `return_cc` | – |
| `channel_cycle` | – |
| `channel_cycle_prev` | – |
| `symcap_save` | – |
| `symcap_stop` | – |
| `replay_last` | – |
| `wav_start` | – |
| `wav_stop` | – |
| `stop_playback` | – |
| `trunk_wlist_toggle` | – |
| `trunk_priv_toggle` | – |
| `trunk_data_toggle` | – |
| `trunk_enc_toggle` | – |
| `wav_toggle` | – |
| `enc_lockout_clear` | – |
| `scan_hold_toggle` | – |
| `scan_avoid` | – |
| `scan_avoid_clear` | – |
| `scan_avoid_remove` | `{kind:lcn\|trunk_scan,instance,list_rev,row,frequency_hz,session,target_id}` |
| `scan_list_set` | `{list:1..8\|all,enabled:0\|1,session}` |
| `scan_resume` | – |
| `quit` | – |
| `force_priv_toggle` | – |
| `force_rc4_toggle` | – |
| `trunk_group_toggle` | – |
| `sim_nocar` | – |
| `mod_p2_toggle` | – |
| `lockout_slot` | `{value:slot 0\|1}` |
| `m17_tx_toggle` | – |
| `provoice_esk_toggle` | – |
| `provoice_mode_toggle` | – |
| `skip_slot` | `{value:slot 0\|1}` |
| `ui_msg_clear` | – |
| `eh_reset` | – |
| `event_log_disable` | – |
| `event_log_set` | `{value:path, <=1023 bytes}` |
| `lcw_retune_toggle` | – |
| `p25_cc_cand_toggle` | – |
| `reverse_mute_toggle` | – |
| `dmr_le_toggle` | – |
| `all_mutes_toggle` | – |
| `inv_x2_toggle` | – |
| `inv_dmr_toggle` | – |
| `inv_dpmr_toggle` | – |
| `inv_m17_toggle` | – |
| `wav_static_open` | `{value:path, <=1023 bytes}` |
| `wav_raw_open` | `{value:path, <=1023 bytes}` |
| `record_unknown_only_set` | `{value:0\|1}` |
| `analog_record_max_gap_set` | `{value:ms 0..10000, <=200 off}` |
| `analog_record_preroll_set` | `{value:ms 0..1000, 0 off}` |
| `dsp_out_set` | `{value:filename, <=255 bytes}` |
| `symcap_open` | `{value:path, <=1023 bytes}` |
| `symbol_in_open` | `{value:path, <=1023 bytes}` |
| `input_wav_set` | `{value:path, <=2047 bytes}` |
| `input_sym_stream_set` | `{value:path, <=2047 bytes}` |
| `input_set_pulse` | – |
| `udp_out_cfg` | `{host,port <=65533}` |
| `tcp_connect_audio_cfg` | `{host,port}` |
| `rigctl_connect_cfg` | `{host,port}` |
| `udp_input_cfg` | `{bind,port}` |
| `rtl_enable_input` | – |
| `rtl_restart` | – |
| `rtl_set_dev` | `{value:device index}\|{serial:USB serial}` |
| `rtl_set_freq` | `{value:Hz}` |
| `rtl_set_gain` | `{value:int}` |
| `rtl_set_ppm` | `{value:int}` |
| `rtl_set_bw` | `{value:kHz}` |
| `rtl_set_sql_db` | `{value:dB}` |
| `rtl_set_vol_mult` | `{value:int}` |
| `rtl_set_bias_tee` | `{value:0\|1}` |
| `rtltcp_set_autotune` | `{value:0\|1}` |
| `rtl_set_auto_ppm` | `{value:0\|1}` |
| `manual_tune` | `{value:Hz}` |
| `tuner_release` | – |
| `mod_set` | `{value:0=C4FM\|1=QPSK\|2=GFSK}` |
| `decode_mode_set` | `{value:decode mode 1..17}` |
| `trunk_set` | `{value:0\|1}` |
| `airspy_set` | `{key,value}` |
| `airspy_enable_input` | – |
| `rtl_set_sql_setting` | `{mode:0=level\|1=auto\|2=noise,level,margin_db}` |
| `rigctl_set_mod_bw` | `{value:Hz}` |
| `tg_hold_set` | `{value:talkgroup or radio ID 1..16777215, 0 releases}`. A value that does not fit 32 bits is `invalid_params` and nothing is queued; 16777216 to 4294967295 is queued, then refused by the decoder with a notice (`status.message`) and the hold kept |
| `hangtime_set` | `{value:seconds}` |
| `slot_pref_set` | `{value:0=slot 1\|1=slot 2\|2=auto}` |
| `slots_onoff_set` | `{value:mask}` |
| `scan_voice_only_set` | `{value:0\|1}` |
| `scan_skip_silent_set` | `{value:0\|1}` |
| `scan_voice_qualify_ms_set` | `{value:ms 100..600000}` |
| `scan_voice_hold_ms_set` | `{value:ms 100..600000}` |
| `nfm_bandwidth_set` | `{value:Hz 8000..25000, 0=default}` |
| `am_bandwidth_set` | `{value:Hz 5000..20000, 0=default}` |
| `tone_filter_set` | `{mode:0\|1\|2,list,keep_list}` |
| `receive_set` | `{kind:0..4,enabled:0\|1,allow,block,names}` |
| `scan_row_edit` | `{scanner,session,row,mode,target_id,field,action,squelch_db,squelch_mode,squelch_margin_db,width_hz,tone_mode,tone_list,gain_db,receive:{kind,enabled,allow,block,names}}` |
| `pulse_out_set` | `{value:name, <=511 bytes, ""=default}` |
| `pulse_in_set` | `{value:name, <=511 bytes}` |
| `input_vol_set` | `{value:mult 1..16}` |
| `lrrp_set_home` | – |
| `lrrp_set_dsdp` | – |
| `lrrp_set_custom` | `{value:path, <=1023 bytes}` |
| `lrrp_disable` | – |
| `import_channel_map` | `{value:path, <=1023 bytes}` |
| `import_group_list` | `{value:path, <=1023 bytes}` |
| `import_keys_dec` | `{value:path, <=1023 bytes}` |
| `import_keys_hex` | `{value:path, <=1023 bytes}` |
| `import_channel_map_clear` | – |
| `import_group_list_clear` | – |
| `import_keys_clear` | – |
| `import_p25_bandplan` | `{value:path, <=1023 bytes}` |
| `export_p25_bandplan` | `{value:path, <=1023 bytes}` |
| `reload_group_list` | `{value?:path expected in use, <=1023 bytes; none = the configured file}` |
| `rr_apply_import` | `{decode_mode,edacs_ea,edacs_esk,simulcast_qpsk,p25_prefer_candidates,trunking,scanner,chan_path,group_path,tune_hz}` |
| `rr_account_set` | `{username,app_key}` |
| `import_src_list` | `{value:path, <=1023 bytes}` |
| `import_src_list_clear` | – |
| `reload_channel_map` | `{value:path expected in use, <=1023 bytes}` |
| `p25_p2_params_set` | `{wacn,sysid,cc}` |
| `tg_listen_set` | `{id_start,id_end,listen,table_index,pattern,policy_context,policy_generation}` |
| `tg_listen_set_all` | `{listen,tags}` |
| `tg_row_set` | `{id_start,id_end,fields,listen,priority,preempt,name,tags,record,policy_context,policy_generation,table_index,pattern}` |
| `tg_row_remove` | `{id_start,id_end,policy_context,policy_generation,table_index,pattern}` |
| `tg_list_export` | `{path,policy_context,policy_generation}` |
| `tg_selection_set` | `{path,count,listening,policy_context,policy_generation}` |
| `tg_lockout_persist_set` | `{value:0\|1}` |
| `tg_session_avoid_clear` | `{value:policy context}` |
| `ui_show_dsp_panel_toggle` | – |
| `ui_show_p25_metrics_toggle` | – |
| `ui_show_p25_affil_toggle` | – |
| `ui_show_p25_neighbors_toggle` | – |
| `ui_show_p25_iden_toggle` | – |
| `ui_show_p25_ccc_toggle` | – |
| `ui_show_channels_toggle` | – |
| `ui_show_p25_callsign_toggle` | – |
| `ui_show_unit_activity_toggle` | – |
| `key_basic_set` | `{value:uint32}` |
| `key_scrambler_set` | `{value:uint32}` |
| `key_rc4des_set` | `{value:uint64}` |
| `key_hytera_set` | `{H,K1,K2,K3,K4}` |
| `key_aes_set` | `{K1,K2,K3,K4}` |
| `key_tyt_ap_set` | `{value:32 or 64 hex digits, <=255 bytes}` |
| `key_retevis_rc2_set` | `{value:32 or 64 hex digits, <=255 bytes}` |
| `key_tyt_ep_set` | `{value:32 hex digits (spaces and 0x allowed), <=255 bytes}` |
| `key_ken_scr_set` | `{value:whole number 0..32767, <=127 bytes}` |
| `key_anytone_bp_set` | `{value:hex 0..FFFF, <=127 bytes}` |
| `key_xor_set` | `{value:bits:hex[:offset[:step]], <=255 bytes}` |
| `m17_user_data_set` | `{value:string, <=49 bytes}` |
| `key_direct_set` | `{key_type,value}` |
| `force_key_set` | `{value:0\|1\|2}` |
| `decryption_apply` | `{type,value,hex,dec,map,profile,force,source,scope,fields,target_id,tune_generation,key_epoch}` |
| `dsp_op` | `{op,a,b,c,d}` |
| `config_apply` | `{sections:{section:{key:value}}}` |
| `config_metadata_set` | `{autosave_enabled,path}` |

### Structured command details

* **`rtl_set_dev`**: selects the local RTL-SDR by index (`{"value":1}`) or by
  USB serial (`{"serial":"00000001"}`), exactly one of the two. A serial is
  matched exactly, and a serial made of digits (`"1090"`) stays a serial. It
  must be up to 127 printable characters with no `:` or `"` and no space at
  either end, or the command is `invalid_params`, never cut. An index drops a
  serial selection. With the RTL-SDR running, the stream reopens on the new
  dongle; when that dongle does not start, the one that ran is put back and the
  status message says `Failed: RTL device -> serial ...`. When that one does
  not start again either, the message ends with `; no radio input is running`,
  as after any command that leaves the session without its radio input, except
  a config, whose message begins with `Config not applied; no input running:`. The spec a config save
  writes names the new dongle. With an audio input running, the selection is
  written into the RTL-SDR spec the next switch to the radio opens; it is
  refused (`Unsupported: ...`) when that switch would open another radio, such
  as a remembered rtl_tcp server. An `rtltcp` input has no local dongle to select:
  the decoder refuses it (`Unsupported: ...`) and does not reconnect the server.
* **`pulse_out_set`**: moves the running output to the sound device named
  (`""` is the default device), muted or not. The new device opens before the
  old one closes: one that does not open leaves the output playing where it
  was, and the status message says `Failed, output unchanged (see log): ...`.
  The device is the one a config save writes. Under PipeWire a name no device
  has plays on the default device without an error (PulseAudio refuses it).
* **`udp_out_cfg`**: sends the audio to `host:port` and the analog and source
  audio to port + 2, and closes the sound device. A host that does not resolve
  or a port above 65533 keeps the output as it was (`Failed, output unchanged
  ...`). It is refused while M17 UDP/IP frames are decoded (`-fU`): the UDP
  output cannot be retargeted while `-fU` runs. Switching to a local sound
  device is not refused. The frames arrive on a socket of the receiver's own.
* **`symcap_save`**: starts a symbol capture named from the date and time
  (`YYYYMMDD_HHMMSS_dibit_capture.bin`), which a new file replaces every hour.
  It never writes over a file: a name already taken (a second save in the same
  second), a file that cannot be opened or a header that cannot be written
  fails the command, with the reason in the log and `Failed: Symbol capture
  save -> <name> (see log)` in `status.message`. No capture then runs and no
  `DSD-neo Dibit Capture File Started` event is posted; a capture the save closed is still the one
  `replay_last` replays. An hourly file that cannot be opened stops the capture
  the same way (`Failed: Symbol capture rotation -> <name>; capture stopped
  (see log)`). `symcap_open` names its own file, which is never replaced by
  the hourly rotation, even when it replaces a `symcap_save` capture.
* **`airspy_set`**: `key` is the full canonical config key, such as
  `airspy_lna_gain` (see [docs/config-system.md](config-system.md)), and `value`
  its text.
* **`rtl_set_sql_setting`**: the whole squelch setting. `mode` is `0` level, `1`
  auto (follows the noise floor) or `2` noise (FM quieting); `level` is the
  level-mode threshold in mean-power units (`0` = off) and `margin_db` the
  auto/noise margin (3..30 dB).
* **`tone_filter_set`**: `mode` is `0` off, `1` allow, `2` block; `list` is the
  `/`-separated CTCSS/DCS list. `keep_list:true` changes only the mode and keeps
  the configured list (`list` must then be absent or empty).
* **`receive_set`**: replaces one configured filter (`kind`: `0` slot, `1` DCC,
  `2` RAN, `3` NAC), or the complete naming table (`kind:4`). `enabled` is `0`
  or `1` (omitted: `0`, so the filter is off); `allow` and `block` are
  slash-separated identifier strings, with NACs in hexadecimal (omitted: empty).
  Read the current values from `status.receive` first. Block wins; an empty allow list admits any known identifier.
  `names` uses the shared naming-option grammar, for example
  `--dcc-name "7=Hospital" --tone-name "141.3=Traveler"`. Naming alone does not
  filter. Invalid input rejects the whole edit. A channel override continues to
  apply until that channel is left. See [Receive filters and service names](cli.md#receive-filters-and-service-names).
* **`scan_row_edit`**: a session edit of the scan row on air. Quote `scanner`,
  `session`, `row`, `mode` and `target_id` from `status.scan_row`; `field` is one
  `DSD_SCAN_ROW_FIELD_*` (`1` squelch, `2` width, `4` tone, `8` gain,
  `16` slot filter, `32` DCC, `64` RAN, `128` NAC, `256` service names) and `action`
  one `dsd_scan_row_edit_action` (`1` set, `2` inherit, `3` reset). For a set,
  give the field's value: `squelch_db` (or `squelch_mode` with
  `squelch_margin_db`), `width_hz`, `tone_mode` with `tone_list`, `gain_db`, or
  a nested `receive` object with the same fields as `receive_set`. A disabled
  filter overrides an inherited enabled filter; inherit restores the configured
  default, and reset restores the imported list value. Capture the row context
  when an editor opens: a moved scan may edit that captured row for its next
  visit, but a replaced list or session is rejected. These edits do not write CSVs.
  See [`include/dsd-neo/app_control/commands.h`](../include/dsd-neo/app_control/commands.h).
* **`tg_row_set`**: `fields` is a bitmask (`1` listen, `2` priority, `4` preempt,
  `8` name, `16` tags, `32` record); fields not in the mask keep their value.
  `record` is applied after `listen` in the same edit, and a row that is not
  listening records nothing whatever `record` says.
  `policy_context` and `policy_generation` (from `status.tg_policy`) are
  required, as they are for `tg_row_remove`, `tg_list_export` and
  `tg_selection_set`. A captured pair stays valid while only learned
  over-the-air aliases and session avoids change the list; a reload, a clear,
  another list or any edit of a talkgroup row makes it stale (`-2`).
* **`gain_set`, `again_set`**: the digital output gain (`-g`) and the analog
  output gain (`-n`), see [docs/cli.md](cli.md#levels--audio). `value` is a
  number, whole or fractional (`0.5`, `37.5`). `gain_set`: `0` is auto and
  `0.001..50` a fixed gain (`1` is the reference level); any other value, such
  as `0.0004`, `51` or `-1`, is refused with `invalid_params`. `again_set`:
  anything under `1` (`0`, `0.5`, `-1`) is auto and `1..100` a fixed gain (`50`
  is the reference level); a value above `100` is refused with
  `invalid_params`. A refused value leaves the gain as it was; nothing is
  clamped. `gain_delta` and `again_delta` step the gain by `value` whole units:
  from auto a digital step counts from `0` (so `1` lands on `1`) and an analog
  step from `50`, a step below the lowest fixed value goes back to auto, and a
  step above the top stops there.
* **`record_unknown_only_set`**: `1` records only talkgroups the group list
  does not know (`--record-unknown-only`, see [docs/cli.md](cli.md)), `0` every
  call the list lets record. Like the WAV commands it waits while the decoder
  holds a carrier and is refused while Signal search runs.
* **`analog_record_max_gap_set`**: the longest pause, in ms, that keeps a
  conventional analog call in one recording and one history row
  (`--analog-record-max-gap-ms`, see [docs/cli.md](cli.md)). `200` or less
  turns it off; a value outside `0..10000` is refused. It works only while
  per-call recording (`-P`) is on; with it off, calls end as before. A call held through a
  pause takes the new value right away: lowered below the pause so far, or turned
  off, the call ends at its last audio. Like `record_unknown_only_set` it waits
  while the decoder holds a carrier and is refused while Signal search runs.
* **`analog_record_preroll_set`**: how much of the audio heard just before a
  conventional NFM call, in ms, each new recording of it starts with
  (`--analog-record-preroll-ms`, see [docs/cli.md](cli.md)). `0` turns it off;
  a value outside `0..1000` is refused. It works only while per-call recording
  (`-P`) is on. Applying it drops the audio held so far, even when the value
  does not change, so the next recording starts with audio heard after it.
  Like `record_unknown_only_set` it waits while the decoder holds a carrier
  and is refused while Signal search runs.
* **Row token (`tg_listen_set`, `tg_row_set`, `tg_row_remove`)**: the optional
  `table_index` names one row of the list: its 0-based position in the
  effective list (file order, then rows added at run time). The row there must
  still have the request's `id_start`/`id_end`, or for a digit-pattern row the
  request's `pattern` (for example `12*`; `id_start`/`id_end` may then be
  omitted and must be `0`), or the edit is refused and nothing changes. A token
  edits that row even when an identical row comes before it. Without
  `table_index` the edit is bounds-only, as before: it addresses the first
  talkgroup row with those bounds, and `tg_listen_set` adds a missing exact ID.
  A pattern row can only be addressed with its `table_index`. `tg_listen_set`
  requires `policy_context` and `policy_generation` with a `table_index`, and
  checks them whenever they are given; without them a bounds-only
  `tg_listen_set` is applied unchecked.
* **`tg_selection_set`**: `path` names a CSV of `table_index,kind,start,end,pattern`
  rows the decoder reads (`kind`: `0` exact, `1` range, `2` pattern; `pattern`
  empty except on a pattern row, whose bounds are `0,0`; a `table_index` of `-1`
  is a heard talkgroup not on the list, one non-zero exact ID). The older
  `table_index,start,end` rows are still read. `count` is the number of rows,
  `listening` the value to apply.
* **`import_src_list`**: `value` is the path of a source ID list CSV. It replaces
  the radio ID list, its names and, when the file has policy columns, its radio
  rules; a call in progress keeps its receiver, and its audio and recording
  follow the new rules
  ([Source ID List CSV](csv-formats.md#source-id-list-csv---src-csv-file--trunking-src_csv)).
  `import_src_list_clear` removes both. Rows of either list may be digit
  patterns ([Digit patterns](csv-formats.md#digit-patterns)).
* **`decryption_apply`**: `type` (`basic`, `hex`, `rc4`, `scrambler`,
  `m17_scrambler`, `m17_aes`), `value`, `hex`/`dec` key CSV paths, `map` (DMR
  key-map CSV), `profile`, `force`, `source` (`0`..`3`, default `2` direct) and
  `scope` (`0` defaults, `1` the scan target on air, which also needs
  `target_id`, `tune_generation` and `key_epoch` from `status.decryption`).
  `fields` (bitmask: `1` material, `2` map, `4` force) defaults to the fields
  the request names, even with an empty value: `value`, `hex`, `dec` or
  `source` edit the material (`{"source":0}` clears it), `map` the key map
  (`"map":""` clears it), `force` the force setting. The response carries the
  `request_id` of the later `result`. `profile` is empty (no profile) or a
  reference of 1 to 63 letters, digits, `_` or `-`, not starting with `-`; any
  other value is `invalid_params` and nothing is queued, the message never
  showing it:
  `profile must be empty, or 1 to 63 letters, digits, '_' or '-', not starting with '-'`
  (one longer than 63 bytes gets the generic message). The decoder refuses such
  a request from any other frontend the same way.
* **`key_tyt_ap_set`**, **`key_retevis_rc2_set`**, **`key_tyt_ep_set`**,
  **`key_ken_scr_set`**, **`key_anytone_bp_set`** and **`key_xor_set`**: the
  decoder applies `value` whole or not at all. A missing value, one that is not
  a string, or one longer than the limit in the table is `invalid_params` with
  the generic message. A value the key's grammar does not take, an empty value
  (`{"value":""}`) or blanks alone included, is `invalid_params` and nothing is
  queued; the message names what the key takes, never the value:
  `value must be 32 hex digits (spaces and 0x allowed)` (TYT EP),
  `value must be 32 or 64 hex digits` (TYT AP and Retevis AP),
  `value must be a whole number from 0 to 32767` (Kenwood),
  `value must be a hex value from 0 to FFFF` (Anytone BP), and for the XOR
  keystream `value must be bits:hex[:offset[:step]]` when the value is not of
  that shape, otherwise `value: <reason> (format bits:hex[:offset[:step]])`
  with the parser's fixed reason (for example `length must be decimal 1..882
  bits`). These are the command line's checks. The decoder still checks every
  value it applies: an empty value is refused there with the notice line
  (`status.message`) `Refused: <key> -> empty value; key unchanged`, naming the
  key and never the value, and other frontends get the same refusal for a value
  past the limit (`... -> longer than <max> characters; key unchanged`) or a
  request that is not one whole value (`... -> malformed request; key unchanged`). A whole value reports its outcome there too:
  `Applied: <key> loaded`, or `Applied: <key> loaded, replacing the <other key>` when the Kenwood, Anytone BP or XOR
  keystream takes over from another of those three, which share one keystream and so apply one at a time;
  `Refused: <key> -> must be <what it takes>; key unchanged` for a value the key's grammar
  does not take, the command-line option's (TYT EP: 32 hex digits, spaces and `0x` allowed; TYT AP and Retevis AP:
  32 or 64 hex digits; Kenwood: a whole number from 0 to 32767; Anytone BP: a hex value from 0 to FFFF), and for the
  XOR keystream `Refused: XOR keystream -> <reason>; key unchanged` with the parser's fixed reason; or
  `Failed: Retevis AP keystream not loaded (out of memory); key unchanged`. A refused or failed value never loads
  part of itself, keeps the key in force and its lockout state, and the result is an invalid payload or a failure,
  not a completion.
* **`dsp_op`**: `op` is a `dsd_app_dsp_op` value; `a`..`d` default to 0 and mean
  what that op says in `commands.h`.
* **`config_apply`**: builds a user config from INI-style
  `section → key → value` pairs, starting from the defaults the INI loader
  starts every file from, and applies it as loading that file would. A section
  with no keys counts, as an empty `[section]` does (`"analog":{}` puts the
  analog settings back to their defaults). String, number and boolean values
  are accepted; unknown keys are ignored, as in a file. See
  [docs/config-system.md](config-system.md) for the keys.

  Settings that only a restart puts in place keep their running values: the
  frontend, `[trunk_scan] enabled`, `[trunking] chan_csv` (the channel map is
  imported at startup only), an Airspy input chosen over a non-radio input, and
  while a trunk scan runs its target list and its dwell and hold defaults.
  `status.message` names them (`Config applied; restart to use the new channel
  map`), after any other message the apply left. The applied values wait for
  the next start: every save, the exit autosave included, writes them, so the
  restart runs them. A later config that names the running value again takes
  one back, and a channel-map import or clear sets the map at once. An apply
  that fails (an output reconfigure, say) is reported as failed even when it
  also needs a restart.

  A new `[input] digital_resample`, SoapySDR device setting or gain in force
  restarts a running radio receiver on its channel, unless the `[input]` names
  another radio input, which opens instead (see
  [config-system.md](config-system.md)). `digital_resample` needs no source
  beside it; a SoapySDR setting is read only beside `source = "soapy"`, which
  restarts the running device when the `soapy_args` it names are that device's
  and opens another one (the default, with none named) when they are not.
  An `airspy` `[input]` over a running Airspy reopens it for a new frequency,
  bias tee setting or gain its gain mode uses too; its squelch and volume alone
  apply live. While a
  `-Y` or trunk scan runs and goes on, the `[input]` of any radio leaves the
  receiver on the scan's row. While a tune is unanswered a config that restarts
  or reopens the receiver, or names an Airspy's frequency, is refused whole, with
  nothing changed (`Config not applied: a tune is in progress; load it again`):
  send it again. An Airspy's frequency such a scan overrides does not count: a
  config that would change nothing else on it is taken during a row's tune too.

  A config whose next start startup would refuse (a global `chan_csv` or
  `p25_bandplan_csv`, or `scanner = true` with trunking off, beside an enabled
  trunk scan, or a trunk scan without `targets_csv`) is refused whole before
  anything changes, with the rule in `status.message` (`Config not applied:
  trunking.chan_csv cannot be combined with trunk_scan.enabled`); a rule the
  session's save already breaks refuses only a config that breaks another.
  While a trunk scan waits for the next start, `scanner_toggle` will not start
  the scanner (`Scanner not started: ...`), and channel-map and band-plan
  imports are refused the same way. A config whose input does not start is
  rolled back and, like a refused one, leaves nothing waiting for the next
  start. A value waiting for the next start, an earlier config's or this
  config's own, that would then break those rules beside what the session keeps
  (the scanner, a paused `-Y` scan, a band plan) is dropped, and
  `status.message` says so (`...; the trunk scan waiting for a restart is
  dropped`).

  Under a trunk scan, running or paused, `[trunking] enabled = true` is the
  setting the scan puts back at shutdown and a save writes, not the parked
  target's; `enabled = false` leaves that setting as it was, as it leaves
  trunking on in any session (only `scanner = true` takes the tuner from
  trunking, and that is refused beside a trunk scan). Over a paused `-Y` scan, a
  config without `[trunking]` keeps the pause; trunking on or `scanner = false`
  stops it; `scanner = true` resumes it. A config whose input does not start
  keeps the pause.

  ```json
  {"cmd":"config_apply","params":{"sections":{
     "mode":{"decode":"p25p1"},
     "trunking":{"enabled":true}}}}
  ```

* **`nfm_bandwidth_set`**, **`am_bandwidth_set`** and **`rigctl_set_mod_bw`**: on
  a radio input a width is the channel filter. On audio input with a rigctl peer
  (`-U`), which demodulates it, a width is the passband the peer is asked for,
  and `-B` (`rigctl_set_mod_bw`) stands in for an unset NFM width on the FM
  monitor (see `-B` in [docs/cli.md](cli.md#trunking--scanning)). While the
  monitor of that kind runs, a value that changes the passband in force is asked
  of the peer when the command applies; one the peer refuses, or whose reply is
  lost, is put back, and `status.message` says why (`Refused: NFM bandwidth ->
  20 kHz: the rigctl peer refused the passband`). Off that monitor (a digital
  mode, or a typed digital row on air) the value is stored for the next tune
  that asks for it.
* **`decode_mode_set`** and **`rr_apply_import`**: `decode_mode` is a
  `dsdneoUserDecodeMode` (`1` auto, `2` P25p1, `3` P25p2, `4` DMR, `5` NXDN48,
  `6` NXDN96, `7` X2-TDMA, `8` YSF, `9` D-STAR, `10` EDACS/ProVoice, `11` dPMR,
  `12` M17, `13` TDMA, `14` analog, `15` DMR mono, `16` AM, `17` TETRA). AM on
  an input that delivers demodulated audio, and TETRA on one that is neither an
  I/Q radio nor a symbol capture, are refused, and `status.message` says why;
  for `decode_mode_set`, TETRA at a DSP rate that is not a multiple of 18 kHz
  from 36 to 144 kHz is kept, with a message naming the fix (`rtl_set_bw` 72 on
  any radio input, an Airspy included).
* **`rr_apply_import`**: the response only acknowledges the queue; the outcome
  arrives in `status.message`. Everything the decoder can check is checked
  before anything changes, and a refused import changes nothing (`Failed: RR
  import -> <reason>`): a running trunk scan, or one waiting for the next start
  beside a channel map or the scanner; AM or TETRA on demodulated audio; TETRA
  on a radio input (RTL-SDR, rtl_tcp, SoapySDR or Airspy) off the 72 kHz DSP
  bandwidth (`Failed: RR import -> TETRA needs 72 kHz DSP bandwidth; set it and
  import again`), or in a `--tetra-uplink` session; an AM or Analog width the front end cannot take; a
  running I/Q replay that cannot run the mode, or an I/Q stream whose rate cannot
  (`TETRA cannot use this I/Q stream's rate; send 48 or 96 kHz instead`); and a
  CSV that cannot be read.
  After that, a mode change that fails (a replay that does not reopen at the
  new rate, say) keeps its own message, which names the reason, and the import
  goes no further; a CSV that cannot be loaded by then is reported as a partial
  apply naming what did take (`Failed: RR import -> channel map not loaded;
  mode and talkgroups applied`). On an I/Q replay or an I/Q stream the
  import never tunes, even with a rigctl radio connected. Success reads
  `Applied: RR import (<mode>)`, with what the mode change had to say (a
  replay's new rate) in place of the reminder to save. The tune's outcome
  arrives in `status.message` too, never in the response: a tune that fails is
  a partial apply (`Failed: RR import -> tune to <MHz> MHz failed; mode
  applied`); a busy tuner takes nothing (`Deferred; retry: RR import -> tune to
  <MHz> MHz deferred (tuner busy); ...`); a tune still on its way ends the
  import's message in `tuning to <MHz> MHz`. A later failure always arrives in
  `status.message` (`Failed: RR import -> tune to <MHz> MHz failed; ...`); a
  landing (`...; tuned to <MHz> MHz`) or an interruption (`Interrupted: RR
  import -> tune to <MHz> MHz; ...`) replaces the import's message only while
  it is still up.
* **`rtl_set_freq`**: tunes to `value` Hz, as the terminal's frequency entry
  does. It is refused during an I/Q replay or I/Q stream and for `0`.
  * When `value` is exactly the frequency of a row of the scan in force (a `-Y`
    list of your own, running or paused, or a trunk-scan target), the scan goes
    to that row and holds it there with the row's own settings: its mode,
    options, keys, receive profile, gain and name, as at any visit. A running
    scan switches to the row; a paused one resumes at it; a scan already on the
    row only holds it (after the radio stream restarts it is not sure of the row
    on air until its next tune, so it tunes the row again, which ends a call in
    progress). The scan tunes the row as it tunes any row, both a rigctl peer
    and the radio where the scan uses both. A trunked target parks on its
    control channel, so the receiver may end up on another frequency than
    `value`. `status.message` says `Holding: <name>`, adds `(1 of 2)` when
    several rows share the frequency (`L` and `J` reach the others), and names a
    trunked target's control channel. A `-Y` row is named by its label, else
    `row N`; a trunk-scan target by its place in the list and its label, or its
    id when it has none (`#3 County Fire`), as the scan avoid messages name it.
    A tune still on its way says `Going to <name>: waiting for the tune`
    (`Resuming scan at <name>: ...` over a paused `-Y` list), and its landing or
    failure arrives in `status.message` later. `status.scan` reads `hold` and
    `entry_hold` true once it lands. A go-to refused, deferred or not set up at
    once fails the command, and `status.message` says `Failed: tune to <name>`,
    `Deferred; retry: tune to <name>` or `Failed: <name> could not be set up`,
    each ending `; scan stays paused` while the scan is paused. A trunked
    target's failed tune also names the frequency it tried, its control
    channel: `Failed: tune to #3 County (851.012500 MHz)`. A row that is
    avoided, in no list that is on, or whose width the input cannot run is not
    taken: the entry is a plain one, below, and its message ends with the reason
    (`; fire-dispatch is avoided`, `; #3 County Fire is in no list that is on`,
    `; fire-dispatch's width does not fit`; `that row` or `that target` in place
    of a name too long to fit).
  * Otherwise, with single-system P25 trunking on and no scan, it selects that
    control channel. Otherwise it tunes a rigctl peer when one is in use, else
    the radio, and once the tune is accepted (applied, or still pending on the
    tuner) a running `-Y` scan or trunk scan pauses: the scan keeps its list,
    cursor, avoids and session edits, the receiver stays on `value` with the
    configured decoder, and `status.message` ends in `; scan paused`. A refused
    or deferred tune changes nothing and says why. An entry while a scan is
    paused only tunes; the scan stays paused.
* **`channel_cycle`** and **`channel_cycle_prev`**: one step forward or back
  through the list the session runs: the trunk-scan targets, a `-Y` channel
  map, the P25 control-channel candidates (`-^`) or the channel list, with the
  same skip rules either way. Each is refused during an I/Q replay or I/Q stream, while
  Signal search runs, while the scan is paused, and without a tuner (a radio
  input or a rigctl peer); `status.message` gives the reason.
* **`tuner_release`**: hands the tuner to the operator. Trunking (`-T`) stops; a
  running `-Y` scan or trunk scan pauses where it is (`Automatic tuning
  paused`). A scan already paused stays paused. A trunk scan that cannot pause
  keeps trunking and fails the command (`Trunk scan active: pause
  unavailable`).
* **`scanner_toggle`**: the terminal's `y`. A paused scan resumes; a running
  trunk scan pauses where it is (it cannot be stopped at runtime); a running
  `-Y` scan stops, and with none running `-Y` starts. A `-Y` resume still
  waiting for its row's tune is left alone. A running scan holding the row a
  frequency entry picked (`status.scan.entry_hold`) continues instead (`Scan
  continues`), and one still going there says it is waiting: neither pauses
  nor stops the scan.
* **`lockout_slot`**, **`skip_slot`**: act on whatever call is on the slot when
  the decoder takes the command, which can be another call than the one the
  client last read. Both take a group call's talkgroup; `skip_slot` also skips a
  private call by the radio it is to, which `lockout_slot` refuses. To block a
  talkgroup by its number, send `tg_listen_set` with `listen` `0`; to hold one,
  `tg_hold_set`.
* **`scan_hold_toggle`**: holds, or lets go of, the `-Y` row or trunk-scan
  target on air when the decoder takes the command. While a paused `-Y` scan
  resumes at a typed frequency, it takes back the hold that entry will set.
* **`scan_avoid`**: avoids the `-Y` row or trunk-scan target on air when the
  decoder takes the command for the rest of the session, and steps on. It needs
  a running scan (refused while paused), and the last usable row or target is
  never avoided.
* **`scan_avoid_clear`**: puts every avoided channel back. It works whenever
  avoids exist: with the scan running or paused, and for `-Y` rows also after
  `-Y` stopped or under `-T`, whose control-channel hunts skip avoided rows.
* **`scan_avoid_remove`**: puts one avoided channel back. Send the identity of
  an entry from `get {"what":"scan_avoids"}`: for `"kind":"lcn"` its
  `instance`, `list_rev`, `row` and `frequency_hz`; for `"kind":"trunk_scan"`
  its `session` (1..4294967295) and `target_id`. Extra fields are ignored, so
  an entry can be sent back as it was read. It never retunes, and it works
  while the scan is paused, after `-Y` stopped, under `-T` and during an I/Q
  replay; Signal search refuses it. The decoder checks the identity against
  the live list: an entry from a replaced list, a restarted decoder or the
  other scanner changes nothing (`status.message` says `Scan list changed;
  nothing put back`), and one already back says `Already put back: ...`.
  The messages name an entry as the list shows it: a `-Y` row by its row and
  frequency (`Put back row 3 (851.012500 MHz, 1 avoided)`), a trunk-scan
  target by its place in the list and its label, or its id when it has none
  (`Put back target #2 County Fire (0 avoided)`).
* **`scan_list_set`**: switches one trunk-scan target list on or off, or with
  `"list":"all"` and `"enabled":1` every list on (see [Scan lists](#scan-lists)).
* **`scan_resume`**: resumes whichever scan is paused, and only that: a `-Y`
  scan on the row it would have stepped to next, a trunk scan on the target it
  left, with fresh timers. A running scan is left as it is (`Not paused: the
  scan is running`), and with nothing paused nothing starts. A resume that
  finds no row to tune, or whose tune is refused, leaves the scan paused and
  says why. A running scan's entry hold is let go as `scanner_toggle` lets it
  go (`Scan continues`).
* **`manual_tune`**: a spectrum tap. It is refused while trunking, a running
  `-Y` scan or a running trunk scan owns the tuner (`status.message` says
  which); a paused scan does not refuse it, and it leaves the scan paused.
  Unlike `rtl_set_freq` it never goes to a scan row: on a row's frequency it
  tunes with the configured settings. A `-Y` resume still waiting on its row's
  tune does not refuse it either: the tap takes the receiver back, the scan
  stays paused (the toast ends `; scan paused`), and the row's tune commits
  nothing when it lands.
* Key words (`key_rc4des_set`, `key_hytera_set`, `key_aes_set`) are 64-bit:
  send them as `"0x..."` strings.

Secret material (keys, tokens, account keys, configs) is never logged or echoed,
and the server erases its copies of request lines and parsed values once a
request is handled.

### Scan avoids

`get` with `"what":"scan_avoids"` pages through the channels the scan avoids
this session: the `-Y` rows (`kind` `lcn`) or the trunk-scan targets
(`trunk_scan`, which wins while `--trunk-scan` is configured); `none` when the
session has neither.

```json
{"cmd":"get","params":{"what":"scan_avoids","offset":0,"limit":64}}
{"id":null,"ok":true,"what":"scan_avoids","data":{"available":true,"kind":"lcn","total":2,"instance":"4","list_rev":"7","revision":"12","offset":0,"limit":64,"entries":[{"kind":"lcn","instance":"4","list_rev":"7","row":2,"frequency_hz":851012500,"name":"Fire Dispatch","label":"Row 3  851.012500 MHz  Fire Dispatch"},{"kind":"lcn","instance":"4","list_rev":"7","row":5,"frequency_hz":0,"name":"","label":"Row 6  frequency unknown"}]}}
```

* `offset` starts at `0` (the default); a page past the end is empty.
  `limit` is `1` to `64` (default `64`). Both are integers, or strings as
  under [Parameter values](#parameter-values); anything else is
  `invalid_params`.
* `data` starts with the same summary as `status.scan_avoids`: `available`,
  `kind`, `total` (the number of avoided entries, `null` while unavailable),
  `instance`, `list_rev` (`lcn`) or `session` (`trunk_scan`), and `revision`.
  `data` is `null` until the decoder has published its options and the
  first update has run.
* Entries come in list order (rows ascending, targets in target-list order).
  Each carries the identity `scan_avoid_remove` takes, `name` (the row's name
  or the target's label column, `""` for none) and `label`, the text every
  DSD-neo frontend lists it by (a trunk-scan label starts with the target's
  position in the list, `#2`). A frequency not yet known is `0`.
* `revision` moves whenever the list could have changed. A client paging
  through a list starts again from `offset` `0` when `revision`, `instance` or
  `kind` changes between pages.
* `available` is `false` while the entries cannot be listed because memory
  for a list could not be allocated: the trunk scan's own published list, or
  the server's copy of either list. The page is then empty, and
  `scan_avoid_clear` still works. A later revision, or the next telemetry
  update, brings the entries back.

The list follows the telemetry updates like every other `get` record (see
[Session commands](#session-commands)), so a page can lag a change briefly, and
`data` is `null` until the first update; `scan_avoid_remove` checks the
identity it is sent against the live list either way.

### Scan lists

A trunk scan can run several target lists at once, each loaded from its own
file (`--trunk-scan`, `--trunk-scan-off`). `status.scan` lists them, and
`scan_list_set` switches one on or off for the rest of the session. A switch is
never written to the list files or the config.

```json
{"id":5,"cmd":"scan_list_set","params":{"list":2,"enabled":0,"session":41}}
{"id":5,"ok":true,"cmd":"scan_list_set","status":"queued","request":17}
{"id":6,"cmd":"get","params":{"what":"scan_list_results","after":0}}
{"id":6,"ok":true,"what":"scan_list_results","data":{"after":0,"limit":64,"results":[{"sequence":3,"request":17,"session":41,"list":2,"enabled":0,"code":"ok","lists_seq":12}]}}
```

* `list` is a list number, `1` to `8` in command-line (or config) order, or
  `"all"` with `"enabled":1` to switch every list on. `enabled` is `0` or `1`.
  `"all"` with `0` is refused (`refused_last`).
  `session` is `status.scan.session` (`1` to `4294967295`); a request naming
  another session, or a list the session does not have, changes nothing.
* The reply comes at once and only says the queue took the request. Its
  `request` is the id the decoder gave it; the outcome arrives later as a
  result with that `request`. The decoder gives every frontend's requests ids
  from the same counter, so a client never mistakes another's result for its
  own. A `request` parameter is refused (`invalid_params`). A full queue
  refuses the request at once with `queue_full`: nothing is pending then.
* `get` with `"what":"scan_list_results"` returns the results after the
  sequence number `after` (default `0`), oldest first, up to `limit` (`1` to
  `64`, default `64`). Results are kept for every frontend's requests, so a
  client picks its own by `request`. The decoder keeps the last 64: a client
  that falls further behind sees a gap in `sequence`, and should then read
  `status.scan` for the lists as they stand. Results of an earlier decoder run
  are not served once the decoder restarts; a request still queued when the
  decoder stopped is answered `dropped` until then.
* Each result has `sequence`, the `request`, `session`, `list` (a number, or
  `"all"`) and `enabled` it asked for, its `code`, and `lists_seq`, the
  session's `status.scan.lists_seq` once the request was handled. `code` is one
  of:

  | Code | Meaning |
  | --- | --- |
  | `ok` | The list is switched as asked. |
  | `unchanged` | It already was (every list, for `"all"`). |
  | `refused_last` | Switching it off would leave nothing to scan. |
  | `busy` | The scan was busy; try again. |
  | `unavailable` | No trunk scan runs, or MBE files play (`-r`). |
  | `paused` | The scan is paused; resume it first. |
  | `stale` | The session is not this scan's, or it has no such list. |
  | `invalid` | The decoder could not take the request. |
  | `search` | Signal search runs; stop it first. |
  | `dropped` | Never applied: the decoder stopped, or the queue overflowed, first. |

  Treat any other code (`unknown` today) as a failure: the list may grow.

* The result decides the outcome of a request; `status.scan` decides what the
  lists are. A result can arrive before the status that shows its switch: for
  `ok` (and `unchanged`), until `status.scan.lists_seq` reaches the result's
  `lists_seq`, show the state the request asked for; once it moves past it, the
  lists have changed again. For a refusal, show `status.scan`: its `lists_seq`
  can be behind another frontend's switch that the result already counts, and
  once it moves past the result's, the refusal no longer describes the lists.
* Switching off a list that holds the target on air leaves that target at
  once, as `scan_avoid` does (a hold carries over), when it was the last list
  switched on that holds it. While another list holding it is still on, the
  target stays on air and `status.scan.list` moves to that list. A switch that
  would leave nothing to scan is refused, and so is any switch while the scan is
  paused. During a DMR repeater call, a switch that does not move the receiver
  waits for the call to end, and its result comes then, with two exceptions:
  while the target on air is waiting to leave (every list holding it is off, or
  it is an avoided target the scan fell back onto), any switch ends the call at
  once, since it lets that target go or keeps it; and switching off the last
  list on that holds the target on air, when it is the last one to scan, is
  refused, yet still interrupts the call for a moment. See
  [Switching lists](trunk-scan.md#switching-lists).

## Examples

### Python

```python
import json, socket

s = socket.create_connection(("127.0.0.1", 9911))
f = s.makefile("rwb", buffering=0)
print(json.loads(f.readline()))            # welcome

def send(obj):
    f.write(json.dumps(obj).encode() + b"\n")

send({"id": 1, "cmd": "subscribe", "topics": ["call", "event", "system"]})
send({"id": 2, "cmd": "manual_tune", "params": {"value": 851375000}})

for line in f:
    msg = json.loads(line)
    if "id" in msg:
        print("response:", msg)            # command responses carry the request id
    elif msg.get("type") == "event":
        row = msg["row"]
        print("event", row["t_name"] or row["target_id"], "src", row["source_id"],
              "sys", row["sysid_string"], "(update)" if msg["update"] else "")
    elif msg.get("type") == "call":
        print("slots", msg["slots"])
```

### Inspecting the command catalog

```bash
printf '{"id":1,"cmd":"list_commands"}\n' | nc 127.0.0.1 9911   # Ctrl-C when done
```

## Build

The API is built by default on desktop (`DSD_ENABLE_API=ON`) and never on
Android. It lives in `src/api/` (the `dsd-neo_api` library) with its public
header `<dsd-neo/api/api.h>`; [docs/code_map.md](code_map.md) describes the
module.

## Security

* The server binds to `127.0.0.1` unless `--api-bind` says otherwise, and refuses
  a non-loopback bind without a token.
* Without a token, any local process -- any local user on a shared machine --
  can connect. Use a token where that matters.
* The token is compared in constant time; one wrong guess closes the connection.
* There is no TLS: off the host, tunnel the port over SSH or use it only on a
  trusted network.
* The API has the authority of the user running DSD-neo: it can apply keys,
  import files, write logs and configs to paths it names, and quit the decoder.
  Treat the port as privileged.
* Text from the air or from CSV imports is JSON-escaped, so a crafted name or
  alias cannot add fields or break the line framing.
