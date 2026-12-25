#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
set -euo pipefail

# Lint the Qt frontend's QML and its JavaScript with qmllint. Every category
# qmllint reports by default fails the run except `unqualified`: the screens read
# the app's context properties by name throughout. In a .js file qmllint checks
# the syntax alone.
#
# The app registers its C++ types (module DsdNeo) at run time, so qmllint cannot
# find them on its own. Each such class names itself with QML_NAMED_ELEMENT (or
# the "QML.Element" class info "anonymous" for a type QML only holds), and this
# script describes the module from those headers for the run, with the moc and
# qmltyperegistrar of the same Qt. Nothing described is kept, so it cannot fall
# behind the headers.

ROOT_DIR=$(git rev-parse --show-toplevel 2> /dev/null || pwd)
cd "$ROOT_DIR"

usage() {
  cat << 'USAGE'
Usage: tools/qmllint.sh [--check-tools] [--] [files...]

Lints QML and QML's JavaScript files, any finding failing the run. Without
files, every .qml and .js file under src/ui/qt that git does not ignore is checked. --check-tools
only says whether a qmllint can be found (exit 77: no).

qmllint is taken from the first of these that applies:
  DSD_QT_HOST_ROOT, QT_HOST_ROOT   a desktop Qt kit (the directory above bin/)
  ~/Qt/<version>/gcc_64            the version pinned as ANDROID_QT_VERSION in
                                   tools/ci-dependency-pins.env
  PATH                             qmllint6 or qmllint, Qt 6's
USAGE
}

FILES=()
CHECK_TOOLS=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    -h | --help)
      usage
      exit 0
      ;;
    --check-tools)
      CHECK_TOOLS=1
      shift
      ;;
    --)
      shift
      FILES+=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      FILES+=("$1")
      shift
      ;;
  esac
done

