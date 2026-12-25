#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#
# tools/check_secret_redaction.sh knew printf-style calls with a numeric
# conversion in src/, include/ and apps/ only. A key or a password handed to
# logcat, Kotlin's Log and HostDiagnostics, Qt's message functions or the
# diagnostics log passed it. Each case is one source file in a throwaway tree;
# the values are made up.
set -euo pipefail

ROOT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)

# shellcheck source=tests/tools/missing_tool.sh
source "$(dirname -- "$0")/missing_tool.sh"
for tool in git rg python3; do
  if ! command -v "$tool" > /dev/null 2>&1; then
    missing_tool "$tool not available"
  fi
done

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

failures=0
# check VERDICT PATH < SOURCE: a tree with SOURCE in PATH passes, or is refused
# with PATH named.
check() {
  local verdict="$1" path="$2" repo="$WORK/repo" rc=0
  rm -rf "$repo"
  mkdir -p "$repo/tools" "$repo/src/ui/qt" "$repo/include" "$repo/apps" "$repo/android" "$repo/$(dirname -- "$path")"
  git -C "$repo" init -q
  cp "$ROOT_DIR/tools/check_secret_redaction.sh" "$repo/tools/"
  if [[ -f "$ROOT_DIR/tools/check_log_secrets.py" ]]; then
    cp "$ROOT_DIR/tools/check_log_secrets.py" "$repo/tools/"
  fi
  cat > "$repo/$path"
  (cd "$repo" && ./tools/check_secret_redaction.sh) > "$WORK/out" 2>&1 || rc=$?
  if [[ "$verdict" == pass && $rc -ne 0 ]]; then
    echo "FAIL: refused in $path:" >&2
    cat "$repo/$path" "$WORK/out" >&2
    failures=$((failures + 1))
  elif [[ "$verdict" == refuse ]] && { [[ $rc -ne 1 ]] || ! grep -qF "$path:" "$WORK/out"; }; then
    echo "FAIL: not refused in $path:" >&2
    cat "$repo/$path" "$WORK/out" >&2
    failures=$((failures + 1))
  fi
}
kt=android/package/src/Demo.kt

# printf-style calls, in every tree.
for path in src/core/demo.c include/demo.h apps/demo/demo.c android/demo.cpp; do
  check refuse "$path" <<< 'DSD_FPRINTF(stderr, "Key: %010llX", state->K);'
  check refuse "$path" <<< 'dsd_secret_format_hex(text, sizeof text, 1, value, 10U, 1);'
  check pass "$path" <<< 'DSD_FPRINTF(stderr, "ALG ID: %02X; KEY ID: %04X", algid, kid);'
done

# logcat.
check refuse android/demo.cpp <<< '__android_log_print(ANDROID_LOG_INFO, kLogTag, "using %s", rc4_key);'
check refuse android/demo.cpp <<< '__android_log_write(ANDROID_LOG_INFO, kLogTag, password.c_str());'
check refuse android/demo.cpp << 'EOF_CASE'
__android_log_print(ANDROID_LOG_INFO, kLogTag,
                    "sign-in for %s with %s",
                    user,
                    savedPassword);
EOF_CASE
check pass android/demo.cpp <<< '__android_log_print(ANDROID_LOG_INFO, kLogTag, "KEY ID %04X ALG %02X", kid, algid);'
check pass android/demo.cpp <<< '__android_log_print(ANDROID_LOG_INFO, kLogTag, "stop requested"); use(password);'
check pass android/third_party/libusb/demo.c <<< '__android_log_write(ANDROID_LOG_INFO, "usb", key);'

# Kotlin: Log, HostDiagnostics, the native entry point and the wrappers.
check refuse "$kt" << 'EOF_CASE'
Log.i(TAG, "signed in with $password")
EOF_CASE
check refuse "$kt" << 'EOF_CASE'
Log.w(TAG, "signed in with ${vault.password.trim()}", e)
EOF_CASE
check refuse "$kt" <<< 'Log.d(TAG, "key: " + text)'
check refuse "$kt" << 'EOF_CASE'
Log.e(TAG, "password=$text")
EOF_CASE
check refuse "$kt" << 'EOF_CASE'
HostDiagnostics.submit("start: ${describe(encryptionKey)}")
EOF_CASE
check refuse "$kt" << 'EOF_CASE'
DsdNative.nativeHostDiagnostic("start: $apiToken")
EOF_CASE
check refuse "$kt" <<< 'println(passphrase)'
check refuse "$kt" << 'EOF_CASE'
HostDiagnostics.submit(
    if (ok) "stored"
    else "refused: ${"for ${user(password)}"}"
)
EOF_CASE
check pass "$kt" << 'EOF_CASE'
Log.i(TAG, "encrypted, key ID $keyId, ALG $algId")
EOF_CASE
check pass "$kt" << 'EOF_CASE'
Log.i(TAG, "saved password ${if (hasPassword) "stored" else "none"}")
EOF_CASE
check pass "$kt" <<< 'HostDiagnostics.submit("saved sign-in: password removed")'
check pass "$kt" << 'EOF_CASE'
Log.i(TAG, "ready") // never logs $password
EOF_CASE
check pass "$kt" << 'EOF_CASE'
Log.w(TAG, "media key ${event.keyCode} ignored"); store(password)
EOF_CASE
check pass "$kt" << 'EOF_CASE'
Log.i(TAG, "a literal \$password")
EOF_CASE

