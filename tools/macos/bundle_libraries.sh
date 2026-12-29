#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Copy the libraries a program of the macOS package loads into a folder beside it, those they load in their turn
# included, and make the program and the libraries find each other there: every library is @rpath/<name>, and no path of
# the build machine is left. Only libraries from the folders named are taken, never one from the runner image.
#
# --leave-qt leaves Qt's frameworks to macdeployqt.
set -euo pipefail

usage="Usage: tools/macos/bundle_libraries.sh [--leave-qt] <program> <library folder> <rpath> <source folder>..."
leave_qt=0
if [[ "${1:-}" == --leave-qt ]]; then
  leave_qt=1
  shift
fi
if [[ $# -lt 4 ]]; then
  echo "$usage" >&2
  exit 2
fi
program=$1
libraries=$2
program_rpath=$3
shift 3
sources=("$@")
program_dir=$(cd "$(dirname "$program")" && pwd)
mkdir -p "$libraries"

list_rpaths() {
  otool -l "$1" | awk '
    /cmd LC_RPATH/ { in_rpath = 1; next }
    in_rpath && /^[[:space:]]*path / { sub(/^[[:space:]]*path /, ""); sub(/ \(offset [0-9]+\)$/, ""); print; in_rpath = 0 }
  '
}

list_deps() {
  # A path of the build machine can have spaces.
  otool -L "$1" | sed -n -e '1d' -e 's/^[[:space:]]*//' -e 's/ (compatibility version .*)$//p'
}

# What a program loads that is neither macOS's nor, with --leave-qt, Qt's.
bundled_deps() {
  local dep
  while IFS= read -r dep; do
    case "$dep" in
      /usr/lib/* | /System/*) continue ;;
      */Qt*.framework/*) [[ "$leave_qt" -eq 1 ]] && continue ;;
    esac
    printf '%s\n' "$dep"
  done < <(list_deps "$1")
}

resolve_rpath_dep() {
  local file=$1
  local suffix=${2#@rpath/}
  local loader_dir rpath folder
  loader_dir=$(cd "$(dirname "$file")" && pwd)
  while IFS= read -r rpath; do
    case "$rpath" in
      @loader_path) folder=$loader_dir ;;
      @loader_path/*) folder="$loader_dir/${rpath#@loader_path/}" ;;
      @executable_path) folder=$program_dir ;;
      @executable_path/*) folder="$program_dir/${rpath#@executable_path/}" ;;
      *) folder=$rpath ;;
    esac
    if [[ -f "$folder/$suffix" ]]; then
      printf '%s\n' "$folder/$suffix"
      return 0
    fi
  done < <(list_rpaths "$file")

  # A vcpkg dylib loads its neighbours through @loader_path, which for the copy is the library folder, where they may
  # not be yet: look in the trees the build linked against.
  for folder in "${sources[@]}"; do
    if [[ -f "$folder/$suffix" ]]; then
      printf '%s\n' "$folder/$suffix"
      return 0
    fi
  done
  return 1
}

resolve_dep() {
  local file=$1
  local dep=$2
  local path
  case "$dep" in
    @rpath/*)
      resolve_rpath_dep "$file" "$dep"
      return
      ;;
    @loader_path/*) path="$(cd "$(dirname "$file")" && pwd)/${dep#@loader_path/}" ;;
    @executable_path/*) path="$program_dir/${dep#@executable_path/}" ;;
    *) path=$dep ;;
  esac
  [[ -f "$path" ]] && printf '%s\n' "$path"
}

# Copy what a file loads and the folder lacks.
collect_deps() {
  local file=$1
  local dep name resolved folder allowed
  # Read once to see that it can be: a failure in the loop's input would pass for a file that loads nothing.
  otool -L "$file" > /dev/null
  otool -l "$file" > /dev/null
  while IFS= read -r dep; do
    name=$(basename "$dep")
    [[ -f "$libraries/$name" ]] && continue
    if ! resolved=$(resolve_dep "$file" "$dep"); then
      echo "ERROR: cannot resolve $dep, which $file loads" >&2
      exit 1
    fi
    allowed=0
    for folder in "${sources[@]}"; do
      case "$resolved" in
        "$folder"/*) allowed=1 ;;
      esac
    done
    if [[ "$allowed" -eq 0 ]]; then
      echo "ERROR: $file loads $resolved, outside ${sources[*]}" >&2
      exit 1
    fi
    cp -f "$resolved" "$libraries/$name"
  done < <(bundled_deps "$file")
}

count_libraries() {
  find "$libraries" -mindepth 1 -maxdepth 1 -type f -name '*.dylib' | wc -l
}

collect_deps "$program"
# What a copied library loads in its turn, until a round copies nothing.
before=-1
while [[ "$before" -ne "$(count_libraries)" ]]; do
  before=$(count_libraries)
  for library in "$libraries"/*.dylib; do
    [[ -f "$library" ]] || continue
    collect_deps "$library"
  done
done

add_rpath() {
  if ! grep -Fxq -- "$2" < <(list_rpaths "$1"); then
    install_name_tool -add_rpath "$2" "$1"
  fi
}

# Load what the folder has as @rpath/<name>, and look for it nowhere on the build machine.
rewire() {
  local file=$1
  local dep name rpath
  while IFS= read -r dep; do
    name=$(basename "$dep")
    if [[ -f "$libraries/$name" && "$dep" != "@rpath/$name" ]]; then
      install_name_tool -change "$dep" "@rpath/$name" "$file"
    fi
  done < <(bundled_deps "$file")
  while IFS= read -r rpath; do
    case "$rpath" in
      /*) install_name_tool -delete_rpath "$rpath" "$file" ;;
    esac
  done < <(list_rpaths "$file")
}

add_rpath "$program" "$program_rpath"
rewire "$program"
for library in "$libraries"/*.dylib; do
  [[ -f "$library" ]] || continue
  install_name_tool -id "@rpath/$(basename "$library")" "$library"
  add_rpath "$library" "@loader_path"
  rewire "$library"
done
