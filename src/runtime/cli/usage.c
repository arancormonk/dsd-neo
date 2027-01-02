// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief CLI usage/help text implementation.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/cli.h>

#include <stdio.h>

static int g_with_systems;

void
dsd_cli_usage_with_systems(void) {
    g_with_systems = 1;
}

/* The options of a program that starts what is saved in the library. */
static void
dsd_cli_usage_section_systems(void) {
    if (!g_with_systems) {
        return;
    }
    printf("Saved Systems:\n");
    printf("      --systems              Choose one of your saved systems to start\n");
    printf("      --system <name>        Start a saved system by its name or id\n");
    printf("      --list-systems         Print them, one a line: kind, id, name\n");
    printf("                             Beside the first two go only -N, --frontend, -o and the API's options\n");
    printf("\n");
}

static void
dsd_cli_usage_section_intro(void) {
    printf("\n");
    printf("Usage: dsd-neo [options]            Decoder/Trunking Mode\n");
    printf("  or:  dsd-neo [options] -r <files> Read/Play saved mbe data from file(s)\n");
    printf("  or:  dsd-neo                      Open the window, where it is installed and can be shown; else\n");
    printf("                                    start in the terminal: first-run questions where they can be asked,\n");
    printf("                                    then decode\n");
    printf("  or:  dsd-neo -h                   Show help\n");
    printf("  Refused: a long option where a value belongs (except as the value of --api-token, --profile and the\n");
    printf("  others that take any text), a word that is no option or value (except -r's files and one .ini), and\n");
    printf("  -r with no file.\n");
    printf("\n");
    printf("Config Options:\n");
    printf("      --config [PATH]        Enable INI config loading (default path if omitted)\n");
    printf("      --profile <name>       Load a named profile section (profile.<name>) of the config that\n");
    printf("                             --config or DSD_NEO_CONFIG loads; refused without one\n");
    printf("      --list-profiles        List available profiles in the config and exit (32 at most, the rest\n");
    printf("                             counted)\n");
    printf("      --interactive-setup    Run interactive bootstrap wizard\n");
    printf("      --print-config         Print the effective config (as INI) and exit, leaving out the secrets\n");
    printf("                             (rdio_api_key, rdio_api_url, the RadioReference app_key)\n");
    printf("      --dump-config-template Print a commented config template and exit\n");
    printf("      --validate-config [PATH] Validate a config file and exit (with --profile, the profile's\n");
    printf("                             config: no PATH, or the config path as written)\n");
    printf("      --strict-config        Treat --validate-config warnings as errors\n");
    printf("\n");
    dsd_cli_usage_section_systems();
    printf("Display Options:\n");
    printf("      --frontend <none|terminal|gui|native>  Select frontend implementation\n");
    printf("                 none decodes without a display; terminal is the full-screen terminal UI\n");
    printf("                 gui opens the desktop window, or says why it cannot, and takes no other options\n");
    printf("                 native is accepted as a headless alias for the retired non-rendering scaffold\n");
    printf("                 dsd-neo --frontend terminal 2> console_log.txt\n");
    printf("  -N            Enable terminal frontend (alias for --frontend terminal)\n");
    printf("  -Z            Log MBE/PDU Payloads to stderr\n");
    printf("                 Terminal frontend suppresses TTY stderr; capture with -Z -N 2> console_log.txt\n");
    printf("      --frame-log <file>    Append one-line timestamped frame trace output\n");
    printf("      --p25-sm-log <file>   Append P25 state-machine decision diagnostics\n");
    printf("  -^            Prefer P25 CC candidates (RFSS/Adjacent/Network) during hunt (\"-^\" in Windows cmd)\n");
    printf("  -j            Force-enable P25 LCW explicit retune (enabled by default)\n");
    printf("      --p25-vc-grace <s>     P25: Seconds (0-10) after VC tune before eligible to return to CC\n");
    printf("      --p25-min-follow-dwell <s>  P25: Deprecated, no effect (0-120; will be removed)\n");
    printf("      --p25-grant-voice-timeout <s>  P25: Max seconds (0-120; 0 = default 3) from grant to voice\n");
    printf("      --p25-mac-hold <s>     P25: Seconds (0-10) to keep MAC activity eligible for audio after last MAC\n");
    printf("      --p25-cc-grace <s>     P25: CC hunt grace window (0-30 s) before treating CC as lost\n");
    printf("      --p25-force-release-extra <s>  P25: Deprecated, no effect (0-120; will be removed)\n");
    printf("      --p25-force-release-margin <s> P25: Deprecated, no effect (0-120; will be removed)\n");
    printf("      --p25-p1-err-hold-pct <pct>   P25p1: IMBE error %% threshold (0-100) to extend hang\n");
    printf("      --p25-p1-err-hold-sec <s>     P25p1: Additional seconds (0-120) to hold past the threshold\n");
    printf("\n");
}

/* The rdio-scanner export options, part of the per-call recording group. */
static void
dsd_cli_usage_rdio_options(void) {
    printf("      --rdio-mode <off|dirwatch|api|both>  Export per-call WAV metadata for rdio-scanner\n");
    printf("      --rdio-system-id <N>  rdio-scanner numeric system ID, 0 to 2147483647\n");
    printf("                 (API uploads need it for calls no other rdio system option numbers)\n");
    printf("      --rdio-analog-system-id <N>  rdio-scanner system ID for analog calls\n");
    printf("                 (0 to 2147483647; 0 = use --rdio-system-id, the default)\n");
    printf("      --rdio-system-by-frequency  Export each call with a known frequency to the rdio-scanner system\n");
    printf(
        "                 numbered by that frequency in kHz (an analog call with --rdio-analog-system-id keeps it)\n");
    printf("      --no-rdio-system-by-frequency  Turn --rdio-system-by-frequency off (the default)\n");
    printf("      --rdio-analog-talkgroup <N>  rdio-scanner talkgroup for analog calls with no known frequency\n");
    printf("                 (audio input with no -Y or --trunk-scan landing; 0 to 2147483647, 0 = not exported,\n");
    printf("                 the default. A call with a frequency is exported under it in kHz.)\n");
    printf(
        "      --rdio-unknown-talkgroup <N>  rdio-scanner talkgroup for digital calls with no talkgroup and no known "
        "frequency\n");
    printf("                 (audio input, or an SDRTrunk .mbe call played with -r; 0 to 2147483647, 0 = not\n");
    printf("                 exported, the default. A call with a frequency is exported under it in kHz.)\n");
    printf("      --rdio-api-url <url>  rdio-scanner API base URL; the option needs the URL after it. A URL\n");
    printf("                 without a scheme is http, but one whose host starts with ftp., imap. and the like, or\n");
    printf("                 one with user:password@, needs http:// or https:// in front; a scheme must be http://\n");
    printf("                 or https://. Leave the option out to keep the config's rdio_api_url or the default,\n");
    printf("                 http://127.0.0.1:3000\n");
    printf("      --rdio-api-key <key>  rdio-scanner API key for trunk-recorder-call-upload\n");
    printf("      --rdio-upload-timeout-ms <ms>  API upload timeout per call (default 5000)\n");
    printf("      --rdio-upload-retries <n>  API upload retry attempts per call (default 1)\n");
    printf("      --rdio-api-delete-after-upload  Delete per-call WAV after successful API-only upload\n");
}

