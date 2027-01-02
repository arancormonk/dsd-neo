# Security Requirements

DSD-neo is a native C/C++ command-line decoder and signal-processing tool. Its
main security goal is to process potentially malformed radio, file, and network
inputs without memory corruption, credential exposure, unexpected process
execution, or unsafe release behavior.

## What Users Can Expect

- Public CLI and library paths should validate externally supplied files,
  frames, packets, metadata, and configuration values before use.
- Parser and decoder changes should keep reads and writes within documented
  buffers and state objects.
- Normal decode paths should not execute shells or spawn external processes.
- Network-facing features are explicit opt-in inputs or outputs, not hidden
  background listeners.
- PCM UDP input and M17 frame listeners default to loopback unless the user
  explicitly binds a wider address such as `0.0.0.0`.
- Release and CI workflows should use least-privilege permissions and avoid
  exposing release credentials to pull-request code.
- Security vulnerabilities should be handled through the private reporting
  process in `SECURITY.md`.

## What Users Should Not Expect

- DSD-neo is not a sandbox. Users processing untrusted captures or network
  streams should still use normal OS isolation, least privilege, and media
  hardening practices.
- DSD-neo does not provide patent licensing advice or patent clearance.
- DSD-neo does not authenticate an upstream radio system, SDR device, capture
  file, TCP/UDP peer, or rdio-scanner endpoint.
- DSD-neo does not provide encrypted transport for UDP/TCP audio, M17 UDP, or
  local control channels. Use a trusted local network, VPN, SSH tunnel, TLS
  proxy, or equivalent transport protection when crossing trust boundaries.
- DSD-neo does not provide secure secret storage, with one exception, the
  RadioReference password on Android (below). User-supplied radio keys,
  keystream CSVs, rdio API keys, and RadioReference credentials remain local
  files, command-line arguments, or process memory controlled by the user. A
  RadioReference username and application-key override are stored in plain
  application settings; the account password is held in process memory for one
  app session. It is written to disk only by the Android app, only when the user
  turns on Remember password, and only encrypted under an Android Keystore key,
  with no plain-text fallback. That key asks for no screen lock, so code running
  as the app can use it. The application key a build is
  compiled with is extractable from the shipped binary with `strings` and is not
  treated as a secret. The Qt/Android app's configuration backup (see
  Cryptography and Credentials) carries these settings and the saved radio
  keys, encrypted under a passphrase the user chooses; the RadioReference
  password is never in it.
- Floating-point DSP output is not guaranteed to be bit-identical across all
  compiler, architecture, SIMD, and optimization combinations.

## Threat Model

Relevant threats include:

- malformed radio frames, IQ metadata, WAV metadata, config files, CSV files, or
  network packets triggering buffer overflows or undefined behavior
- crafted inputs driving excessive CPU work, disk writes, or unstable state
  transitions
- mistakes in SIMD, DSP, protocol, FEC, crypto, or architecture-specific code
  paths
- accidental release of generated binaries, private captures, credentials,
  radio keys, API keys, or signing material
- compromised CI/CD dependencies or workflow changes
- vulnerabilities in vendored third-party code
- disclosure of local recordings or metadata through misconfigured export paths
  or rdio API endpoints

Out-of-scope threats include:

- physical radio-layer attacks outside the DSD-neo process
- legal authorization to monitor or decode any radio system
- patent enforcement or licensing disputes
- malicious local users who can already read the same config, key, capture, or
  recording files as the DSD-neo process
- compromise of GitHub, AUR, package-hosting, or SDR driver infrastructure
  outside the project's control

## Trust Boundaries

- Radio samples, symbols, protocol frames, capture files, CSV files, config
  files, and network packets are untrusted input.
- User-provided local radio keys, keystream maps, and rdio API keys are
  sensitive data and should not be logged, committed, or attached to issues.
- Vendored code under `src/third_party/` and inherited codec/protocol code is
  treated as external or legacy code and reviewed separately from new
  project-owned code.
- CI workflow files are security-sensitive because they control analyzer,
  packaging, release, SBOM, and attestation behavior.
- Release credentials, GitHub Actions secrets, AUR credentials, and signing
  material are sensitive resources and must not be exposed to untrusted
  pull-request code.

## Cryptography and Credentials

DSD-neo includes crypto helpers for interoperability with deployed land-mobile
radio protocols and vendor privacy modes. These helpers include AES, DES/TDEA,
RC4, RC2, and protocol-specific keystream handling.

Those algorithms are not a general-purpose security boundary for DSD-neo users.
Weak algorithms such as DES, RC4, and RC2 are retained only so DSD-neo can
decode interoperable protocol traffic when a user is legally authorized and
explicitly supplies the required key or keystream material. They should not be
used as a basis for new systems or new confidentiality designs.

The project does not:

- generate cryptographic keys or nonces for users, apart from the Android
  Keystore key that protects a remembered RadioReference password
