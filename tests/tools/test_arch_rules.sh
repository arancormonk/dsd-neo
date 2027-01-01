#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# cmake/arch_rules.cmake read src/ and include/dsd-neo/ only, so the two programs
# that host the engine, android/ and apps/, could cross any module boundary. It
# runs here over a throwaway tree holding one line of source at a time.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v cmake > /dev/null 2>&1; then
  missing_tool "cmake not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
REPO="$WORK/repo"

failures=0
# check VERDICT PATH LINE: LINE alone in PATH must pass, or be refused by name.
check() {
  local verdict="$1" path="$2" line="$3" rc=0
  rm -rf "$REPO"
  mkdir -p "$REPO/cmake" "$REPO/$(dirname -- "$path")"
  cp "$ROOT_DIR/cmake/arch_rules.cmake" "$REPO/cmake/"
  printf '%s\n' "$line" > "$REPO/$path"
  cmake -P "$REPO/cmake/arch_rules.cmake" > "$WORK/out" 2>&1 || rc=$?
  if [[ "$verdict" == pass && $rc -ne 0 ]]; then
    echo "FAIL: $path: '$line' was refused" >&2
    cat "$WORK/out" >&2
    failures=$((failures + 1))
  elif [[ "$verdict" == refuse ]] && { [[ $rc -eq 0 ]] || ! grep -qF "ARCH_RULES: $path:" "$WORK/out"; }; then
    echo "FAIL: $path: '$line' was not refused" >&2
    failures=$((failures + 1))
  fi
}

for host in android/dsdneo_jni.cpp apps/dsd-cli/main.c apps/dsd-gui/engine_run.cpp; do
  # What a program that runs the engine needs.
  check pass "$host" '#include <dsd-neo/engine/engine.h>'
  check pass "$host" '#include <dsd-neo/io/rtl_device.h>'
  check pass "$host" '#include <dsd-neo/core/state.h>'
  check pass "$host" '#include <dsd-neo/runtime/bootstrap.h>'
  check pass "$host" '#include <dsd-neo/app_control/frontend_runtime.h>'
  # What it reaches through app-control or the runtime.
  check refuse "$host" '#include <dsd-neo/engine/trunk_scan.h>'
  check refuse "$host" '#include <dsd-neo/io/rtl_stream_c.h>'
  check refuse "$host" '#include <dsd-neo/dsp/frame_sync.h>'
  check refuse "$host" '#include "dsd-neo/protocol/p25/p25_trunk_sm.h"'
  check refuse "$host" '#include <dsd-neo/fec/bch.h>'
  check refuse "$host" '    rtl_stream_tune(ctx, freq);'
  # Constructs no project source may hold.
  check refuse "$host" '    exit(1);'
  check refuse "$host" '    std::exit(1);'
  check refuse "$host" '__attribute__((weak)) void f(void);'
  check refuse "$host" '__attribute__ ((weak)) void f(void);'
  check refuse "$host" '#include <libusb.h>'
  check refuse "$host" '#include <curses.h>'
done

# The command-line program opens the terminal UI; the Android shell has its own.
check pass apps/dsd-cli/frontend.c '#include <dsd-neo/ui/ui_async.h>'
check refuse android/main.cpp '#include <dsd-neo/ui/ui_async.h>'
check refuse apps/dsd-cli/frontend.c '#include <QString>'
check refuse apps/dsd-cli/frontend.c '#include <qobject.h>'
check refuse apps/dsd-cli/frontend.c '#include <jni.h>'

# Qt in the desktop window's program, but not in what runs or serves the engine there; leaving Qt's event loop is no exit().
check pass apps/dsd-gui/main.cpp '#include <QString>'
check pass apps/dsd-gui/main.cpp '    QCoreApplication::exit(0);'
check refuse apps/dsd-gui/main.cpp '    exit(0);'
check refuse apps/dsd-gui/main.cpp '#include <jni.h>'
check refuse apps/dsd-gui/main.cpp '#include <dsd-neo/ui/ui_async.h>'
check refuse apps/dsd-gui/engine_run.h '#include <QString>'
check refuse apps/dsd-gui/console_capture.cpp '#include <qobject.h>'

# Qt in the shell, but not in the parts tests build without it.
check pass android/decoder_host_android.h '#include <QString>'
check refuse android/session_objects.cpp '#include <QString>'
check refuse android/session_objects.cpp '#include <qcoreapplication.h>'
check refuse android/start_status.h '#include <QtGlobal>'

# JNI and the NDK stay in the sources no host test compiles.
check pass android/decoder_host_android.cpp '#include <QJniObject>'
check pass android/dsdneo_jni.cpp '#include <android/log.h>'
check refuse android/decoder_host_android_files.cpp '#include <QJniObject>'
check refuse android/location_record.h '#include <jni.h>'
for header in QtCore/QJniObject QtCore/qjniobject.h qjnienvironment.h QtCore/qcoreapplication_platform.h \
  QtCore/QtJniTypes QtCore/qjnitypes_impl.h; do
  check pass android/main.cpp "#include <$header>"
  check refuse android/decoder_host_android_files.cpp "#include <$header>"
done

# Leaving Qt's event loop is no exit(), and neither is a comment.
check pass android/decoder_host_android.cpp '    QCoreApplication::exit(0);'
check refuse android/decoder_host_android.cpp '    QCoreApplication::exit(0); exit(0);'
check pass android/decoder_host_android.cpp '     * the teardown went on waiting. exit() leaves the loop'

# Vendored sources are not the project's.
check pass android/third_party/libusb/core.c '    exit(1);'

# Only the two programs decide on which lists they work.
for call in 'dsd_app_library_start(&request);' 'x = dsd_app_library_start_terminal (1, 1);' 'dsd_library::start(request, nullptr);'; do
  check pass apps/dsd-cli/main.c "    $call"
  check pass apps/dsd-gui/main.cpp "    $call"
  check pass src/ui/qt/first_library.cpp "    $call"
  check pass src/app_control/library/library_start.cpp "    $call"
  check refuse src/ui/qt/ui_controller.cpp "    $call"
  check refuse src/ui/terminal/systems_menu.c "    $call"
  check refuse android/main.cpp "    $call"
done
check pass src/ui/terminal/systems_menu.c '#include <dsd-neo/app_control/library_start.h>'
check pass src/ui/terminal/systems_menu.c ' * dsd_app_library_start() has been called by then'

# The boundaries of src/ hold as before.
check refuse src/ui/qt/ui_controller.cpp '#include <dsd-neo/engine/engine.h>'
check refuse src/ui/terminal/menus.c '    rtl_stream_tune(ctx, freq);'
check refuse src/core/init.c '#include <QString>'
check refuse src/core/init.c '__attribute__ ((weak)) void f(void);'

if [[ $failures -ne 0 ]]; then
  echo "TOOLS_ARCH_RULES: $failures failure(s)" >&2
  exit 1
fi
echo "TOOLS_ARCH_RULES: OK"