static void
dsd_cli_usage_section_io(void) {
    printf("Device Options:\n");
    printf("  -O            List All Pulse Audio Input Sources and Output Sinks (devices).\n");
    printf("\n");
    printf("Input/Output options:\n");
    printf("  -i <device>   Audio input device (default is pulse)\n");
    printf("                pulse for pulse audio signal input\n");
    printf("                pulse:6 or pulse:virtual_sink2.monitor for pulse audio signal input on virtual_sink2 (see "
           "-O)\n");
    printf("                rtl for rtl dongle (Default Values -- see below)\n");
    printf("                rtl:dev:freq:gain:ppm:bw:sql:vol for rtl dongle (see below)\n");
    printf("                rtltcp for rtl_tcp (default 127.0.0.1:1234)\n");
    printf("                rtltcp:host:port for rtl_tcp server address\n");
    printf("                soapy for SoapySDR input (default device args)\n");
    printf("                soapy:driver=airspy[,serial=...] for SoapySDR input selection args\n");
    printf("                soapy[:args]:freq[:gain[:ppm[:bw[:sql[:vol]]]]] for Soapy args + RTL-style tuning\n");
    printf("                tcp for TCP raw PCM16LE mono audio input (connects to localhost:7355)\n");
    printf("                tcp:192.168.1.50:7355 for a TCP producer listening on another host\n");
    printf("                When -U is used with tcp:host:port, rigctl connects to the same host.\n");
    printf("                udp for UDP direct audio input (default host 127.0.0.1; default port 7355)\n");
    printf("                udp:0.0.0.0:7355 to bind all interfaces for UDP input\n");
    printf("                m17udp for M17 UDP/IP frame input (default 127.0.0.1:17000)\n");
    printf("                m17udp:0.0.0.0:17001 for M17 UDP/IP frame input on all interfaces\n");
    printf("                - for stdin raw PCM16LE mono input (set sample rate with -s)\n");
    printf("                filename.bin for OP25-compatible capture bin files\n");
    printf("                filename.wav for 48K/1 wav files (SDR++, GQRX)\n");
    printf("                filename.wav -s 96000 for 96K/1 wav files (DSDPlus)\n");
    printf("                (Put a path that holds spaces in double quotes: \"/directory/audio file.wav\")\n");
    printf("  -s <rate>     Sample rate (8000-192000 Hz) for WAV/TCP/UDP inputs (e.g., 48000, 96000)\n");
    printf("      --input-volume <N>  Scale non-RTL input samples by N (integer 1..16).\n");
    printf("      --input-level-warn-db <dB>  Low input-level advisory threshold, -200 to 0 dBFS (default -40).\n");
    printf("  -o <device>   Audio output device (default is pulse)\n");
    printf("                pulse for pulse audio decoded voice or analog output\n");
    printf("                pulse:1 or pulse:alsa_output.pci-0000_0d_00.3.analog-stereo for pulse audio decoded voice "
           "or analog output on device (see -O)\n");
    printf("                null for no audio output\n");
    printf("                udp for UDP socket blaster output (default host 127.0.0.1; default port 23456)\n");
    printf("                udp:192.168.7.8:23470 for UDP socket blaster output (target address and port)\n");
    printf("                m17udp for M17 UDP/IP frame output (default host 127.0.0.1; default port 17000)\n");
    printf("                m17udp:192.168.7.8:17001 for M17 UDP/IP frame output (target address and port)\n");
    printf("                - for stdout raw decoded audio output\n");
    printf("  -d <dir>      Create mbe data files, use this directory (TDMA version is experimental)\n");
    printf("  -r <files>    Read/Play saved mbe data from file(s)\n");
    printf("  -g <float>    Audio Digital Output Gain  (Default: 0 = Auto;        )\n");
    printf("                                           (Manual:  0.001-50; 1 = reference level)\n");
    printf("  -n <float>    Audio Analog  Output Gain  (Default: 0 = Auto;        )\n");
    printf("                                           (Manual:  1-100; 50 = reference level)\n");
    printf("  -nm           Enable the DMR single-slot mono decoder\n");
    printf("  -6 <file>     Output raw audio .wav file (48K/1). (WARNING! Large File Sizes 1 Hour ~= 360 MB)\n");
    printf("  -7 <dir>      Create/Use Custom directory for Per Call decoded .wav file saving.\n");
    printf("                 (Use ./folder for Nested Directory!)\n");
    printf("                 (Use /path/to/folder for hard coded directory!)\n");
    printf("                 (Works before or after -P.)\n");
    printf("  -8            Enable Source Audio Monitor\n");
    printf("                 (Set Squelch in RTL, SDR++ or GQRX, etc, if monitoring mixed analog/digital)\n");
    printf("  -w <file>     Output synthesized speech to a single static .wav file. (Do not use with -P Per Call "
           "Switch)\n");
    printf(
        "  -P            Enable Per Call WAV file saving. (Do not use with -w filename.wav single wav file switch)\n");
    printf("                 (Per Call works with everything now and doesn't require terminal frontend!)\n");
    printf("                 (Also records conventional analog transmissions, named by their service.)\n");
    printf("      --wav-journal <file>  Append a JSON line for each per-call WAV published, discarded or failed\n");
    printf("      --record-unknown-only  Record only calls whose talkgroup has no row in the group list (-G)\n");
    printf("      --analog-record-max-gap-ms <ms>  Keep an analog call in one recording through pauses up to <ms>\n");
    printf("                 (0 to 10000; the pause is saved as silence; 200 or less is off, the default)\n");
    printf("                 (Works only while -P per-call recording is on)\n");
    printf(
        "      --analog-record-preroll-ms <ms>  Start each NFM recording with the audio heard just before the call\n");
    printf("                 (0 to 1000; 200 is the default, 0 is off; only audio the tone filter allows is kept)\n");
    printf("                 (Works only while -P per-call recording is on)\n");
    dsd_cli_usage_rdio_options();
    printf("  -a            Enable Call Alert Beep for start, end, and data events\n");
    printf("                 (Warning! Might be annoying.)\n");
    printf("  -J <file>     Specify Filename for Event Log Output.\n");
    printf("  -L <file>     Specify Filename for LRRP Data Output.\n");
    printf("      --lrrp-extra-port <n>  Also decode UDP port <n> as LRRP (repeatable, max %d).\n",
           DSD_LRRP_EXTRA_PORT_MAX);
    printf("      --dmr-udp-comp-port <idx>=<port>  Decode DMR compressed-UDP port index <idx> (95-127)\n");
    printf("                 as UDP port <port> (repeatable, e.g. 97=4005).\n");
    printf("  -Q <file>     Specify Filename for OK-DMRlib Structured File Output. (placed in DSP folder)\n");
    printf("  -Q <file>     Specify Filename for M17 Float Stream Output. (placed in DSP folder)\n");
    printf("  -c <file>     Output symbol capture to .bin file\n");
    printf("      --symbol-capture-format <soft|legacy>  Select soft/v2 output (legacy is an alias)\n");
    printf("  -q            Reverse Mute - Mute Unencrypted Voice and Unmute Encrypted Voice\n");
    printf("  -V <num>      TDMA Voice Synthesis: 0=Off, 1=Slot1, 2=Slot2, 3=Both; Default is 3\n");
    printf("  -z <num>      TDMA slot preference: 0=Slot1, 1=Slot2, 2=Auto; default is 2\n");
    printf("  -y            Write decoded digital voice to stdout (-o -) and UDP as 32-bit float\n");
    printf("  -v <hex>      Set Filtering Bitmap Options (Advanced Option; Default: 0x1)\n");
    printf("                0x1 analog voice band-pass, 0x2 analog low-pass (960 Hz),\n");
    printf("                0x4 analog high-pass (960 Hz), 0x8 digital high-pass\n");
    printf("\n");
}

