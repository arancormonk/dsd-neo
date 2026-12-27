#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

usage() {
  cat << 'USAGE'
Usage: tools/fetch-pinned-file.sh <url> <sha256> <destination>

Download one file for a CI job and check it against a pinned SHA256, retrying with a
backoff. The destination is replaced only by a complete file with the right digest.

Environment:
  CI_FETCH_ATTEMPTS    Downloads before giving up (default: 5).
  CI_FETCH_BACKOFF_S   Seconds before the first retry, doubled each time (default: 5).
USAGE
}

if [[ $# -ne 3 ]]; then
  usage >&2
  exit 2
fi

url=$1
want=$2
dest=$3
if [[ ! "$want" =~ ^[0-9a-f]{64}$ ]]; then
  echo "invalid pinned SHA256 for $url: '$want'" >&2
  exit 2
fi
if [[ -d "$dest" ]]; then
  echo "the destination for $url is a directory: $dest" >&2
  exit 2
fi
attempts="${CI_FETCH_ATTEMPTS:-5}"
delay="${CI_FETCH_BACKOFF_S:-5}"
if [[ ! "$attempts" =~ ^[1-9][0-9]*$ || ! "$delay" =~ ^[0-9]+$ ]]; then
  echo "CI_FETCH_ATTEMPTS must be a positive integer and CI_FETCH_BACKOFF_S a non-negative one." >&2
  exit 2
fi
# Read a zero-padded value such as 08 as decimal, not octal.
delay=$((10#$delay))

sha256_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}

# One download, without a retry of its own. The Windows runner has curl and may lack wget.
if command -v wget > /dev/null 2>&1; then
  tool=wget
  download_to() {
    wget --no-verbose --tries=1 --timeout=30 -O "$1" "$url"
  }
else
  tool=curl
  download_to() {
    curl --fail --silent --show-error --location --connect-timeout 30 --speed-limit 1 --speed-time 30 \
      --output "$1" "$url"
  }
fi

# Beside the destination, so the rename that installs it cannot leave part of a file.
download=$(mktemp "$dest.XXXXXX")
trap 'rm -f "$download"' EXIT
attempt=1
while true; do
  status=0
  download_to "$download" || status=$?
  if ((status == 0)); then
    actual=$(sha256_of "$download")
    if [[ "$actual" == "$want" ]]; then
      break
    fi
    problem="its SHA256 is $actual, not the pinned $want"
  else
    problem="$tool exit status $status"
  fi
  if ((attempt >= attempts)); then
    echo "Could not get the pinned $url after $attempt attempts: $problem." >&2
    exit 1
  fi
  echo "Download of $url failed (attempt $attempt/$attempts): $problem; retrying in ${delay}s." >&2
  sleep "$delay"
  attempt=$((attempt + 1))
  delay=$((delay * 2))
done
chmod 0644 "$download"
mv -f "$download" "$dest"
