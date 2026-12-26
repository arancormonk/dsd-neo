#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

if [[ $# -ne 1 ]]; then
  echo "usage: $0 <linuxdeploy-source>" >&2
  exit 2
fi

# The list names the libraries an AppImage leaves to the host. While CMake configures,
# linuxdeploy's generate-excludelist.sh fetches it once from the head of a branch and
# turns it into excludelist.h. CMake ignores a failure of that script, so one empty
# answer stopped the build later, at the missing header, and a change of the list would
# have changed what a release bundles. Run this before CMake configures the checkout:
# the generator then reads the list pinned in tools/ci-dependency-pins.env instead.
source_dir=$1
tools_dir=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=tools/ci-dependency-pins.env
source "$tools_dir/ci-dependency-pins.env"

# Point the generator at the copy beside it.
generator="$source_dir/src/core/generate-excludelist.sh"
download="wget --quiet \"\$url\" -O -"
pinned_read="cat \"\${BASH_SOURCE[0]%/*}/excludelist\""
original=$(< "$generator")
patched=${original/"$download"/"$pinned_read"}
if [[ "$patched" == "$original" ]]; then
  echo "$generator does not download its list the way this script replaces; update it for this linuxdeploy." >&2
  exit 1
fi

"$tools_dir/fetch-pinned-file.sh" \
  "https://raw.githubusercontent.com/AppImageCommunity/pkg2appimage/$APPIMAGE_EXCLUDELIST_SHA/excludelist" \
  "$APPIMAGE_EXCLUDELIST_SHA256" "$source_dir/src/core/excludelist"
printf '%s\n' "$patched" > "$generator.pinned"
mv -f "$generator.pinned" "$generator"
echo "linuxdeploy uses the exclude list at $APPIMAGE_EXCLUDELIST_SHA."