static void
dsd_cli_usage_section_radio(void) {
    char bw_list[64];
    (void)dsd_analog_rtl_dsp_bw_list(DSD_ANALOG_RTL_DSP_BW_MAX_KHZ, bw_list, sizeof bw_list);
    printf("RTL-SDR options:\n");
    printf(" Usage: rtl:dev:freq:gain:ppm:bw:sql:vol[:bias[=on|off]]\n");
    printf("  NOTE: all arguments after rtl are optional now for trunking, but user configuration is recommended\n");
    printf(
        "  dev  <num|serial>  RTL-SDR device: index (0, 1, ...) or USB serial; serial=<sn> for a serial that is a\n");
    printf("                     plain number (default 0; dsd-neo --rtl-list shows them)\n");
    printf("  freq <num>    RTL-SDR Frequency (851800000 or 851.8M)\n");
    printf("  gain <num>    RTL-SDR Device Gain (0-49)(default = 0; Hardware AGC recommended)\n");
    printf("  ppm  <num>    RTL-SDR PPM Error (default = 0)\n");
    printf("  bw   <num>    RTL-SDR DSP Bandwidth (kHz) (default %d): %s.\n", DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ,
           bw_list);
    printf("                   72 gives TETRA (-fT) a whole 4 samples per symbol.\n");
    printf("                   Note: This is the DSP baseband used to derive capture rate;\n");
    printf("                         it is NOT the tuner IF filter.\n");
    printf("  sq   <val>    RTL-SDR Squelch Threshold (Optional)\n");
    printf("                 (Negative = dB; 0 or off = off; Positive = linear mean power;\n");
    printf("                  auto[+N] = N dB over the learned noise floor; noise[+N] = N dB of FM\n");
    printf("                  quieting; see --squelch)\n");
    printf("  vol  <num>    RTL-SDR Sample 'Volume' Multiplier (default = 2)(1,2,3)\n");
    printf("  bias[=on|off] Enable 5V bias tee on compatible dongles (default off)\n");
    printf(" Example: dsd-neo -fs -i rtl -C cap_plus_channel.csv -T\n");
    printf(" Example: dsd-neo -fp -i rtl:0:851.375M:22:-2:24:0:2\n");
    printf(" Example: dsd-neo -fp -i rtl:00000001:851.375M:22:-2:24:0:2\n");
    printf("  --rtl-list                           List RTL-SDR devices (index, serial)\n");
    printf("\n");
    printf("RTL-TCP options:\n");
    printf(" Usage: rtltcp[:host:port[:freq:gain:ppm:bw:sql:vol[:bias[=on|off]]]]\n");
    printf("  host: default 127.0.0.1; port: default 1234\n");
    printf("  Remaining fields mirror rtl: string semantics.\n");
    printf(" Example: dsd-neo -i rtltcp:192.168.1.10:1234:851.375M:22:-2:24:0:2 --frontend terminal\n");
    printf("\n");
    printf("SoapySDR options:\n");
    printf(" Usage: soapy[:args[:freq[:gain[:ppm[:bw[:sql[:vol]]]]]]]\n");
    printf("  args: opaque SoapySDR device selection string (same form used by SoapySDRUtil --find/--probe).\n");
    printf("  Optional trailing tuning fields mirror rtl:/rtltcp: order and map to shared rtl_* controls.\n");
    printf("  If omitted, Soapy uses existing/default rtl_* tuning values from config/CLI.\n");
    printf("\n");
    printf("UDP examples:\n");
    printf(" Example: dsd-neo -i udp -o pulse --frontend terminal\n");
    printf("   Listen for UDP audio on 127.0.0.1:7355 and play to PulseAudio.\n");
    printf(" Example: dsd-neo -i udp:0.0.0.0:7355 -o pulse --frontend terminal\n");
    printf("   Bind all interfaces; point GQRX/SDR++ UDP audio to this host:port.\n");
    printf("\n");
    printf("Receiver IF audio (a receiver's IF output on a sound card input):\n");
    printf("  -i ifaudio[:FREQ[:DEVICE]]\n");
    printf("  FREQ: the frequency the receiver is tuned to (Hz, or with k, M or G; empty or 0 = unknown)\n");
    printf("  DEVICE: the input device by its whole name, colons included (default: the system default input)\n");
    printf("  --if-hz, --if-spectrum and --if-channel describe its IF, as for an IF recording\n");
    printf(" Example: dsd-neo -fs -i ifaudio:851.375M --if-hz 12000 --frontend terminal\n");
    printf("\n");
    printf("Native Airspy R2 / Mini:\n");
    printf("  -i airspy[:serial=<16 hex digits>][:frequency[:bw[:sql[:vol]]]]\n");
    printf("  --airspy-list                        List native devices\n");
    printf("  --airspy-serial <hex>                 Select an exact device serial\n");
    printf("  --airspy-sample-rate <Hz|auto>        Reported rate, up to 10000000 samples/s\n");
    printf("  --airspy-gain-mode <mode>            sensitivity, linearity, manual\n");
    printf("  --airspy-sensitivity-gain <0..21>     Sensitivity index (default 10)\n");
    printf("  --airspy-linearity-gain <0..21>       Linearity index (default 10)\n");
    printf("  --airspy-lna-gain <0..15>             Manual LNA index (default 1)\n");
    printf("  --airspy-mixer-gain <0..15>           Manual mixer index (default 5)\n");
    printf("  --airspy-vga-gain <0..15>             Manual VGA index (default 5)\n");
    printf("  --airspy-lna-agc <0|1>               Manual-mode LNA AGC\n");
    printf("  --airspy-mixer-agc <0|1>             Manual-mode mixer AGC\n");
    printf("  --airspy-bias-tee <0|1>              Antenna bias power (default off)\n");
    printf("  Example: dsd-neo -i airspy:851.375M -ft --frontend terminal\n\n");
}

