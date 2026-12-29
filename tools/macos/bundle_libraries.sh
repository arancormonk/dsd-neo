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
sources=()
for folder in "$@"; do
  sources+=("$(realpath "$folder")")
done
# Which file each library in the folder is copied from: "<name> <file>", one per line.
taken=$(mktemp)
trap 'rm -f "$taken"' EXIT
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

# What a program loads that is neither macOS's nor, with --leave-qt, Qt's. Fails when otool does.
bundled_deps() {
  list_deps "$1" | while IFS= read -r dep; do
    case "$dep" in
      /usr/lib/* | /System/*) continue ;;
      */Qt*.framework/*) if [[ "$leave_qt" -eq 1 ]]; then continue; fi ;;
    esac
    printf '%s\n' "$dep"
  done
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

  # A program may name a library by @rpath and no folder: look in the trees the build linked against.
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

# The file the library of a name is copied from, if any.
taken_from() {
  local name file
  while read -r name file; do
    if [[ "$name" == "$1" ]]; then
      printf '%s\n' "$file"
    fi
  done < "$taken"
}

# Copy what a file loads and is not copied yet. The folder has one library of a name, so two files may not mean different
# ones by it.
collect_deps() {
  local file=$1
  local deps dep name resolved folder allowed known
  deps=$(bundled_deps "$file")
  while IFS= read -r dep; do
    [[ -n "$dep" ]] || continue
    name=$(basename "$dep")
    if ! resolved=$(resolve_dep "$file" "$dep"); then
      echo "ERROR: cannot resolve $dep, which $file loads" >&2
      exit 1
    fi
    resolved=$(realpath "$resolved") # a link can lead out of the folder it is in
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
    known=$(taken_from "$name")
    if [[ -z "$known" ]]; then
      cp -f "$resolved" "$libraries/$name"
      printf '%s %s\n' "$name" "$resolved" >> "$taken"
    elif [[ "$known" != "$resolved" ]]; then
      echo "ERROR: $file loads $resolved, but the $name here is $known" >&2
      exit 1
    fi
  done <<< "$deps"
}

collect_deps "$program"
# What each of these loads in its turn, those this adds included: asked of the file it was copied from, which finds its
# neighbours where it was built.
looked=0
while [[ "$looked" -lt "$(wc -l < "$taken")" ]]; do
  looked=$((looked + 1))
  read -r _ library < <(sed -n "${looked}p" "$taken")
  collect_deps "$library"
done

add_rpath() {
  local rpaths
  rpaths=$(list_rpaths "$1")
  if ! grep -Fxq -- "$2" <<< "$rpaths"; then
    install_name_tool -add_rpath "$2" "$1"
  fi
}

# Load what the folder has as @rpath/<name>, and look for it nowhere on the build machine.
rewire() {
  local file=$1
  local deps rpaths dep name rpath
  deps=$(bundled_deps "$file")
  rpaths=$(list_rpaths "$file")
  while IFS= read -r dep; do
    name=$(basename "$dep")
    if [[ -n "$dep" && -f "$libraries/$name" && "$dep" != "@rpath/$name" ]]; then
      install_name_tool -change "$dep" "@rpath/$name" "$file"
    fi
  done <<< "$deps"
  while IFS= read -r rpath; do
    case "$rpath" in
      /*) install_name_tool -delete_rpath "$rpath" "$file" ;;
    esac
  done <<< "$rpaths"
}

add_rpath "$program" "$program_rpath"
rewire "$program"
for library in "$libraries"/*.dylib; do
  [[ -f "$library" ]] || continue
  install_name_tool -id "@rpath/$(basename "$library")" "$library"
  add_rpath "$library" "@loader_path"
  rewire "$library"
done