# Qt's message functions and streams, and the diagnostics log.
qt=src/ui/qt/demo.cpp
check refuse "$qt" <<< 'qWarning("sign-in failed for %s", qUtf8Printable(password));'
check refuse "$qt" <<< 'qInfo("key %s", text);'
check refuse "$qt" <<< 'qDebug() << "profile" << profile.keystream;'
check refuse "$qt" <<< 'qCritical().noquote() << m_apiKey;'
check refuse "$qt" <<< 'qCWarning(lcImport) << "refused" << secret;'
check refuse "$qt" <<< 'std::cerr << password << std::endl;'
check refuse "$qt" <<< 'DiagnosticsLog::submitHostDiagnostic(QStringLiteral("start %1").arg(desKey));'
check refuse "$qt" <<< 'DiagnosticsLog::instance().submit(source, level, password);'
check refuse "$qt" <<< 'm_host->hostDiagnostic(QStringLiteral("password: %1").arg(text));'
check refuse "$qt" <<< 'LOG_WARN("Profile not saved: %s\n", qUtf8Printable(entry.key));'
check refuse "$qt" <<< 'qInfo("key: %s keystream: %s", dsd_secret_format_hex(buf, sizeof buf, show, key, n), text);'
check refuse "$qt" <<< 'qInfo("value: %s; key: %s", dsd_secret_format_hex(buf, sizeof buf, show, previous, n), text);'
check pass "$qt" <<< 'qInfo("value: %*d; key: %s", 4, 7, dsd_secret_format_hex(buf, sizeof buf, show, previous, n));'
check pass "$qt" <<< 'qInfo("100%% done, key: %s", dsd_secret_format_hex(buf, sizeof buf, show, previous, n));'
check pass "$qt" <<< 'qInfo("key: %s keystream: %s", dsd_secret_format_hex(a, 9, show, x, n), dsd_secret_format_hex(b, 9, show, y, n));'
check refuse "$qt" <<< 'qDebug() << "key: " << text << " status: " << status;'
check refuse "$qt" <<< 'qInfo() << "keys:" << first << dsd_secret_format_hex(a, 9, show, x, n);'
check refuse "$qt" <<< 'qInfo() << QStringLiteral("keys:") << first << dsd_secret_format_hex(a, 9, show, x, n);'
check pass "$qt" <<< 'qInfo() << QStringLiteral("keys:") << dsd_secret_format_hex(a, 9, show, x, n) << first;'
check refuse "$qt" <<< 'qInfo("api_key: %s", text);'
check refuse "$qt" <<< 'qInfo("apiKey: %s", text);'
check pass "$qt" <<< 'qInfo("monkey: %s", text);'
check pass "$qt" <<< 'qInfo() << "keys:" << dsd_secret_format_hex(a, 9, show, x << 2, n) << first;'
check pass "$qt" <<< 'qDebug() << "key: " << dsd_secret_format_hex(a, 9, show, x, n) << " status: " << status;'
check refuse "$qt" <<< 'qDebug() << "status: " << dsd_secret_format_hex(a, 9, show, x, n) << " key: " << text;'
check refuse "$qt" <<< 'note(QStringLiteral("%1 key: %2").arg(dsd_secret_format_hex(a, 9, show, x, n)).arg(text)); hostDiagnostic(QStringLiteral("%1 key: %2").arg(dsd_secret_format_hex(a, 9, show, x, n)).arg(text));'
check pass "$qt" <<< 'hostDiagnostic(QStringLiteral("key: %1").arg(dsd_secret_format_hex(a, 9, show, x, n)));'
check refuse "$qt" <<< 'qInfo("bits %" PRIx64 " key: " "%s", bits, text);'
check pass "$qt" <<< 'qInfo("bits %" PRIx64 " key: " "%s", bits, dsd_secret_format_hex(a, 9, show, x, n));'
check refuse "$kt" <<< 'Log.d(TAG, "key: " + text + " ok")'
check pass "$qt" <<< 'LOG_WARN("Profile %s: key ID %s\n", name, qUtf8Printable(entry.keyId));'
check pass "$qt" <<< 'qWarning("the key file could not be read (%d keys expected)", keyCount);'
check pass "$qt" <<< 'qDebug() << "kid" << kid << "algid" << algid; m_key = key;'
check pass "$qt" <<< 'qInfo("ready"); /* qInfo("%s", password) */ const int n = 1'\''000; store(password);'
check pass "$qt" <<< 'm_bridge->submit(command, key);'

# A search that fails is an error, not a clean tree.
rm -rf "$WORK/repo/include"
if (cd "$WORK/repo" && ./tools/check_secret_redaction.sh) > /dev/null 2>&1; then
  echo "FAIL: a missing source directory passed" >&2
  failures=$((failures + 1))
fi

if [[ $failures -ne 0 ]]; then
  echo "TOOLS_CHECK_SECRET_REDACTION: $failures failure(s)" >&2
  exit 1
fi
echo "TOOLS_CHECK_SECRET_REDACTION: OK"