static void
dsd_cli_usage_section_radio_and_encoder(void) {
    dsd_cli_usage_section_radio();
    printf("Encoder options:\n");
    printf("  -fZ           M17 Stream Voice Encoder\n");
    printf("\n");
    printf("Other options:\n");
    printf("      --auto-ppm             Enable carrier-assisted RTL auto PPM correction\n");
    printf("      --auto-ppm-snr <dB>    Set SNR gate for auto PPM, 0-60 dB (default 6)\n");
    printf("      --rtltcp-autotune      Enable RTL-TCP adaptive networking (buffer/recv tuning)\n");
    printf("      --rtl-udp-control <port>  Enable external RTL retune control on 127.0.0.1:<port>\n");
    printf("      --rtl-udp-control-bind <ipv4>  Bind RTL retune control to this numeric IPv4 address\n");
    printf("      --api <port>           Serve the control/telemetry API on 127.0.0.1:<port> (0 = off; docs/api.md)\n");
    printf("      --api-bind <ipv4>      Bind the API to this numeric IPv4 address (token required off loopback)\n");
    printf("      --api-token <secret>   Require this token on API connections (visible in the process list)\n");
    printf("      --api-token-file <p>   Read the API token from this file (one line of 1..255 bytes)\n");
    printf("      --iq-capture <path>    Write I/Q capture data + metadata sidecar\n");
    printf("                             (.iq is added when <path> has no extension)\n");
    printf("      --iq-capture-format <fmt>  Capture format (cu8|cf32|auto; auto: cu8 on RTL-SDR USB and rtl_tcp,\n");
    printf("                             cf32 on Airspy and SoapySDR)\n");
    printf("      --iq-capture-max-mb <n>  Capture size limit in MiB (0 = unlimited)\n");
    printf("      --iq-replay <capture.json|data|file.wav>\n");
    printf("                             Replay an I/Q capture (sidecar, its data file, or a 2-channel WAV I/Q\n");
    printf("                             recording) through the RTL path (requires radio)\n");
    printf("      --iq-replay-if         The WAV is a receiver's real IF output (1 or 2 channels), not I/Q\n");
    printf("      --iq-replay-freq <f>   The WAV's centre (an IF recording: the receiver's frequency); 0 = unknown\n");
    printf("      --if-hz <Hz>           IF centre of an IF recording or -i ifaudio (default 12000, the Icom 12 kHz\n");
    printf("                             IF)\n");
    printf("      --if-spectrum <s>      IF orientation against RF (upright|inverted, default upright); both inputs\n");
    printf("      --if-channel <c>       Channel carrying the IF (mix|left|right, default mix); both inputs\n");
    printf("      --iq-replay-rate <mode>  Replay pacing mode (fast|realtime)\n");
    printf("      --iq-loop              Loop I/Q replay at EOF\n");
    printf("      --iq-info <path>       Print metadata/alignment summary and exit\n");
    printf(" Example: dsd-neo -fZ -M M17:9:DSD-NEO:ARANCORMO -i pulse -6 m17signal.wav -8 --frontend terminal 2> "
           "m17encoderlog.txt\n");
    printf("   Run M17 Encoding, listening to pulse audio server, with internal decode/playback and output to 48k/1 "
           "wav file\n");
    printf("\n");
    printf(" Example: dsd-neo -fZ -M M17:9:DSD-NEO:ARANCORMO -i tcp -o pulse -8 --frontend terminal 2> "
           "m17encoderlog.txt\n");
    printf("   Run M17 Encoding, listening to default tcp input, without internal decode/playback and output to 48k/1 "
           "analog output device\n");
    printf("\n");
    printf("  -fP           M17 Packet Encoder\n");
    printf(" Example: dsd-neo -fP -M M17:9:DSD-NEO:ARANCORMO -6 m17pkt.wav -8\n");
    printf("\n");
    printf("  -fB           M17 BERT Encoder\n");
    printf(" Example: dsd-neo -fB -M M17:9:DSD-NEO:ARANCORMO -6 m17bert.wav -8\n");
    printf("\n");
    printf("  -M            M17 Encoding User Configuration String: M17:CAN:SRC:DST:INPUT_RATE:VOX (see examples "
           "above).\n");
    printf("                  CAN 0-15 (default 7); SRC and DST have to be no more than 9 UPPER base40 characters.\n");
    printf("                  BASE40: '  ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.'\n");
    printf("                  Input Rate Default is 48000; Use Multiples of 8000 up to 48000.\n");
    printf("                  VOX Enabled on 1; (Default = 0)\n");
    printf("                  Values not entered into the M17: string are set to default values.\n");
}