if [[ ${#FILES[@]} -eq 0 ]]; then
  while IFS= read -r -d '' file; do
    # Git lists a file deleted and not staged, too.
    if [[ -f "$file" ]]; then
      FILES+=("$file")
    fi
  done < <(git ls-files -z --cached --others --exclude-standard -- 'src/ui/qt/*.qml' 'src/ui/qt/*.js')
  wait "$!" || {
    echo "qmllint: git could not list the files." >&2
    exit 1
  }
  if [[ ${#FILES[@]} -eq 0 ]]; then
    echo "qmllint: no tracked QML or JavaScript files under src/ui/qt." >&2
    exit 1
  fi
fi

fail() {
  echo "qmllint: $1" >&2
  exit 1
}

PINNED_VERSION=$(sed -n 's/^ANDROID_QT_VERSION=//p' tools/ci-dependency-pins.env)
[[ -n "$PINNED_VERSION" ]] || fail "ANDROID_QT_VERSION is missing from tools/ci-dependency-pins.env."

# A kit named in the environment is the one asked for: without a qmllint in it
# the run fails rather than checking with another Qt.
QMLLINT=""
KIT_ROOT="${DSD_QT_HOST_ROOT:-${QT_HOST_ROOT:-}}"
if [[ -n "$KIT_ROOT" ]]; then
  QMLLINT="$KIT_ROOT/bin/qmllint"
  [[ -x "$QMLLINT" ]] || fail "$QMLLINT not found; DSD_QT_HOST_ROOT or QT_HOST_ROOT names a kit without it."
elif [[ -x "${HOME:-}/Qt/$PINNED_VERSION/gcc_64/bin/qmllint" ]]; then
  QMLLINT="$HOME/Qt/$PINNED_VERSION/gcc_64/bin/qmllint"
else
  # Qt 5 installs a qmllint too, which only checks syntax.
  for name in qmllint6 qmllint; do
    candidate=$(command -v "$name" || true)
    if [[ -n "$candidate" && "$("$candidate" --version 2> /dev/null)" == "qmllint 6."* ]]; then
      QMLLINT="$candidate"
      break
    fi
  done
  if [[ -z "$QMLLINT" && $CHECK_TOOLS -eq 1 ]]; then
    exit 77
  fi
  [[ -n "$QMLLINT" ]] || fail "qmllint not found. Install Qt $PINNED_VERSION (desktop) or set DSD_QT_HOST_ROOT."
fi

if [[ $CHECK_TOOLS -eq 1 ]]; then
  exit 0
fi

VERSION=$("$QMLLINT" --version) || fail "$QMLLINT --version failed."
VERSION=${VERSION##* }
echo "qmllint $VERSION ($QMLLINT)"
if [[ "$VERSION" != "$PINNED_VERSION" ]]; then
  echo "qmllint: NOTE: version $VERSION differs from the pinned Qt $PINNED_VERSION; its findings can differ from CI's."
fi

# The rest of the same Qt.
QT_BIN=$(dirname "$(readlink -f "$QMLLINT")")
QT_QUERY=""
for tool in qtpaths6 qtpaths qmake6 qmake; do
  if [[ -x "$QT_BIN/$tool" ]]; then
    QT_QUERY="$QT_BIN/$tool"
    break
  fi
done
[[ -n "$QT_QUERY" ]] || fail "no qtpaths or qmake beside $QT_BIN/qmllint."
QT_LIBEXEC=$("$QT_QUERY" -query QT_HOST_LIBEXECS)
QT_HEADERS=$("$QT_QUERY" -query QT_INSTALL_HEADERS)
QT_METATYPES="$("$QT_QUERY" -query QT_INSTALL_ARCHDATA)/metatypes"
for tool in moc qmltyperegistrar; do
  [[ -x "$QT_LIBEXEC/$tool" ]] || fail "$QT_LIBEXEC/$tool not found."
done
FOREIGN_TYPES=""
for module in core gui qml quick; do
  # A distribution's file names carry its build type (qt6core_relwithdebinfo_metatypes.json).
  matches=("$QT_METATYPES/qt6${module}_"*metatypes.json)
  [[ -f "${matches[0]}" ]] || fail "no metatypes of Qt's $module module in $QT_METATYPES."
  FOREIGN_TYPES+="${FOREIGN_TYPES:+,}${matches[0]}"
done

WORK_DIR=$(mktemp -d)
trap 'rm -rf "$WORK_DIR"' EXIT
MODULE_DIR="$WORK_DIR/imports/DsdNeo"
mkdir -p "$MODULE_DIR"

METATYPES=()
while IFS= read -r header; do
  moc_out="$WORK_DIR/moc_$(basename "$header" .h).cpp"
  "$QT_LIBEXEC/moc" --output-json -I include -I src/ui/qt -I "$QT_HEADERS" -I "$QT_HEADERS/QtCore" \
    -I "$QT_HEADERS/QtGui" -I "$QT_HEADERS/QtQml" -I "$QT_HEADERS/QtQuick" -o "$moc_out" "$header" ||
    fail "moc failed on $header."
  METATYPES+=("$moc_out.json")
done < <(grep -lE '^[[:space:]]*(QML_NAMED_ELEMENT\(|Q_CLASSINFO\("QML\.Element")' src/ui/qt/*.h)
wait "$!" || fail "the headers that register QML types could not be searched."
"$QT_LIBEXEC/qmltyperegistrar" --generate-qmltypes="$MODULE_DIR/dsdneo.qmltypes" --import-name=DsdNeo \
  --major-version=1 --minor-version=0 --foreign-types="$FOREIGN_TYPES" -o "$WORK_DIR/registrations.cpp" \
  "${METATYPES[@]}" || fail "qmltyperegistrar failed."
printf 'module DsdNeo\ntypeinfo dsdneo.qmltypes\ndepends QtQuick\n' > "$MODULE_DIR/qmldir"

# The names the app registers and the names its headers describe are the same
# ones, or the check would pass QML the app cannot load.
REGISTERED=$(cat src/ui/qt/*.cpp | tr '\n' ' ' | grep -oE '"DsdNeo", *[0-9]+, *[0-9]+, *"[A-Za-z0-9_]+"' |
  sed -E 's/.*"([A-Za-z0-9_]+)"$/\1/' | sort -u)
DESCRIBED=$(grep -oE '"DsdNeo/[A-Za-z0-9_]+ ' "$MODULE_DIR/dsdneo.qmltypes" | sed -E 's/^"DsdNeo\/(.*) $/\1/' | sort -u)
if [[ "$REGISTERED" != "$DESCRIBED" ]]; then
  echo "qmllint: the DsdNeo types registered in src/ui/qt (<) are not those its headers name with QML_NAMED_ELEMENT (>):" >&2
  diff <(printf '%s\n' "$REGISTERED") <(printf '%s\n' "$DESCRIBED") >&2 || true
  exit 1
fi

# qmllint exits 0 on warnings without --max-warnings. unused-imports and
# multiline-strings only inform by default, which never counts, so both are
# raised. A developer's own settings file could turn any category off: ignored.
status=0
"$QMLLINT" --ignore-settings --max-warnings 0 --unqualified disable --unused-imports warning \
  --multiline-strings warning -I "$WORK_DIR/imports" "${FILES[@]}" || status=$?
if [[ $status -ne 0 ]]; then
  fail "failed (exit $status) on ${#FILES[@]} file(s)."
fi
echo "qmllint: ${#FILES[@]} file(s) clean."
