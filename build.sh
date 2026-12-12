#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="$ROOT/build"
mkdir -p "$OUT/macos" "$OUT/win64" "$OUT/tests"

# Prerequisite checks for first-time macOS builders
for tool in clang++ pkg-config x86_64-w64-mingw32-g++; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Error: missing required tool '$tool'." >&2
        echo "Install prerequisites on macOS via Homebrew:" >&2
        echo "  xcode-select --install" >&2
        echo "  brew install opus pkg-config mingw-w64" >&2
        exit 1
    fi
done
if ! pkg-config --exists opus; then
    echo "Error: libopus not found via pkg-config. Run: brew install opus pkg-config" >&2
    exit 1
fi

OPUS_CFLAGS="$(pkg-config --cflags opus)"
OPUS_LIBS="$(pkg-config --libs opus)"

echo "==> Building macOS bpds-daemon..."
clang++ -std=c++20 -O2 -Wall -Wextra -fobjc-arc \
    -I"$ROOT" $OPUS_CFLAGS \
    "$ROOT/daemon/config.mm" \
    "$ROOT/daemon/logger.mm" \
    "$ROOT/daemon/ds5_audio_engine.mm" \
    "$ROOT/daemon/ds5_usb_audio.mm" \
    "$ROOT/daemon/ds5_usb_hid.mm" \
    "$ROOT/daemon/ds5_usb_mic.mm" \
    "$ROOT/daemon/ds5_bt_transport.mm" \
    "$ROOT/daemon/ds5_device_manager.mm" \
    "$ROOT/daemon/ipc_server.mm" \
    "$ROOT/daemon/main.mm" \
    -framework CoreFoundation \
    -framework Foundation \
    -framework CoreAudio \
    -framework AudioToolbox \
    -framework IOKit \
    -framework IOBluetooth \
    $OPUS_LIBS \
    -o "$OUT/macos/bpds-daemon"

echo "==> Building macOS bpds CLI..."
clang++ -std=c++20 -O2 -Wall -Wextra -fobjc-arc \
    -I"$ROOT" \
    "$ROOT/cli/bpds_cli.mm" \
    -framework CoreFoundation \
    -framework Foundation \
    -framework IOKit \
    -framework IOBluetooth \
    -o "$OUT/macos/bpds"

echo "==> Building Win64 bpds_core.dll..."
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -shared \
    -I"$ROOT" \
    "$ROOT/win64/bpds_core.cpp" \
    "$ROOT/win64/bpds_core.def" \
    -static -static-libgcc -static-libstdc++ \
    -Wl,--enable-stdcall-fixup \
    -lws2_32 -lole32 -luuid -lsetupapi \
    -o "$OUT/win64/bpds_core.dll"

echo "==> Building Win64 hid.dll proxy..."
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -shared \
    -I"$ROOT" \
    "$ROOT/win64/hid_proxy.cpp" \
    "$ROOT/win64/hid.def" \
    -static -static-libgcc -static-libstdc++ \
    -Wl,--enable-stdcall-fixup \
    -o "$OUT/win64/hid.dll"

echo "==> Building Win64 mmdevapi.dll proxy..."
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -shared \
    -I"$ROOT" \
    "$ROOT/win64/mmdevapi_proxy.cpp" \
    "$ROOT/win64/mmdevapi.def" \
    -static -static-libgcc -static-libstdc++ \
    -Wl,--enable-stdcall-fixup \
    -lole32 -luuid \
    -o "$OUT/win64/mmdevapi.dll"

echo "==> Building unit tests..."
clang++ -std=c++20 -O2 -Wall -Wextra -I"$ROOT" \
    "$ROOT/tests/test_ds5_protocol.cpp" \
    -o "$OUT/tests/test_ds5_protocol"

clang++ -std=c++20 -O2 -Wall -Wextra -I"$ROOT" \
    "$ROOT/tests/test_mic_cmd.cpp" \
    -o "$OUT/tests/test_mic_cmd"

clang++ -std=c++20 -O2 -Wall -Wextra -I"$ROOT" $OPUS_CFLAGS \
    "$ROOT/tests/test_audio_resampler.cpp" \
    $OPUS_LIBS \
    -o "$OUT/tests/test_audio_resampler"

clang++ -std=c++20 -O2 -Wall -Wextra -fobjc-arc -I"$ROOT" $OPUS_CFLAGS \
    "$ROOT/tests/test_bt_async_probe.mm" \
    -framework CoreFoundation -framework Foundation -framework IOKit \
    $OPUS_LIBS \
    -o "$OUT/tests/test_bt_async_probe"

echo "==> Build complete:"
ls -lh "$OUT/macos/bpds-daemon" "$OUT/macos/bpds" "$OUT/win64/"*.dll