static void
dsd_cli_usage_section_decode(void) {
    printf("Decoder options:\n");
    printf("  -fa           Auto Detection (the default): every digital mode except TETRA (NXDN included)\n");
    printf("  -fA           Passive Analog Audio Monitor (NFM on a radio input)\n");
    printf("      --nfm-bandwidth-hz <Hz>  NFM channel-filter width, the full RF passband in whole Hz (8000..25000;\n");
    printf("                               default 16000). Not the tuner or audio bandwidth; it must fit the DSP\n");
    printf("                               rate (e.g. 25000 needs a 48 kHz DSP bandwidth). On PCM input it filters\n");
    printf("                               nothing; with rigctl (-U) it is the FM passband the peer is asked for,\n");
    printf("                               in place of -B, while the FM monitor runs.\n");
    printf(
        "      --tone-allow <list>      Hear only analog FM traffic carrying a listed CTCSS tone or DCS code; mute\n");
    printf("                               the rest, and traffic with none after the tone check (800 ms, to 1.6 s\n");
    printf("                               for a DCS code). <list> is '/'-separated supported tones (150.0 too) and\n");
    printf(
        "                               codes, e.g. 67.0/100.0/D023N (a bare D023 is D023N). The received tone is\n");
    printf("                               shown apart; a scanner moves on from rejected traffic.\n");
    printf("      --tone-block <list>      Mute analog FM traffic carrying a listed tone or code; hear the rest.\n");
    printf("      --no-tone-filter         No tone filter (the default): ordinary carrier squelch.\n");
    printf("      --slot-allow <1/2>       Allow listed TDMA slots; --slot-block blocks listed slots. No effect on\n");
    printf("                               FDMA.\n");
    printf("      --dcc-allow <0..15>      DMR color codes; --dcc-block blocks listed codes.\n");
    printf("      --ran-allow <0..63>      NXDN RANs; --ran-block blocks listed RANs.\n");
    printf("      --nac-allow <001..FFE>   P25 NACs in hex (optional 0x); --nac-block blocks listed NACs.\n");
    printf("                               Use / between values. Allow and block can coexist; block wins.\n");
    printf("                               Unknown access codes stay Checking and muted until validated.\n");
    printf("      --no-slot-filter         Disable that filter; likewise --no-dcc-filter, --no-ran-filter and\n");
    printf("                               --no-nac-filter.\n");
    printf("      --dcc-name <code=name>   Service label, e.g. --dcc-name \"7=Hospital\". Up to 32 names; also\n");
    printf("                               --slot-name, --ran-name, --nac-name, --tone-name \"141.3=Traveler\".\n");
    printf("                               Access/tone names precede slot names, then the channel label. Names do\n");
    printf("                               not filter.\n");
    printf("      --no-service-names       Clear inherited service names.\n");
    printf("      --squelch <setting>      Squelch: off, a level in dB (-60), auto[+N] or noise[+N] (N 3..30,\n");
    printf("                               default 10). auto opens N dB above the noise floor each analog channel\n");
    printf("                               learns; noise opens an FM channel when its discriminator noise above\n");
    printf("                               voice quiets by N dB, as a radio's squelch does (auto on AM and on 8 or\n");
    printf("                               10 kHz FM). Both are the same whatever the dongle, gain or antenna. Wins\n");
    printf("                               over the input spec's sql field; works with --iq-replay. Off on digital\n");
    printf("                               channels. On audio input (PCM) noise learns the noise above voice from\n");
    printf("                               the input and gates the FM monitor; auto needs a radio input.\n");
    printf("      --squelch-analog-default <setting>  auto[+N] or noise[+N] on a radio input's analog\n");
    printf("                               channels (-fA/-fM, analog scan rows without their own) until a squelch\n");
    printf("                               is set (--squelch, a spec sql other than 0, rtl_sql, a live edit). Not\n");
    printf("                               on digital, audio input, EDACS or the M17 encoder; noise is auto on AM.\n");
    printf("                               Leave it out for no default (off is refused).\n");
    printf("  -fM           Native AM receiver (I/Q inputs: RTL-SDR, rtl_tcp, SoapySDR, Airspy, --iq-replay)\n");
    printf("      --am-bandwidth-hz <Hz>   AM channel-filter width, the full RF passband in whole Hz (5000..20000;\n");
    printf("                               default 6000). Not the tuner or audio bandwidth; it must fit the DSP\n");
    printf("                               rate (e.g. 20000 needs a 24 or 48 kHz DSP bandwidth). On PCM input it\n");
    printf("                               filters nothing; with rigctl (-U) it is the AM passband the peer is\n");
    printf("                               asked for.\n");
    printf("  -ft           Decode only DMR, P25 Phase 1 and P25 Phase 2; add -T to follow a trunked system\n");
    printf("  -fs           DMR TDMA BS and MS Simplex\n");
    printf("  -fr           DMR TDMA BS and MS Simplex using the single-slot mono decoder\n");
    printf("  -f1           Decode only P25 Phase 1\n");
    printf("  -f2           Decode only P25 Phase 2 (6000 sps) **\n");
    printf("  -fd           Decode only DSTAR\n");
    printf("  -fx           Decode only X2-TDMA\n");
    printf("  -fy           Decode only YSF\n");
    printf("  -fz           Decode only M17\n");
    printf("  -fU           Decode only M17 UDP/IP Frame***\n");
    printf(
        "      --m17-signature-public-key <hex>  M17 secp256r1 public key X||Y for signed voice-stream verification\n");
    printf("  -fi           Decode only NXDN48 (6.25 kHz) / IDAS\n");
    printf("  -fn           Decode only NXDN96 (12.5 kHz)\n");
    printf("  -fp           Decode only ProVoice\n");
    printf("  -fh           Decode only EDACS Standard/ProVoice\n");
    printf("  -fH           Decode only EDACS Standard/ProVoice with ESK 0xA0\n");
    printf("  -fh344        Decode only EDACS Standard/ProVoice and set AFS to 344 or similar custom 11-bit scheme\n");
    printf("  -fH434        Decode only EDACS Standard/ProVoice and set AFS to custom 11-bit scheme with ESK 0xA0\n");
    printf("  -fe           Decode only EDACS EA/ProVoice\n");
    printf("  -fE           Decode only EDACS EA/ProVoice with ESK 0xA0\n");
    printf("  -fm           Decode only dPMR\n");
    printf("  -fT           Decode only TETRA (pi/4-DQPSK at 18 ksym/s) at a 72 kHz DSP bandwidth: needs an I/Q\n");
    printf("                radio input whose DSP rate is a multiple of 18 kHz, or a symbol capture\n");
    printf("      --tetra-uplink        TETRA: decode a trunked mode uplink carrier (the radios' side) instead of a\n");
    printf("                            downlink; it carries no network identity, so give it with --tetra-net\n");
    printf("      --tetra-net <mcc,mnc,colour>  TETRA network identity to descramble with until a BSCH names one\n");
    printf("                            (an uplink never does); MCC 0-1023, MNC 0-16383, colour code 0-63\n");
    printf("      --tetra-key <mcc,mnc,hex[,teaN]>  TETRA air interface cipher key (SCK or CCK, 20 hex digits) of\n");
    printf("                            one network, optionally naming its algorithm (tea1, tea2 or tea3; without\n");
    printf("                            one, TEA1 to TEA3 are tried); air-encrypted trunked signalling and speech\n");
    printf("                            decrypt with it\n");
    printf("      --tetra-key <mcc,mnc,hex,la=N,cc=N,carrier=N>  TEA1 reduced key (8 hex digits) of one channel:\n");
    printf("                            its location area, colour code and carrier number\n");
    printf("  -l            Disable DMR, dPMR, NXDN, M17 input filtering\n");
    printf("  -xx           Expect non-inverted X2-TDMA signal\n");
    printf("  -xr           Expect inverted DMR signal\n");
    printf("  -xd           Expect inverted ICOM dPMR signal\n");
    printf("  -xz           Force inverted M17 signal (polarity is auto-detected by default)\n");
    printf("\n");
    printf("  ** Phase 2 Single Frequency may require user to manually set WACN/SYSID/CC parameters if MAC_SIGNAL not "
           "present.\n");
    printf("  *** configure M17 UDP/IP frame input with -i m17udp[:0.0.0.0:17000] and -fU\n");
    printf("\n");
    printf(
        "  NOTE: With no -f (or -fa) every frame type except TETRA is auto-detected using multi-rate SPS hunting.\n");
    printf("        M17 polarity is auto-detected from preamble; use -xz only to force inverted.\n");
    printf("\n");
}

