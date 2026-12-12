#!/usr/bin/env bash
# Builds the BridgePlay menu-bar app (build/app/BridgePlayMenu.app) and runs its parser tests.
# Needs only the Xcode Command Line Tools (swiftc); it talks to bpds-daemon over its control socket.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/app/Sources"
OUT="$ROOT/build/app"
APP="$OUT/BridgePlayMenu.app"
mkdir -p "$OUT"

if ! command -v swiftc >/dev/null 2>&1; then
    echo "Error: swiftc not found. Run: xcode-select --install" >&2
    exit 1
fi

echo "==> Building parser tests..."
swiftc -O "$SRC/DaemonStatus.swift" "$SRC/DaemonClient.swift" "$ROOT/app/Tests/main.swift" -o "$OUT/test_app"
"$OUT/test_app"

echo "==> Building BridgePlayMenu.app..."
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
swiftc -O -parse-as-library \
    "$SRC/DaemonStatus.swift" "$SRC/DaemonClient.swift" "$SRC/AppModel.swift" "$SRC/BridgePlayMenuApp.swift" \
    -o "$APP/Contents/MacOS/BridgePlayMenu"
cp "$ROOT/app/Info.plist" "$APP/Contents/Info.plist"
codesign --force --sign - "$APP" >/dev/null 2>&1 || echo "warning: ad-hoc codesign failed (app may still run locally)"

echo "==> Built: $APP"
echo "    Run:   open \"$APP\""
