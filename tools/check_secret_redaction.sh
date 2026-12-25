#!/usr/bin/env bash
set -euo pipefail

repo_root=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$repo_root"

for tool in rg python3; do
  if ! command -v "$tool" > /dev/null 2>&1; then
    echo "$tool is required for secret redaction guardrail checks." >&2
    exit 2
  fi
done

# search ARGS...: rg over the project's own sources. No match is an answer; an
# error (a missing directory, a bad pattern) must not read as one.
search() {
  local rc=0
  rg -n "$@" src include apps android --glob '!src/third_party/**' --glob '!android/third_party/**' || rc=$?
  if [[ $rc -gt 1 ]]; then
    echo "The secret redaction search failed." >&2
    return "$rc"
  fi
}

secret_terms='[Kk]ey|KEY|KS|keystream|Scrambler|Encryption|Privacy|RC4|DES|AES|K[0-9]'
format_spec='%[#0 +*.0-9-]*(ll|l|z|j)?[Xxdu]'
output_call='LOG_[A-Z_]+|DSD_FPRINTF|DSD_DIAG_FPRINTF|\b(f?printf|printw|mvprintw|wprintw)\s*\('

raw_print_matches=$(
  search \
    -e "(${output_call}).*(${secret_terms}).*${format_spec}" \
    -e "(${output_call}).*${format_spec}.*(${secret_terms})"
)
raw_print_violations=$(
  printf '%s' "$raw_print_matches" |
    grep -Ev \
      'DSD_SECRET_REDACTED|KEY ID|Key ID|key ID|key id|ALG ID|MI\(|LFSR MI|DSD_KEY_SPEC|Scrambler - Type|Scrambler - %d|invalid key|duplicate key|out-of-range|expected key_hex|key->keystream mappings|empty key or keystream|exceeds capacity|MK:|UNK[0-9]|BPARMS|BParms|Reserved Value|parse failed|SAP|AN=%d|payload_keyid|payload_algid|Cipher: %u; Key ID' ||
    true
)

literal_reveal_violations=$(
  search -P 'dsd_secret_format_[A-Za-z0-9_]+\s*\(\s*[^,\n]+,\s*[^,\n]+,\s*(1|true)\s*,'
)

if [[ -n "$raw_print_violations" ]]; then
  echo "Potential secret material is printed outside redaction formatter helpers:" >&2
  printf '%s\n' "$raw_print_violations" >&2
  exit 1
fi

if [[ -n "$literal_reveal_violations" ]]; then
  echo "Potential secret material is formatted with an unconditional reveal flag:" >&2
  printf '%s\n' "$literal_reveal_violations" >&2
  exit 1
fi

# The frontends' log calls: Qt, logcat, Kotlin, the diagnostics log, LOG_*.
if ! python3 tools/check_log_secrets.py android apps src/ui/qt; then
  echo "A frontend log call may carry a key or a password (see tools/check_log_secrets.py)." >&2
  exit 1
fi
