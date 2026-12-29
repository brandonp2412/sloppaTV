#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
avd="${SLOPPATV_TV_AVD:-sloppatv_screenshot_api36_x64}"
port="${SLOPPATV_TV_PORT:-5572}"
adb_port="${SLOPPATV_ADB_PORT:-5041}"
export ADB_SERVER_SOCKET="tcp:localhost:$adb_port"
export ANDROID_ADB_SERVER_PORT="$adb_port"
adb_port="${SLOPPATV_ADB_PORT:-5041}"
export ADB_SERVER_SOCKET="tcp:localhost:$adb_port"
export ANDROID_ADB_SERVER_PORT="$adb_port"
export ANDROID_SERIAL="emulator-$port"
if [[ -n "$(ss -H -ltn "sport = :$adb_port")" ]]; then
    echo "Private ADB port $adb_port is already in use" >&2
    exit 1
fi
adb start-server
if [[ -n "$(ss -H -ltn "sport = :$adb_port")" ]]; then
    echo "Private ADB port $adb_port is already in use" >&2
    exit 1
fi
adb start-server
export SLOPPATV_SCREENSHOT_TARGET=android-tv-emulator
: "${SLOPPATV_APK:?Set SLOPPATV_APK to a built x86_64 APK}"
log="$(mktemp -t sloppatv-emulator.XXXXXX)"
emulator -avd "$avd" -port "$port" -read-only -no-window -no-snapshot -no-audio -no-boot-anim \
    -gpu swiftshader -feature -WiFiPacketStream,-Uwb >"$log" 2>&1 &
pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    adb kill-server >/dev/null 2>&1 || true
    adb kill-server >/dev/null 2>&1 || true
    echo "Emulator log: $log"
}
trap cleanup EXIT
for _ in {1..90}; do
    kill -0 "$pid"
    if [[ "$(timeout 5 adb -s "$ANDROID_SERIAL" shell getprop sys.boot_completed 2>/dev/null || true)" == 1 ]]; then
        break
    fi
    sleep 1
done
test "$(timeout 5 adb -s "$ANDROID_SERIAL" shell getprop sys.boot_completed)" = 1
tools/ci_screenshots.sh
