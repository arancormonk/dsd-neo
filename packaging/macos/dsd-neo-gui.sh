#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# bin/dsd-neo-gui of the macOS package: starts the window in DSD-neo.app, for the dsd-neo beside it.
#
# A script and not a link: macOS takes the path a program is started by for the place of its app, so by a link the
# window would find neither Qt's settings nor its resources. exec keeps the process, so what dsd-neo hands on reaches
# the window: the pipe, the signals and the exit code.
folder=$(CDPATH='' cd -P -- "$(dirname -- "$0")/.." && pwd) || exit 1
program=$folder/DSD-neo.app/Contents/MacOS/dsd-neo-gui
if [ ! -x "$program" ]; then
  echo "DSD-neo.app is not in $folder. Open it where it is now." >&2
  exit 1
fi
exec "$program" "$@"
