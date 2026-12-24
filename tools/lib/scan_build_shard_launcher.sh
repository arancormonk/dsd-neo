#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# CMake compiler launcher for tools/scan_build.sh --shard: scan_build_shard_launcher.sh ANALYZER ARG...
# Every shard compiles every translation unit, because the build links them, but only one of the DSD_SCAN_SHARD_COUNT
# shards passes a given unit to scan-build's compiler wrapper (ccc-analyzer or c++-analyzer), which compiles and then
# analyzes it. The others run the compiler that wrapper would have used. A unit's shard follows from its object path,
# which is the same in every shard; a command without one is analyzed by all of them.
set -euo pipefail

analyzer=$1
index=${DSD_SCAN_SHARD_INDEX:?}
count=${DSD_SCAN_SHARD_COUNT:?}

object=""
previous=""
for arg in "$@"; do
  if [[ "$previous" == "-o" ]]; then
    object=$arg
  fi
  previous=$arg
done

# The defaults are the wrapper's own (DetermineCompiler in ccc-analyzer).
case "$OSTYPE" in
  darwin*) default_c=clang default_cxx=clang++ ;;
  freebsd* | openbsd*) default_c=cc default_cxx=c++ ;;
  *) default_c=gcc default_cxx=g++ ;;
esac
case "${analyzer##*/}" in
  ccc-analyzer) compiler=${CCC_CC:-$default_c} ;;
  c++-analyzer) compiler=${CCC_CXX:-$default_cxx} ;;
  *)
    echo "scan_build_shard_launcher: $analyzer is not scan-build's compiler wrapper" >&2
    exit 1
    ;;
esac

# The wrapper reads this setting with shell quoting, which is not repeated here.
if [[ "$compiler" == *[\"\'\\]* ]]; then
  echo "scan_build_shard_launcher: quoting in CCC_CC or CCC_CXX is not supported: $compiler" >&2
  exit 1
fi

if [[ -z "$object" ]]; then
  exec "$@"
fi
checksum=$(printf '%s' "$object" | cksum)
if ((${checksum%% *} % count == index - 1)); then
  exec "$@"
fi
shift
read -r -a command <<< "$compiler"
exec "${command[@]}" "$@"
