#!/usr/bin/env bash
# Builds the two allocator tests for ARM64 Android and runs them on a connected phone over adb.
# They run as plain executables in /data/local/tmp and do not touch the installed game.
#
#   fork/tests/run_device_tests.sh [adb serial]
#
# The NDK and adb are looked up in the SDK the Windows builder downloads, then in the standard
# Android SDK folder. Set NDK to use another NDK; adb on PATH is preferred when present.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
serial="${1:-}"
local_data="${LOCALAPPDATA:-$HOME/AppData/Local}"
sdk="$local_data/NewVegasBuilder/android-sdk"
[ -d "$sdk/ndk/27.2.12479018" ] || sdk="$local_data/Android/Sdk"
command -v adb >/dev/null || PATH="$sdk/platform-tools:$PATH"
adb=(adb); [ -n "$serial" ] && adb=(adb -s "$serial")
ndk="${NDK:-$sdk/ndk/27.2.12479018}"
host_tag=windows-x86_64; clang_exe=clang.exe
case "$(uname -s)" in Linux*) host_tag=linux-x86_64; clang_exe=clang ;; Darwin*) host_tag=darwin-x86_64; clang_exe=clang ;; esac
cc="$ndk/toolchains/llvm/prebuilt/$host_tag/bin/$clang_exe"
[ -x "$cc" ] || { echo "NDK compiler not found at $cc (set NDK)"; exit 2; }
out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
native() { if command -v cygpath >/dev/null; then cygpath -w "$1"; else printf '%s' "$1"; fi; }
flags=(--target=aarch64-linux-android29 -std=c11 -O2 -Wall -Wno-unused-function -Wno-unused-variable
       -DRT_FIXED_MEM -fno-emulated-tls -I "$(native "$repo/recomp")" -I "$(native "$repo/recomp/host")")

cd "$repo"
"$cc" "${flags[@]}" "$(native "$repo/fork/tests/gheap_test.c")" recomp/host/gheap.c -llog -o "$(native "$out/gheap_test")"
"$cc" "${flags[@]}" "$(native "$repo/fork/tests/ds_test.c")" recomp/host/com.c -llog -o "$(native "$out/ds_test")"

status=0
for test in gheap_test ds_test; do
    echo "== $test"
    if ! MSYS_NO_PATHCONV=1 "${adb[@]}" push "$(native "$out/$test")" "/data/local/tmp/$test" >/dev/null; then
        echo "could not copy $test to the phone (is it connected and authorized?)"; status=1; continue
    fi
    MSYS_NO_PATHCONV=1 "${adb[@]}" shell "chmod 755 /data/local/tmp/$test && /data/local/tmp/$test 2>/dev/null; code=\$?; rm -f /data/local/tmp/$test; exit \$code" || status=1
done
[ "$status" = 0 ] && echo "All device tests passed." || echo "A device test FAILED."
exit "$status"
