# UDP Retune Control (RTL/RTL-TCP)

DSD-neo includes a small UDP listener that can accept external retune commands when using RTL-based inputs.

This is useful for integrating DSD-neo into setups where another process (or another machine) decides when to retune,
but you still want DSD-neo to own the RTL demod pipeline.

## Enable

Start `dsd-neo` with RTL or RTL-TCP input and add `--rtl-udp-control <port>`:

```bash
dsd-neo -i rtl:0:851.375M:22:-2:24:0:2 --rtl-udp-control 9911 --frontend terminal
```

Notes:

- The listener binds to `127.0.0.1:<port>` by default.
- The option also accepts `--rtl-udp-control=<port>`.
- To expose the unauthenticated listener beyond the local machine, pass an explicit numeric IPv4 bind address, for
  example `--rtl-udp-control 9911 --rtl-udp-control-bind 0.0.0.0`.
- Port `0` disables the listener.
- Under `--trunk-scan` the listener stays closed, with a startup warning: the trunk-scan coordinator owns the tuner
  and refuses manual tuning, and a datagram would retune the receiver under the parked target. Plain `-T` trunking and
  `-Y` scanning still accept UDP retunes.
- A restart of the receiver (a new gain, DSP bandwidth, dongle or `digital_resample`) opens on the frequency the last UDP
  retune put it on, as another channel: a call followed on the one it left ends. Not while a rigctl peer holds the tuning
  (`-U`), while a `-Y` scan runs, which goes back to its row, during a tune of DSD-neo's own, or when an input is chosen,
  and a
  config whose `[input]` opens another input than the running one, or an Airspy's with an `rtl_freq`, opens on its own
  frequency; one that repeats the input as it was opened names no new one. A
  retune made while a config loads, or still in flight when the receiver stops, may be lost: send it again.
- There is no authentication. Do not bind to `0.0.0.0` or a LAN address unless the host firewall and network are
  trusted.

## Message Format

Each UDP datagram is **exactly 5 bytes**:

- Byte 0: command (`0x00` = retune)
- Bytes 1..4: unsigned 32-bit little-endian frequency in **Hz**

Shorter datagrams and datagrams with any other command byte are ignored. Keep senders to exactly 5 bytes; oversized UDP
datagrams may be truncated by the socket layer before DSD-neo sees them.

Example: tune to 851.375 MHz

- Frequency Hz: `851375000`
- Payload bytes: `00 18 2A C4 32` (little-endian `0x32C42A18`)

## Send A Retune Command

Python example (local machine):

```bash
python3 - <<'PY'
import socket, struct
port = 9911
freq_hz = 851_375_000
msg = b"\x00" + struct.pack("<I", freq_hz)
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.sendto(msg, ("127.0.0.1", port))
PY
```

Remote example (send to another host running DSD-neo):

- Start DSD-neo with an explicit non-loopback bind address, for example
  `--rtl-udp-control 9911 --rtl-udp-control-bind 0.0.0.0`.
- Replace `127.0.0.1` with that host's IP address.
- Ensure the UDP port is reachable (firewall/NAT).
