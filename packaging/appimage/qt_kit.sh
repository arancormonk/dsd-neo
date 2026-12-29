#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# Name the Qt kit the AppImage's window is built with: the folder below .deps/ that holds it, which a workflow caches
# under the same name. The name holds a digest of the kit's pins, so another version or archive is fetched afresh.
# With "system", print the name tools/ci_fetch_qt.sh knows the kit by.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
case "${1:-}" in
  x86_64) system=linux-x86_64 pins=QT_LINUX_X86_64_ ;;
  aarch64) system=linux-arm64 pins=QT_LINUX_ARM64_ ;;
  *)
    echo "usage: $0 <x86_64|aarch64> [system]" >&2
    exit 2
    ;;
esac
if [[ "${2:-}" == system ]]; then
  echo "$system"
  exit 0
fi
digest=$(grep -E "^(ANDROID_QT_VERSION|${pins}[A-Z0-9_]+)=" "$root/tools/ci-dependency-pins.env" | sha256sum)
echo "qt-$system-${digest:0:16}"
