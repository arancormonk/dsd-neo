#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/qmllint.sh must fail on a finding, on a QML type name its headers do not
# describe, without a qmllint and when qmllint dies, and pass a clean file that
# uses the app's C++ types. A throwaway repository holds copies of the script and
# the headers it reads, so a case can break one; the real Qt kit does the rest.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
if ! command -v git > /dev/null 2>&1; then
  missing_tool "git not available"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

REPO="$WORK/repo"
mkdir -p "$REPO/tools" "$REPO/src/ui" "$WORK/home" "$WORK/empty"
git -C "$REPO" init -q
cp "$ROOT_DIR/tools/qmllint.sh" "$ROOT_DIR/tools/ci-dependency-pins.env" "$REPO/tools/"
cp -R "$ROOT_DIR/include" "$REPO/include"
cp -R "$ROOT_DIR/src/ui/qt" "$REPO/src/ui/qt"

fail() {
  echo "FAIL: $1" >&2
  cat "$WORK/out" >&2
  exit 1
}

# run <expected: pass|fail> <description> <command...>
run() {
  local expected=$1 what=$2 status=0
  shift 2
  (cd "$REPO" && "$@") > "$WORK/out" 2>&1 || status=$?
  if [[ $expected == pass && $status -ne 0 ]]; then
    fail "$what: exit $status, expected success"
  elif [[ $expected == fail && $status -eq 0 ]]; then
    fail "$what: passed, expected a failure"
  fi
}

says() {
  grep -qF -- "$1" "$WORK/out" || fail "output lacks: $1"
}

cat > "$WORK/Clean.qml" << 'QML'
import QtQuick
import DsdNeo

Item {
    id: root
    readonly property real level: map.zoom
    MapView {
        id: map
        anchors.fill: root
        labelFont.pixelSize: 12
        onViewportChanged: map.zoomIn()
    }
}
QML

# No qmllint: neither a kit that lacks it nor a machine without Qt passes.
run fail "kit without qmllint" env DSD_QT_HOST_ROOT="$WORK/empty" tools/qmllint.sh -- "$WORK/Clean.qml"
says "$WORK/empty/bin/qmllint not found"
mkdir "$WORK/bin"
for tool in bash cat dirname env git grep readlink sed; do
  ln -s "$(command -v "$tool")" "$WORK/bin/$tool"
done
run fail "no Qt at all" env -u DSD_QT_HOST_ROOT -u QT_HOST_ROOT HOME="$WORK/home" PATH="$WORK/bin" \
  bash tools/qmllint.sh -- "$WORK/Clean.qml"
says "qmllint not found"
# The hook asks first, and records a missing tool instead of a failure.
rc=0
env -u DSD_QT_HOST_ROOT -u QT_HOST_ROOT HOME="$WORK/home" PATH="$WORK/bin" bash tools/qmllint.sh --check-tools || rc=$?
if [[ $rc -ne 77 ]]; then
  echo "FAIL: --check-tools without a qmllint exits $rc, not 77" >&2
  exit 1
fi

run pass "help" tools/qmllint.sh --help

# The rest needs the Qt the script finds here.
(cd "$REPO" && tools/qmllint.sh -- "$WORK/Clean.qml") > "$WORK/out" 2>&1 || true
if grep -q '^qmllint: qmllint not found' "$WORK/out"; then
  missing_tool "qmllint not available"
fi
run pass "clean file" tools/qmllint.sh -- "$WORK/Clean.qml"
says "1 file(s) clean"
QMLLINT=$(sed -n 's/^qmllint [^ ]* (\(.*\))$/\1/p' "$WORK/out")

# A warning-level finding, on which qmllint alone exits 0: a C++ type's members
# are known, so a wrong one is found.
sed 's/map\.zoomIn()/map.zoomSideways()/' "$WORK/Clean.qml" > "$WORK/Member.qml"
run fail "unknown member of a C++ type" tools/qmllint.sh -- "$WORK/Clean.qml" "$WORK/Member.qml"
says "[missing-property]"

# An info-level finding: qmllint only informs of this one by default.
sed 's/^import QtQuick$/&\nimport QtQuick.Controls/' "$WORK/Clean.qml" > "$WORK/Import.qml"
run fail "unused import" tools/qmllint.sh -- "$WORK/Import.qml"
says "[unused-imports]"

