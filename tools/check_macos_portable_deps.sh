#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

# Usage: tools/check_macos_portable_deps.sh [stage-dir] [deployment-target] [qt-kit]
# With a deployment target (the triplet's VCPKG_OSX_DEPLOYMENT_TARGET), every
# staged Mach-O file must be built for exactly that macOS: one built for a newer
# macOS would stop the DMG from loading on the oldest one it claims to support.
# With the Qt kit as well, DSD-neo.app has to be there: Qt's own files in it are
# for the kit's macOS, everything else for the deployment target, and the app
# asks for the newer of the two. The app is also checked for what it is to be
# without: a library or a path outside itself, since it can be moved alone.
#
# The bundled terminal database is read with the infocmp that DSD_MACOS_INFOCMP
# names, or infocmp on PATH. Name the one built with the bundled ncurses
# (vcpkg's tools/ncurses/bin/infocmp): macOS's own is older and may not read
# the entries a newer tic writes.
stage=${1:-dist/dsd-neo-macos}
deployment_target=${2:-}
qt_kit=${3:-}
exe="$stage/bin/dsd-neo"
lib_dir="$stage/lib"
manifest="$stage/dylibs-manifest.txt"
launcher="$stage/dsd-neo.sh"
terminfo_dir="$stage/share/terminfo"
app="$stage/DSD-neo.app"

find_otool() {
  if command -v otool > /dev/null 2>&1; then
    command -v otool
    return 0
  fi
  if command -v llvm-otool > /dev/null 2>&1; then
    command -v llvm-otool
    return 0
  fi
  return 1
}

otool_bin=$(find_otool) || {
  echo "otool or llvm-otool is required for macOS portable dependency checks." >&2
  exit 2
}

infocmp_bin=${DSD_MACOS_INFOCMP:-$(command -v infocmp || true)}
if [[ -z "$infocmp_bin" ]]; then
  echo "infocmp is required for macOS portable terminal database checks; set DSD_MACOS_INFOCMP." >&2
  exit 2
fi

if [[ ! -f "$exe" ]]; then
  echo "macOS portable executable not found: $exe" >&2
  exit 2
fi
if [[ ! -d "$lib_dir" ]]; then
  echo "macOS portable library directory not found: $lib_dir" >&2
  exit 2
fi

# What otool says of each file is read once, kept here, and used only when it is of a Mach-O file: a loop over a
# program's output does not see the program fail, and would take the file for one that loads nothing from anywhere.
# llvm-otool even ends with success on a file that is none.
listings=$(mktemp -d)
trap 'rm -rf "$listings"' EXIT
listing_of() {
  printf '%s/%s\n' "$listings" "$(printf '%s' "$1" | cksum | tr ' ' '-')"
}

readable() {
  local kept
  kept=$(listing_of "$1")
  [[ -f "$kept.ok" ]] && return 0
  "$otool_bin" -L "$1" > "$kept.libraries" && "$otool_bin" -l "$1" > "$kept.commands" &&
    grep -q '^Load command ' "$kept.commands" && : > "$kept.ok"
}

list_deps() {
  sed -n -e '1d' -e 's/^[[:space:]]*//' -e 's/ (compatibility version .*)$//p' "$(listing_of "$1").libraries"
}

# The oldest macOS a Mach-O file runs on: LC_BUILD_VERSION's minos, or the
# version of an older LC_VERSION_MIN_MACOSX.
min_os() {
  awk '
    /cmd LC_BUILD_VERSION/ { build = 1; legacy = 0; next }
    /cmd LC_VERSION_MIN_MACOSX/ { legacy = 1; build = 0; next }
    /cmd / { build = 0; legacy = 0 }
    !found && build && /^[[:space:]]*minos / { print $2; found = 1 }
    !found && legacy && /^[[:space:]]*version / { print $2; found = 1 }
  ' "$(listing_of "$1").commands"
}

list_rpaths() {
  awk '
    /cmd LC_RPATH/ { in_rpath = 1; next }
    in_rpath && /^[[:space:]]*path / { sub(/^[[:space:]]*path /, ""); sub(/ \(offset [0-9]+\)$/, ""); print; in_rpath = 0 }
  ' "$(listing_of "$1").commands"
}