static void
dsd_cli_usage_section_advanced_decoder_options(void) {
    printf("Advanced Decoder options:\n");
    printf("  -X <hex>      Manually Set P2 Parameters (WACN, SYSID, CC/NAC)\n");
    printf("                 (-X BEE00ABC123)\n");
    printf("  -D <dec>      DMR Tier III location area (DMRLA) bits, 0-10: the top n Site ID bits\n");
    printf("                 are the area, shown as Site area.site (both counted from 1)\n");
    printf("                 (Default and 0: no split, the whole Site ID is shown)\n");
    printf("                 Ignored on Motorola Capacity Max, which shows numbers as sent\n");
    printf("\n");
    printf("  -ma           Auto-select modulation optimizations\n");
    printf("  -mc           Only C4FM optimizations (locks demod; no auto override)\n");
    printf("  -mg           Only GFSK optimizations (locks demod; no auto override)\n");
    printf("  -mq           Only QPSK optimizations (locks demod; no auto override)\n");
    printf("  -m2           P25p2 6000 sps QPSK (locks demod)\n");
    printf("  -m3           C4FM demod with P25p2 sync, 10 samples per symbol at 48 kHz (locks demod)\n");
    printf("  -m4           P25p2 6000 sps timing with all optimizations (no lock)\n");
    printf("  -F            Relax P25 Phase 1 Data Header/Block CRC Pass/Fail\n");
    printf("  -F            Relax P25 Phase 2 MAC_SIGNAL CRC Checksum Pass/Fail\n");
    printf("                 Use this feature to allow MAC_SIGNAL even if CRC errors.\n");
    printf("  -F            Relax DMR RAS/CRC CSBK/DATA Pass/Fail\n");
    printf("                 Enabling on some systems could lead to bad channel assignments/site data decoding if bad "
           "or marginal signal\n");
    printf("  -F            Relax M17 LSF/PKT CRC Error Checking\n");
    printf("\n");
    printf("      --show-keys  Reveal radio keys and keystream material in CLI/status output for this run.\n");
    printf("                   Default output remains redacted. API keys and the rdio API URL are never shown.\n");
    printf("\n");
    printf("      --dmr-debug-burst     Dump each synced DMR burst payload to stderr as hex\n");
    printf("                            ('Debug Demod +Sync' lines; RC bursts dump all 12 bytes incl. sync).\n");
    printf("      --dmr-debug-unsynced  While hunting for sync with DMR enabled, dump raw demod output\n");
    printf("                            to stderr in 36-byte chunks ('Debug Demod -Sync' lines).\n");
    printf("\n");
}