# A settings file beside the QML turns nothing off.
printf '[Warnings]\nMissingProperty=disable\n' > "$WORK/.qmllint.ini"
run fail "settings file" tools/qmllint.sh -- "$WORK/Member.qml"
rm "$WORK/.qmllint.ini"

# The JavaScript the screens import is read too, and by default. qmllint checks
# only its syntax.
printf '.pragma library\nfunction last(a, b) {\n    return b;\n}\n' > "$WORK/Fine.js"
printf '.pragma library\nfunction last(a, b {\n    return b;\n}\n' > "$WORK/Broken.js"
run pass "clean JavaScript" tools/qmllint.sh -- "$WORK/Fine.js"
run fail "JavaScript syntax error" tools/qmllint.sh -- "$WORK/Broken.js"
says "[syntax]"
mkdir "$WORK/held"
mv "$REPO/src/ui/qt/qml" "$WORK/held/qml"
mkdir "$REPO/src/ui/qt/qml"
cp "$WORK/Clean.qml" "$WORK/Broken.js" "$REPO/src/ui/qt/qml/"
git -C "$REPO" add src/ui/qt/qml
run fail "default selection" tools/qmllint.sh
says "Broken.js"
says "on 2 file(s)"
# A file deleted and not staged is still in git's list.
rm "$REPO/src/ui/qt/qml/Broken.js"
run pass "unstaged deletion" tools/qmllint.sh
rm -r "$REPO/src/ui/qt/qml"
mv "$WORK/held/qml" "$REPO/src/ui/qt/qml"

run fail "missing file" tools/qmllint.sh -- "$WORK/Absent.qml"
run fail "syntax error" tools/qmllint.sh -- "$ROOT_DIR/tools/qmllint.sh"

# A kit whose qmllint reports another version, then one whose qmllint dies.
KIT="$WORK/kit"
mkdir -p "$KIT/bin"
for tool in qtpaths6 qtpaths qmake6 qmake; do
  if [[ -x "$(dirname "$QMLLINT")/$tool" ]]; then
    printf '#!/usr/bin/env bash\nexec "%s" "$@"\n' "$(dirname "$QMLLINT")/$tool" > "$KIT/bin/$tool"
    chmod +x "$KIT/bin/$tool"
  fi
done
cat > "$KIT/bin/qmllint" << FAKE
#!/usr/bin/env bash
if [[ "\$1" == --version ]]; then
  echo "qmllint 6.0.0"
  exit 0
fi
if [[ -n "\${FAKE_QMLLINT_DIES:-}" ]]; then
  kill -SEGV \$\$
fi
exec "$QMLLINT" "\$@"
FAKE
chmod +x "$KIT/bin/qmllint"
run pass "another version" env DSD_QT_HOST_ROOT="$KIT" tools/qmllint.sh -- "$WORK/Clean.qml"
says "qmllint: NOTE: version 6.0.0 differs from the pinned Qt"
run fail "qmllint dies" env DSD_QT_HOST_ROOT="$KIT" FAKE_QMLLINT_DIES=1 tools/qmllint.sh -- "$WORK/Clean.qml"

# A type registered under a name no header gives, and a header that names one
# the app does not register.
sed -i.orig 's/"DsdNeo", 1, 0, "MapView"/"DsdNeo", 1, 0, "MapCanvas"/' "$REPO/src/ui/qt/qt_ui.cpp"
run fail "registered name differs" tools/qmllint.sh -- "$WORK/Clean.qml"
says "< MapCanvas"
says "> MapView"
mv "$REPO/src/ui/qt/qt_ui.cpp.orig" "$REPO/src/ui/qt/qt_ui.cpp"
sed -i.orig 's/^    QML_NAMED_ELEMENT(Waterfall)$//' "$REPO/src/ui/qt/spectrum_view_item.h"
run fail "described type missing" tools/qmllint.sh -- "$WORK/Clean.qml"
says "< Waterfall"
mv "$REPO/src/ui/qt/spectrum_view_item.h.orig" "$REPO/src/ui/qt/spectrum_view_item.h"
run pass "restored headers" tools/qmllint.sh -- "$WORK/Clean.qml"

echo "PASS: tools/qmllint.sh"
