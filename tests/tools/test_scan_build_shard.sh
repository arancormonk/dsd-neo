#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/scan_build.sh --shard I/N analyzes part of the build in each CI job (tools/lib/scan_build_shard_launcher.sh).
# With stand-ins for scan-build's compiler wrappers and the compilers, this checks that every unit is analyzed by
# exactly one shard, that the other shards compile it with unchanged arguments, that failures come through, and that
# bad shard numbers stop the run.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
LAUNCHER=$ROOT_DIR/tools/lib/scan_build_shard_launcher.sh
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
failures=0

fail() {
  echo "FAIL: $*" >&2
  failures=$((failures + 1))
}

# Each stand-in logs its name and arguments, one command per line.
for tool in ccc-analyzer c++-analyzer real-cc real-cxx; do
  cat > "$WORK/$tool" << 'EOF'
#!/usr/bin/env bash
{
  printf '%s' "${0##*/}"
  printf ' [%s]' "$@"
  printf '\n'
} >> "$SHARD_TEST_LOG"
exit "${SHARD_TEST_STATUS:-0}"
EOF
  chmod +x "$WORK/$tool"
done
# Named without their folder, which may contain spaces.
export PATH=$WORK:$PATH SHARD_TEST_LOG=$WORK/log CCC_CC="real-cc --driver-flag" CCC_CXX="real-cxx"

launch() { # launch INDEX COUNT COMMAND...
  local index=$1 count=$2
  shift 2
  DSD_SCAN_SHARD_INDEX=$index DSD_SCAN_SHARD_COUNT=$count "$LAUNCHER" "$@"
}

units=60
for count in 1 3; do
  : > "$SHARD_TEST_LOG"
  for ((index = 1; index <= count; index++)); do
    for ((unit = 0; unit < units; unit++)); do
      launch "$index" "$count" "$WORK/ccc-analyzer" '-DTEXT="a b"' -o "CMakeFiles/t.dir/unit$unit.c.o" -c "unit$unit.c"
    done
  done
  analyzed=$(grep -c '^ccc-analyzer ' "$SHARD_TEST_LOG" || true)
  distinct=$(grep '^ccc-analyzer ' "$SHARD_TEST_LOG" | sort -u | wc -l)
  compiled=$(grep -c '^real-cc \[--driver-flag\] ' "$SHARD_TEST_LOG" || true)
  if ((analyzed != units || distinct != units)); then
    fail "$count shard(s) analyzed $analyzed units, $distinct of them distinct, instead of $units"
  fi
  if ((compiled != units * (count - 1))); then
    fail "$count shard(s) only compiled $compiled units instead of $((units * (count - 1)))"
  fi
  for ((unit = 0; unit < units; unit++)); do
    echo "[-DTEXT=\"a b\"] [-o] [CMakeFiles/t.dir/unit$unit.c.o] [-c] [unit$unit.c]"
  done | sort > "$WORK/expected"
  if ! sed -e 's/^ccc-analyzer //' -e 's/^real-cc \[--driver-flag\] //' "$SHARD_TEST_LOG" | sort -u |
    diff "$WORK/expected" - >&2; then
    fail "$count shard(s) changed a command's arguments"
  fi
done

# Every shard has a share: one that got nothing would leave the others as slow as before.
for index in 1 2 3; do
  : > "$SHARD_TEST_LOG"
  for ((unit = 0; unit < units; unit++)); do
    launch "$index" 3 "$WORK/ccc-analyzer" -o "CMakeFiles/t.dir/unit$unit.c.o" -c "unit$unit.c"
  done
  share=$(grep -c '^ccc-analyzer ' "$SHARD_TEST_LOG" || true)
  if ((share < units / 6)); then
    fail "shard $index of 3 analyzes only $share of $units units"
  fi
done

# C++ units use the C++ wrapper and compiler.
: > "$SHARD_TEST_LOG"
for index in 1 2; do
  launch "$index" 2 "$WORK/c++-analyzer" -o a.cpp.o -c a.cpp
done
if [[ $(cut -d' ' -f1 "$SHARD_TEST_LOG" | sort | tr '\n' ' ') != "c++-analyzer real-cxx " ]]; then
  fail "a C++ unit was not analyzed once and compiled once"