- store passwords for authenticating external users
- provide key exchange or perfect-forward-secrecy protocols
- implement TLS
- promise encrypted storage for radio keys, API keys, captures, or recordings

Users should protect local config and key files with OS permissions, avoid
passing sensitive keys through shared shell history, and prefer encrypted
transport when using remote rdio API or network audio endpoints. Rdio API
uploads do not follow redirects; configure the final trusted endpoint directly.

A backup the user exports is encrypted; the configuration at rest is not, apart
from a remembered RadioReference password on Android. On Android it lies in the
app's private storage. On a computer the saved lists of both programs, radio keys
and the RadioReference application key included, are in the folders `library`,
`library.sessions` and `imports` beside the default config file
(`docs/config-system.md`, "Your Saved Lists"). Any program that runs as the user
can read them. The Qt/Android app can export its configuration,
saved radio keys included, as a passphrase-encrypted backup file written where
the user chooses (`android/README.md`, "Backup and restore";
`<dsd-neo/crypto/backup_seal.h>`):

- The key is scrypt (N = 2^16, r = 8, p = 2, about 64 MiB) over the
  NFC-normalized UTF-8 passphrase and a random 16-byte salt. The archive is
  sealed with AES-256-GCM under a random 12-byte nonce, and the whole 64-byte
  header, KDF parameters included, is authenticated as associated data.
- A backup's confidentiality rests on its passphrase alone. The app requires at
  least 8 characters but cannot judge strength, and nothing is escrowed: a lost
  passphrase cannot be recovered.
- Opening accepts only log2(N) 14..17, r 8 and p 1..4, so a file cannot demand
  more KDF memory or time than that, and no plaintext is released before the
  tag verifies.
- A restored backup is untrusted input even when its passphrase is right, since
  anyone can hand a user a crafted file together with its passphrase. Before
  anything is written the app validates the whole archive (format and version,
  size caps, a SHA-256 per carried file, paths confined to its own imports
  directory, the shape and identities of every store), then stages it and
  applies it at the next start behind an undo journal. Validation cannot vet
  decoder options, which a backup carries as typed, so the restore confirmation
  counts the systems and settings that carry them and users should restore only
  backups they made or trust.

The RadioReference import (`docs/radioreference-import.md`) parses untrusted XML
from a network peer, so its parser is hardened rather than trusted: DOCTYPE and
entity declarations abort the parse, parameter-entity parsing is off, `href` and
`multiRef` attributes inside the SOAP body are rejected as a serializer change
rather than followed, element matching is on local names only, `xsi:nil` is
honoured as absent rather than as empty text, and the response body is capped at
32 MB. Requests do not follow redirects and are restricted to http and https.
No credential reaches a log, a status string, an error string, or a test
fixture; assembled request bodies carry the password in cleartext and are
overwritten before being freed.

## Secure Design Controls

The project applies the following controls:

- explicit CMake source lists instead of broad source globbing
- public API declarations separated under `include/dsd-neo/`
- target-scoped warnings and warnings-as-errors by default
- project safe API wrappers for memory, string, and formatting calls
- broad CTest coverage across runtime, platform, DSP, IO, engine, FEC, crypto,
  protocol, core, and UI modules
- default-on Release-like compiler/linker hardening for supported Clang, GCC,
  and MSVC targets, with release verification in CI
- exclusive private sibling temp files for atomic user config, IQ metadata, and
  Rdio sidecar replacement
- redaction guardrails for key/keystream output paths, with intentional radio key/keystream reveal limited to the CLI-only
  `--show-keys` flag and shared redaction formatter helpers
- sanitizer CI for AddressSanitizer and UndefinedBehaviorSanitizer
- ThreadSanitizer preset for threading-sensitive local validation
- libFuzzer smoke targets for selected file, metadata, config, and protocol
  parsers
- static analysis through CodeQL, Semgrep, clang-tidy, cppcheck, scan-build,
  GCC `-fanalyzer`, include-what-you-use, and lizard
- Gitleaks and GitHub secret scanning for credential leakage
- OSV-Scanner and dependency review for dependency vulnerabilities
- pinned GitHub Actions, pinned CI source checkouts, pinned workflow downloads,
  and zizmor workflow security checks
- branch protection requiring status checks before merge

## Solo Maintainer Operating Mode

DSD-neo is allowed to operate as a solo-maintainer project, but the absence of
a routine second reviewer is treated as residual risk, not as implicit approval.
For security-sensitive, workflow, release, parser, crypto, dependency, or broad
runtime changes, the maintainer should:

- keep the change narrowly scoped and document the risk in the pull request or
  release notes
- run `tools/preflight_ci.sh` or a broader equivalent before merge
- avoid bypassing failing guardrails unless the bypass and mitigation are
  documented
- seek outside review for high-impact security or release-signing changes when
  practical

## Vulnerability Handling

Vulnerability reports are handled through `SECURITY.md`. Confirmed
vulnerabilities should result in a fix, release note or advisory, affected
version information, and reporter credit unless anonymity is requested.