static void
dsd_cli_usage_section_advanced_key_options(void) {
    printf("  --no-force-key Disable privacy/scrambler forcing and DMR algorithm fallback.\n");
    printf("  --strict-crc   Disable -F CRC relaxation.\n");
    printf("  -b <dec>      Manually Enter Basic Privacy Key (Decimal Value of Key Number)\n");
    printf("\n");
    printf("  -H <hex>      Manually Enter Hytera 10/32/64 Char Basic Privacy Hex Key (see example below)\n");
    printf("                 Spaces are optional; put a key that holds spaces in double quotes.\n");
    printf("                 -H 0B57935150\n");
    printf("                 -H \"736B9A9C5645288B 243AD5CB8701EF8A\"\n");
    printf("                 -H \"20029736A5D91042 C923EB0697484433 005EFC58A1905195 E28E9C7836AA2DB8\"\n");
    printf("\n");
    printf("  -H <hex>      Manually Enter AES-128 or AES-256 Hex Key (see example below)\n");
    printf("                 Spaces are optional; put a key that holds spaces in double quotes.\n");
    printf("                 -H \"736B9A9C5645288B 243AD5CB8701EF8A\"\n");
    printf("                 -H 20029736A5D91042C923EB0697484433005EFC58A1905195E28E9C7836AA2DB8\n");
    printf("                 -H \"20029736A5D91042 C923EB0697484433 005EFC58A1905195 E28E9C7836AA2DB8\"\n");
    printf("\n");
    printf("  -R <dec>      Manually Enter dPMR or NXDN EHR Scrambler Key Value (Decimal Value)\n");
    printf("\n");
    printf("  -_ <dec>      Manually Set NXDN PN95 Dibit Scrambler Seed (1-511)\n");
    printf("\n");
    printf("  -1 <hex>      Manually Enter RC4 or DES Key Value (DMR, P25, NXDN) (Hex Value)\n");
    printf("\n");
    printf("  -2 <hex>      Manually Enter and Enforce TYT 16-bit BP Key Value (DMR) (Hex Value, 0 to FFFF)\n");
    printf("\n");
    printf("  -! <hex>      Manually Enter and Enforce TYT Advanced Privacy (PC4) 128 or 256 bit AP Hex Key "
           "(see examples below)\n");
    printf("                 Spaces are optional; put a key that holds spaces in double quotes.\n");
    printf("                 -! \"736B9A9C5645288B 243AD5CB8701EF8A\"\n");
    printf("                 -! \"1111111111111111 1111111111111111 1111111111111111 1111111111111111\"\n");
    printf("\n");
    printf("  -@ <hex>      Manually Enter and Enforce Retevis Advanced Privacy (RC2) 128 or 256 bit AP Hex Key "
           "(see examples below)\n");
    printf("                 Spaces are optional; put a key that holds spaces in double quotes.\n");
    printf("                 -@ \"736B9A9C5645288B 243AD5CB8701EF8A\"\n");
    printf("                 -@ \"1122334455667788 99AABBCCDDEEFF11 1122334455667788 99AABBCCDDEEFF11\"\n");
    printf("\n");
    printf(
        "  -5 <hex>      Manually Enter and Enforce TYT Enhanced Privacy (EP) Key: 32 hex digits of input material\n");
    printf("                 (spaces and 0x allowed); put it in double quotes when it holds spaces.\n");
    printf("                 -5 \"736B9A9C5645288B 243AD5CB8701EF8A\"\n");
    printf("\n");
    printf("      --dmr-baofeng-pc5 <hex>  Force Baofeng AP (PC5) key (32 or 64 hex chars).\n");
    printf("      --dmr-csi-ee72 <hex>     Force Connect Systems EE72 key (18 hex chars).\n");
    printf("      --dmr-hytera-ota-key <hex>  Hytera OTA Encrypt key (32 hex chars) for encrypted DMR signalling:\n");
    printf("                               decrypts voice LC headers and terminators; never printed.\n");
    printf("      --dmr-vertex-ks-csv <file>  Vertex ALG 0x07 key->keystream map CSV (key_hex, "
           "bits:hex[:offset[:step]]).\n");
    printf("      --dmr-tg-key-csv <file>  DMR talkgroup->key ID map CSV (tg_dec, keyid_hex); a mapped talkgroup\n");
    printf("                               selects that key ID from -K/-k instead of the signaled one.\n");
    printf("\n");
    printf("  -9 <dec>      Manually Enter and Enforce Kenwood 15-bit Scrambler Key Value (DMR) (Dec Value, 0 to "
           "32767)\n");
    printf("\n");
    printf("  -A <hex>      Manually Enter and Enforce Anytone 16-bit BP Key Value (DMR) (Hex Value, 0 to FFFF)\n");
    printf("\n");
    printf("  -S <str>      Manually Enter and Enforce Generic Static Keystream -> bits:hex[:offset[:step]] "
           "(up to 882 bits)\n");
    printf("                  For Example, enter 16-bit Keystream 0909 as:\n");
    printf("                    -S 16:0909\n");
    printf("                  For Example, enter 49-bit Keystream as:\n");
    printf("                    -S 49:123456789ABC80\n");
    printf("                  For Example, enter 49-bit Keystream (MBP 70) as:\n");
    printf("                    -S 49:ED0AED4AED4AED4A\n");
    printf("                  Optional frame alignment controls (decimal bits):\n");
    printf("                    -S 168:0123456789ABCDEF0123456789ABCDEF0123456789:0:49\n");
    printf("                  (offset only defaults step to 49 bits per AMBE frame)\n");
    printf("                  Only one of -9, -A and -S applies at a time: the last one given.\n");
    printf("\n");
    printf("  -k <file>     Import Key List from csv file (Decimal Format) -- Lower Case 'k'.\n");
    printf("                  Only supports NXDN, DMR Basic Privacy (decimal value).\n");
    printf("                  (dPMR and Hytera 32/64 char not supported, DMR uses TG value as key id -- "
           "EXPERIMENTAL!!).\n");
    printf("\n");
    printf("  -K <file>     Import Key List from csv file (Hexidecimal Format) -- Capital 'K'.\n");
    printf("                  Use for Hex Value Hytera 10-char BP keys, RC4 10-char, DES 16-char Hex Keys, and "
           "AES128/256 32/64-char keys.\n");
    printf("\n");
    printf("  -4            Force Privacy Key over Encryption Identifiers (DMR MBP/HBP and NXDN Scrambler)\n");
    printf("\n");
    printf("  -0            Force RC4 Key over Missing PI header/LE Encryption Identifiers (DMR)\n");
    printf("\n");
    printf("      --m17-scrambler-key <hex>  M17 8/16/24-bit nonzero scrambler seed (2/4/6 digits)\n");
    printf("      --m17-aes-key <hex>  M17 AES-128/192/256 key (32/48/64 digits, not all zero); separate from "
           "signature keys\n");
    printf("      --dmr-force-algid <hex>  Force DMR ALG ID over Missing PI header/LE Encryption Identifiers.\n");
    printf("\n");
    printf("  -3            Disable DMR Late Entry Encryption Identifiers (VC6 Single Burst)\n");
    printf("                  Note: Disable this if false positives on Voice ENC occur.\n");
    printf("\n");
}

static void
dsd_cli_usage_section_advanced(void) {
    dsd_cli_usage_section_advanced_decoder_options();
    dsd_cli_usage_section_advanced_key_options();
}

