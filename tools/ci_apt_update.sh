#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

usage() {
  cat << 'USAGE'
Usage: tools/ci_apt_update.sh

Refresh the apt package index for a CI job, retrying with a backoff. Runs
apt-get update directly as root and through sudo otherwise.

Environment:
  CI_APT_UPDATE_ATTEMPTS    apt-get update attempts before giving up (default: 5).
  CI_APT_UPDATE_BACKOFF_S   Seconds before the first retry, doubled each time (default: 15).
USAGE
}

if [[ $# -ne 0 ]]; then
  usage >&2
  exit 2
fi

# An Ubuntu mirror that is part way through a sync serves index files that do not
# match its Release file ("File has unexpected size ... Mirror sync in progress?").
# apt-get update then exits 100 and fails the job, and a manual re-run minutes later
# passes. A flake now costs a short wait; a mirror that stays broken still fails,
# after the attempt budget, with apt's own message on stderr and its exit status.
#
# A source that cannot be reached at all is only a warning to apt-get update, which
# exits 0 with the old or missing index, so a later install fails instead. Every
# attempt but the last sets APT::Update::Error-Mode=any (apt 2.0 and later), which
# turns that warning into a failure and so into a retry. The last attempt runs with
# apt's default mode, so a job never fails here where plain apt-get update passed.
attempts="${CI_APT_UPDATE_ATTEMPTS:-5}"
delay="${CI_APT_UPDATE_BACKOFF_S:-15}"
if [[ ! "$attempts" =~ ^[1-9][0-9]*$ || ! "$delay" =~ ^[0-9]+$ ]]; then
  echo "CI_APT_UPDATE_ATTEMPTS must be a positive integer and CI_APT_UPDATE_BACKOFF_S a non-negative one." >&2
  exit 2
fi
# Read a zero-padded value such as 08 as decimal, not octal.
delay=$((10#$delay))

apt_update() {
  if [[ "$(id -u)" -eq 0 ]]; then
    apt-get "$@" update
  else
    sudo apt-get "$@" update
  fi
}

attempt=1
while true; do
  status=0
  if ((attempt < attempts)); then
    apt_update -o APT::Update::Error-Mode=any || status=$?
  else
    apt_update || status=$?
  fi
  if ((status == 0)); then
    exit 0
  fi
  if ((attempt >= attempts)); then
    echo "apt-get update failed after $attempt attempts." >&2
    exit "$status"
  fi
  echo "apt-get update failed (attempt $attempt/$attempts); retrying in ${delay}s." >&2
  sleep "$delay"
  attempt=$((attempt + 1))
  delay=$((delay * 2))
done