# The folder a path of a load command in the app's file names, links and ../ resolved: nothing when it is not in the app.
app_folder() {
  local file=$1
  local path=$2
  local folder
  case "$path" in
    @loader_path | @loader_path/*) path="$(dirname "$file")${path#@loader_path}" ;;
    @executable_path | @executable_path/*) path="$app/Contents/MacOS${path#@executable_path}" ;;
    *) return 0 ;;
  esac
  folder=$(CDPATH='' cd -P -- "$path" 2> /dev/null && pwd) || return 0
  case "$folder/" in
    "$app_real"/*) printf '%s\n' "$folder" ;;
  esac
}

# Whether the app has a library that its file loads, by @rpath from the file's own paths or those of the program.
app_has() {
  local file=$1
  local dep=$2
  local name=${dep##*/}
  local owner rpath folder
  if [[ "$dep" != @rpath/* ]]; then
    folder=$(app_folder "$file" "$(dirname "$dep")")
    [[ -n "$folder" && -f "$folder/$name" ]]
    return
  fi
  for owner in "$file" "$app/Contents/MacOS/dsd-neo-gui"; do
    readable "$owner" || continue
    while IFS= read -r rpath; do
      folder=$(app_folder "$owner" "$(dirname "${rpath%/}/${dep#@rpath/}")")
      if [[ -n "$folder" && -f "$folder/$name" ]]; then
        return 0
      fi
    done < <(list_rpaths "$owner")
  done
  return 1
}

# Whether macOS version $1 is newer than $2.
newer() {
  awk -v a="$1" -v b="$2" 'BEGIN {
    split(a, x, "."); split(b, y, ".")
    for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) exit !(x[i] + 0 > y[i] + 0)
    exit 1
  }'
}

resolve_rpath_dep() {
  local file=$1
  local dep=$2
  local suffix=${dep#@rpath/}
  local loader_dir
  local rpath
  local resolved
  local candidate

  loader_dir=$(dirname "$file")
  while IFS= read -r rpath; do
    case "$rpath" in
      @loader_path)
        resolved=$loader_dir
        ;;
      @loader_path/*)
        resolved="$loader_dir/${rpath#@loader_path/}"
        ;;
      @executable_path)
        resolved="$stage/bin"
        ;;
      @executable_path/*)
        resolved="$stage/bin/${rpath#@executable_path/}"
        ;;
      *)
        resolved=$rpath
        ;;
    esac
    candidate="$resolved/$suffix"
    if [[ -f "$candidate" ]]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done < <(list_rpaths "$file")

  return 1
}

resolve_token_path() {
  local file=$1
  local dep=$2
  local rel

  case "$dep" in
    @loader_path/*)
      rel=${dep#@loader_path/}
      printf '%s/%s\n' "$(dirname "$file")" "$rel"
      ;;
    @executable_path/*)
      rel=${dep#@executable_path/}
      printf '%s/%s\n' "$stage/bin" "$rel"
      ;;
    *)
      return 1
      ;;
  esac
}

is_system_dep() {
  case "$1" in
    /usr/lib/* | /System/*) return 0 ;;
    *) return 1 ;;
  esac
}

errors=0
report_error() {
  echo "ERROR: $*" >&2
  errors=$((errors + 1))
}

verify_code_signature() {
  local file=$1
  local rel=$2

  case "$(uname -s)" in
    Darwin)
      if ! command -v codesign > /dev/null 2>&1; then
        echo "codesign is required for macOS portable signature checks." >&2
        exit 2
      fi
      if ! codesign --verify --strict --verbose=2 "$file" > /dev/null 2>&1; then
        report_error "$rel has an invalid code signature"
      fi
      ;;
  esac
}

macho_files=("$exe")
while IFS= read -r -d '' lib; do
  macho_files+=("$lib")
done < <(find "$lib_dir" -maxdepth 1 -type f -name '*.dylib' -print0)

for file in "${macho_files[@]}"; do
  rel=${file#"$stage"/}
  if ! readable "$file"; then
    report_error "$rel cannot be read by otool"
    continue
  fi
  verify_code_signature "$file" "$rel"

  if [[ -n "$deployment_target" ]]; then
    built_for=$(min_os "$file")
    if [[ "$built_for" != "$deployment_target" ]]; then
      report_error "$rel is built for macOS ${built_for:-<unknown>}, not the deployment target $deployment_target"
    fi
  fi

  while IFS= read -r rpath; do
    [[ -z "$rpath" ]] && continue
    case "$rpath" in
      /*) report_error "$rel has non-portable LC_RPATH: $rpath" ;;
    esac
  done < <(list_rpaths "$file")

  while IFS= read -r dep; do
    [[ -z "$dep" ]] && continue
    if is_system_dep "$dep"; then
      continue
    fi

    case "$dep" in
      @rpath/*)
        base=${dep##*/}
        if [[ "$file" == "$lib_dir/"* && "$base" == "$(basename "$file")" ]]; then
          continue
        fi
        if [[ ! -f "$lib_dir/$base" ]]; then
          report_error "$rel loads $dep but $lib_dir/$base is missing"
        elif ! resolve_rpath_dep "$file" "$dep" > /dev/null; then
          report_error "$rel loads $dep but no LC_RPATH resolves it to the staged lib directory"
        fi
        ;;
      @loader_path/* | @executable_path/*)
        resolved=$(resolve_token_path "$file" "$dep")
        if [[ ! -f "$resolved" ]]; then
          report_error "$rel loads $dep but $resolved is missing"
        fi
        ;;
      /*)
        report_error "$rel has non-system absolute dependency: $dep"
        ;;
      *)
        report_error "$rel has unsupported dependency path: $dep"
        ;;
    esac
  done < <(list_deps "$file")
done

check_app_file() {
  local file=$1
  local target=$2
  local rel=${file#"$stage"/}
  local built_for rpath dep
  if ! readable "$file"; then
    report_error "$rel cannot be read by otool"
    return
  fi
  verify_code_signature "$file" "$rel"
  built_for=$(min_os "$file")
  if [[ -n "$target" && "$built_for" != "$target" ]]; then
    report_error "$rel is built for macOS ${built_for:-<unknown>}, not $target"
  fi
  while IFS= read -r rpath; do
    if [[ -z "$(app_folder "$file" "$rpath")" ]]; then
      report_error "$rel has an LC_RPATH that leads out of the app: $rpath"
    fi
  done < <(list_rpaths "$file")
  while IFS= read -r dep; do
    if ! is_system_dep "$dep" && ! app_has "$file" "$dep"; then
      report_error "$rel loads $dep, which is not in the app"
    fi
  done < <(list_deps "$file")
}

if [[ -n "$qt_kit" && ! -d "$app" ]]; then
  report_error "missing the desktop window: $app"
elif [[ -d "$app" ]]; then
  if [[ -n "$deployment_target" && -z "$qt_kit" ]]; then
    echo "DSD-neo.app cannot be checked for its macOS without the Qt kit its Qt comes from." >&2
    exit 2
  fi
  app_real=$(cd -P "$app" && pwd)
  qt_target=""
  if [[ -n "$qt_kit" ]]; then
    core="$qt_kit/lib/QtCore.framework/Versions/A/QtCore"
    readable "$core" && qt_target=$(min_os "$core")
    if [[ -z "$qt_target" ]]; then
      echo "The Qt kit $qt_kit does not say what macOS it is for." >&2
      exit 2
    fi
    oldest=$deployment_target
    if newer "$qt_target" "$oldest"; then
      oldest=$qt_target
    fi
    stated=$(sed -n '/<key>LSMinimumSystemVersion<\/key>/{n;s/.*<string>\(.*\)<\/string>.*/\1/p;}' "$app/Contents/Info.plist")
    if [[ "$stated" != "$oldest" ]]; then
      report_error "DSD-neo.app says it runs on macOS ${stated:-<nothing>}, but its files need $oldest"
    fi
  fi
  check_app_file "$app/Contents/MacOS/dsd-neo-gui" "$deployment_target"
  while IFS= read -r file; do
    check_app_file "$file" "$deployment_target"
  done < <(find "$app/Contents/Frameworks" -maxdepth 1 -type f -name '*.dylib')
  for framework in "$app"/Contents/Frameworks/*.framework; do
    check_app_file "$framework/Versions/A/$(basename "$framework" .framework)" "$qt_target"
  done
  while IFS= read -r file; do
    check_app_file "$file" "$qt_target"
  done < <(find "$app/Contents/PlugIns" -type f -name '*.dylib')
  while IFS= read -r file; do
    report_error "${file#"$stage"/} is a library inside a framework, which Qt's do not have"
  done < <(find "$app/Contents/Frameworks" -mindepth 2 -type f -name '*.dylib')
  if [[ "$(uname -s)" == Darwin ]] && ! codesign --verify --deep --strict --verbose=2 "$app" > /dev/null 2>&1; then
    report_error "DSD-neo.app has an invalid code signature"
  fi
  if [[ ! -x "$stage/bin/dsd-neo-gui" ]]; then
    report_error "bin/dsd-neo-gui, by which dsd-neo starts the window, is missing"
  fi
fi

if [[ -f "$manifest" ]]; then
  manifest_expected="$listings/expected"
  manifest_actual="$listings/actual"
  sort -f "$manifest" > "$manifest_expected"
  find "$lib_dir" -maxdepth 1 -type f -name '*.dylib' -exec basename {} \; | sort -f > "$manifest_actual"
  if ! diff -u "$manifest_expected" "$manifest_actual" >&2; then
    report_error "dylibs-manifest.txt does not match staged lib directory"
  fi
else
  report_error "missing dylibs manifest: $manifest"
fi

# infocmp -A reads <dir>/<first letter in hex>/<name> and nothing else, so an
# entry the bundle lacks cannot be found in TERMINFO_DIRS or macOS's database,
# and a file that holds no entry fails. The launcher keeps macOS's database as
# its fallback; this check does not.
if [[ ! -d "$terminfo_dir" ]]; then
  report_error "missing bundled terminfo directory: $terminfo_dir"
else
  for term in xterm-256color tmux-256color; do
    if ! "$infocmp_bin" -A "$terminfo_dir" "$term" > /dev/null; then
      report_error "bundled terminfo database has no readable $term entry"
    fi
  done
fi

if [[ ! -f "$launcher" ]]; then
  report_error "missing macOS launcher: $launcher"
elif ! grep -q 'TERMINFO_DIRS=.*/share/terminfo' "$launcher"; then
  report_error "macOS launcher does not add bundled terminfo to TERMINFO_DIRS"
fi

if ((errors > 0)); then
  echo "macOS portable dependency check failed with $errors issue(s)." >&2
  exit 1
fi

echo "macOS portable dependency check passed: $stage"