static void
dsd_cli_usage_section_trunking_and_tools(void) {
    printf("Trunking Options:\n");
    printf("  -C <file>     Import Channel to Frequency Map (channum, freq) from csv file. (Capital C)\n");
    printf("                 Optional name, mode and key columns; see examples/conventional_scan_modes.csv.\n");
    printf("      --dmr-chan-overrides <file>  Your DMR Tier III channels over the channel map: lpcn,frequency_hz\n");
    printf("                 rows (decimal; 0 hides the channel), up to 256. For DMR Tier III only; the channel\n");
    printf("                 map other trunking protocols use is not changed. Ignored, with a notice and the\n");
    printf("                 file unread, when the session does not decode DMR frames (-r, -fU too) or runs\n");
    printf("                 a trunk scan.\n");
    printf("  -G <file>     Import Group List Allow/Block and Label from csv file.\n");
    printf("                 (See group.csv for example)\n");
    printf("      --src-csv <file>   Source ID (radio ID) list CSV: id,name[,tags] names radios; with policy\n");
    printf("                 columns (mode,audio,record,stream) it can also block or mute them, or keep their\n");
    printf("                 calls out of recordings or the export.\n");
    printf("      --p25-bandplan <file>   P25 band plan CSV (IDEN table) for sites that never send IDEN_UP.\n");
    printf("                 Cannot be combined with --trunk-scan; use per-target p25_bandplan_csv.\n");
    printf("      --p25-bandplan-export <file>  Write the learned P25 band plan CSV once at clean shutdown.\n");
    printf("  -T            Enable Trunking Features (NXDN/P25/EDACS/DMR) with RIGCTL/TCP or RTL Input\n");
    printf("  -Y            Enable Scanning Mode with RIGCTL/TCP or RTL Input\n");
    printf("                 Row mode: p25, dmr, nxdn96, nxdn48, dpmr, dstar, ysf, m17, tetra-dmo (TETRA DMO),\n");
    printf("                 nfm or am (analog);\n");
    printf("                 blank inherits globals.\n");
    printf("                 Scans conventional frequencies; use -T for trunking.\n");
    printf("      --trunk-scan <targets.csv>  Enable single-tuner trunk scan target rotation.\n");
    printf("                 Repeat it to scan several target lists in one session (at most 8, in order).\n");
    printf("      --trunk-scan-off <targets.csv>  Load a target list that starts switched off.\n");
    printf("                 Uses per-target chan_csv values; cannot be combined with global -C or IQ replay.\n");
    printf("      --trunk-scan-hold <target-id>  Start the trunk scan on that target and hold it there, as typing\n");
    printf("                 its frequency does; y continues the scan. Refused for an id no target has, or a target\n");
    printf("                 in a list that starts off or whose width does not fit.\n");
    printf("      --trunk-scan-dwell-ms <ms>  Set default idle dwell per target (250..600000, default 3000).\n");
    printf("      --trunk-scan-activity-hold-ms <ms>  Set the conventional digital activity hold (DMR, P25,\n");
    printf("                 NXDN, YSF, D-STAR, dPMR, M17, TETRA DMO) and the analog (nfm/am-conventional)\n");
    printf("                 carrier tail (250..600000, default 1200).\n");
    printf("      --scan-voice-only  Digital conventional scan rows/targets: hold only for decoded voice.\n");
    printf("                 Trunked targets use idle dwell and protocol call-following timers.\n");
    printf("                 Analog rows and targets ignore it and hold on carrier.\n");
    printf("      --no-scan-voice-only  Turn --scan-voice-only off (also over a config file value).\n");
    printf("      --scan-skip-silent  Skip a silent conventional scan channel after a quick RF check; applies to\n");
    printf("                 -Y and --trunk-scan conventional targets, never a row option. Radio inputs only\n");
    printf("                 (rtl, rtltcp, soapy, airspy); an Airspy is checked on -i airspy, not through\n");
    printf("                 SoapySDR. See docs/trunk-scan.md for the receivers, rates and widths it checks.\n");
    printf("      --no-scan-skip-silent  Turn --scan-skip-silent off (also over a config file value).\n");
    printf("      --scan-skip-silent-ms <ms>  Expert: length of the skip-silent reading, rounded up to 10 ms slices\n");
    printf("                 (10..500; default the calibrated nine slices). Fewer than nine slices (10..80 ms)\n");
    printf("                 are not calibrated: a weak or fading signal can read silent and be skipped; DMR\n");
    printf("                 channels are still read for at least six slices (60 ms or a little more).\n");
    printf("      --scan-voice-qualify-ms <ms>  Window after sync in which voice must appear or the scan moves on "
           "(100..600000, default 1000).\n");
    printf("      --scan-voice-hold-ms <ms>  Time to stay after the last voice frame (100..600000, default 2000).\n");
    printf("                 Global qualify/hold timings apply to -Y; trunk-scan conventional rows use\n");
    printf("                 dwell_ms/activity_hold_ms, or their own row options.\n");
    printf("      --scan-max-visit-ms <ms>  Maximum time on one scan target per visit (0 disables, else "
           "1000..3600000; default 0).\n");
    printf("                 Applies to -Y and --trunk-scan; can cut an ongoing call short.\n");
    printf("  -W            Use Imported Group List as a Trunking Allow/White List -- Only Tune with Mode A\n");
    printf("  -p            Disable Tune to Private Calls (DMR TIII, P25, NXDN Type-C and Type-D)\n");
    printf("  -E            Disable Tune to Group Calls (DMR TIII, Con+, Cap+, P25, NXDN Type-C, and Type-D)\n");
    printf("  -e            Enable Tune to Data Calls (DMR TIII, Cap+, NXDN Type-C)\n");
    printf("                 (NOTE: No Clear Distinction between Cap+ Private Voice Calls and Data Calls -- Both "
           "enabled with Data Calls)\n");
    printf("      --tg-lockout-session   !/@ and Skip avoid targets in memory until stop or list reload\n");
    printf("      --tg-lockout-persist   Save !/@ and Skip lockouts to the global group file (default)\n");
    printf("      --enc-lockout          P25: Silently classify voice; follow only calls with usable keys\n");
    printf("      --enc-follow           P25: Follow encrypted grants without key lockout (default)\n");
    printf("  -I <dec>      Specify TG to Hold During Trunking (DMR, P25, NXDN Type-C Trunking)\n");
    printf("  -U <port>     Enable RIGCTL/TCP; Set TCP Port for RIGCTL. (4532 on SDR++)\n");
    printf("  -B <Hertz>    Set RIGCTL Setmod Bandwidth in Hertz (0 - default - Off): the FM passband the peer is\n");
    printf("                 asked for wherever it does not demodulate the analog monitor (digital modes, radio\n");
    printf("                 inputs). On the FM monitor of PCM input it stands in for an unset --nfm-bandwidth-hz\n");
    printf("                 (0 = the peer's own passband); never used on AM.\n");
    printf("                 P25 - 12000; NXDN48 - 7000; NXDN96: 12000; DMR - 7000-12000; EDACS/PV - 12000-24000;\n");
    printf("                 May vary based on system stregnth, etc.\n");
    printf("  -t <secs>     Voice/sync-loss hangtime, 0 or more seconds (default 2); also -Y scan speed.\n");
    printf("                 Does not set --trunk-scan target dwell or DMR control-channel acquisition time.\n");
    printf("                 In --trunk-scan, -t never shortens a conventional target's idle dwell; see "
           "--scan-skip-silent.\n");
    printf("\n");
    printf(" Trunking Example TCP: dsd-neo -fs -i tcp -U 4532 -T -C dmr_t3_chan.csv -G group.csv --frontend terminal "
           "2> log.txt\n");
    printf(" Trunking Example RTL: dsd-neo -fs -i rtl:0:450M:26:-2:8 -T -C connect_plus_chan.csv -G group.csv "
           "--frontend terminal 2> "
           "log.txt\n");
    printf("\n");
    printf("DMR TIII Tools:\n");
    printf("      --calc-lcn <file>      Calculate LCNs from a CSV of frequencies (Hz or MHz).\n");
    printf("      --calc-cc-freq <freq>  Anchor CC frequency (Hz, or MHz below 100000). Needs --calc-lcn.\n");
    printf("      --calc-cc-lcn <int>    Anchor CC LCN number (1-4094). Needs --calc-lcn.\n");
    printf("      --calc-step <hz>       Override inferred channel step (Hz, e.g., 12500). Needs --calc-lcn.\n");
    printf("      --calc-start-lcn <int>  Starting LCN when no anchor (1-4094, default 1). Needs --calc-lcn.\n");
    printf(" Example: dsd-neo --calc-lcn freqs.csv --calc-cc-freq 451.2375 --calc-cc-lcn 50\n");
    printf("\n");
}

void
dsd_cli_usage(void) {
    dsd_cli_usage_section_intro();
    dsd_cli_usage_section_io();
    dsd_cli_usage_section_radio_and_encoder();
    dsd_cli_usage_section_decode();
    dsd_cli_usage_section_advanced();
    dsd_cli_usage_section_trunking_and_tools();
}