fi

# A command that names no object is analyzed by every shard, never by none.
: > "$SHARD_TEST_LOG"
for index in 1 2; do
  launch "$index" 2 "$WORK/ccc-analyzer" -c a.c
done
if [[ $(grep -c '^ccc-analyzer ' "$SHARD_TEST_LOG") != 2 ]]; then
  fail "a command without an object was not analyzed by every shard"
fi

for index in 1 2; do
  if SHARD_TEST_STATUS=7 launch "$index" 2 "$WORK/ccc-analyzer" -o a.c.o -c a.c; then
    fail "shard $index lost a failed compile"
  fi
done
if launch 1 2 "$WORK/real-cc" -o a.c.o -c a.c 2> /dev/null; then
  fail "a compiler that is not scan-build's wrapper was accepted: nothing would be analyzed"
fi

for compiler in "'real cc'" '"real-cc"' 'real\ cc'; do
  if CCC_CC=$compiler launch 1 2 "$WORK/ccc-analyzer" -o a.c.o -c a.c 2> /dev/null; then
    fail "a quoted compiler setting was accepted: $compiler"
  fi
done

# The option is checked before any tool is looked up.
for shard in 0/3 4/3 3 1/0 a/b 1/3x ""; do
  status=0
  "$ROOT_DIR/tools/scan_build.sh" --shard "$shard" > /dev/null 2>&1 || status=$?
  if ((status != 2)); then
    fail "--shard '$shard' exited $status instead of 2"
  fi
done

# A part that reused a tree would skip the units another part built.
for reuse in --reuse-build-dir --reuse-output-dir; do
  status=0
  "$ROOT_DIR/tools/scan_build.sh" --shard 1/3 "$reuse" > /dev/null 2>&1 || status=$?
  if ((status != 2)); then
    fail "--shard with $reuse exited $status instead of 2"
  fi
done

for option in --build-dir --output-dir; do
  status=0
  "$ROOT_DIR/tools/scan_build.sh" "$option" "" > /dev/null 2>&1 || status=$?
  if ((status != 2)); then
    fail "an empty $option exited $status instead of 2"
  fi
done

# The verdict of a whole part, with a stand-in scan-build in a tree of its own.
cat > "$WORK/scan-build" << 'EOF'
#!/usr/bin/env bash
case " $* " in
  *" --build "*) ;;
  *) exit 0 ;;
esac
while [[ "$1" != -o ]]; do shift; done
if [[ "$SHARD_TEST_VERDICT" == finding ]]; then
  mkdir -p "$2/run"
  echo '<!-- BUGFILE /src/project.c -->' > "$2/run/report-1.html"
fi
[[ "$SHARD_TEST_VERDICT" != broken ]]
EOF
chmod +x "$WORK/scan-build"
mkdir "$WORK/tree"
git -C "$WORK/tree" init -q
ln -s "$ROOT_DIR/tools" "$WORK/tree/tools"
for verdict in clean finding broken; do
  status=0
  (cd "$WORK/tree" && SHARD_TEST_VERDICT=$verdict tools/scan_build.sh --strict --shard 2/3) > "$WORK/out" 2>&1 || status=$?
  if [[ "$verdict" == clean && $status -ne 0 || "$verdict" != clean && $status -eq 0 ]]; then
    fail "a $verdict part exited $status"
    cat "$WORK/out" >&2
  fi
  if [[ ! -s "$WORK/tree/build/scan-build-part-2-of-3.out" ]]; then
    fail "a $verdict part left no log of its own"
  fi
done

# The log outlives the cleanup of a build tree that holds it.
(cd "$WORK/tree" && SHARD_TEST_VERDICT=clean tools/scan_build.sh --strict --shard 1/3 --build-dir build) > "$WORK/out" 2>&1 || true
if ! grep -q 'Shard: 1/3' "$WORK/tree/build/scan-build-part-1-of-3.out"; then
  fail "a part whose build tree is build/ lost its log"
fi

if ((failures > 0)); then
  exit 1
fi
echo "scan-build shards: OK"
