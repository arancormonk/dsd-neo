#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

usage() {
  cat << 'USAGE'
Usage: tools/ci_sdkmanager_install.sh <package>...

Install Android SDK packages (such as "ndk;28.2.13676358") with the SDK's own
sdkmanager for a CI job, retrying with a backoff.

Environment:
  ANDROID_SDK_ROOT             The SDK to install into; its cmdline-tools/latest
                               sdkmanager runs (required).
  CI_SDKMANAGER_ATTEMPTS       sdkmanager runs before giving up (default: 4).
  CI_SDKMANAGER_BACKOFF_S      Seconds before the first retry, doubled each time (default: 15).
USAGE
}

if [[ $# -eq 0 ]]; then
  usage >&2
  exit 2
fi

# dl.google.com sometimes ends a large download early. sdkmanager does not notice
# the short file, fails to unzip it ("Error reading Zip content from a
# SeekableByteChannel") and exits 1, which failed the APK job twice in a row. A
# fresh sdkmanager run downloads the whole archive again and installs into the
# same directory, so a retry is enough. A download that keeps failing still fails
# the job, after the attempt budget, with sdkmanager's own message and exit status.
sdk="${ANDROID_SDK_ROOT:-}"
if [[ -z "$sdk" ]]; then
  echo "ANDROID_SDK_ROOT is not set." >&2
  exit 2
fi
sdkmanager="$sdk/cmdline-tools/latest/bin/sdkmanager"
attempts="${CI_SDKMANAGER_ATTEMPTS:-4}"
delay="${CI_SDKMANAGER_BACKOFF_S:-15}"
if [[ ! "$attempts" =~ ^[1-9][0-9]*$ || ! "$delay" =~ ^[0-9]+$ ]]; then
  echo "CI_SDKMANAGER_ATTEMPTS must be a positive integer and CI_SDKMANAGER_BACKOFF_S a non-negative one." >&2
  exit 2
fi
# Read a zero-padded value such as 08 as decimal, not octal.
delay=$((10#$delay))

attempt=1
while true; do
  status=0
  "$sdkmanager" --install "$@" || status=$?
  if ((status == 0)); then
    exit 0
  fi
  if ((attempt >= attempts)); then
    echo "sdkmanager --install failed after $attempt attempts." >&2
    exit "$status"
  fi
  echo "sdkmanager --install failed (attempt $attempt/$attempts); retrying in ${delay}s." >&2
  sleep "$delay"
  attempt=$((attempt + 1))
  delay=$((delay * 2))
done
