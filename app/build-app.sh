#!/usr/bin/env bash
# Builds the BridgePlay menu-bar app (build/app/BridgePlayMenu.app) and runs its parser tests.
# Needs only the Xcode Command Line Tools (swiftc); it talks to bpds-daemon over its control socket.
#
#   ./app/build-app.sh            build only
#   ./app/build-app.sh --install  also copy to ~/Applications/BridgePlay Menu.app (a stable path, which
#                                 "Start at Login" needs) and relaunch it if it was running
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
swiftc -O "$SRC/DaemonStatus.swift" "$SRC/DaemonClient.swift" "$SRC/LoginItem.swift" "$ROOT/app/Tests/main.swift" -o "$OUT/test_app"
"$OUT/test_app"

echo "==> Building BridgePlayMenu.app..."
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
swiftc -O -parse-as-library \
    "$SRC/DaemonStatus.swift" "$SRC/DaemonClient.swift" "$SRC/LoginItem.swift" "$SRC/AppModel.swift" "$SRC/BridgePlayMenuApp.swift" \
    -o "$APP/Contents/MacOS/BridgePlayMenu"
cp "$ROOT/app/Info.plist" "$APP/Contents/Info.plist"
codesign --force --sign - "$APP" >/dev/null 2>&1 || echo "warning: ad-hoc codesign failed (app may still run locally)"

echo "==> Built: $APP"
echo "    Run:   open \"$APP\""

if [ "${1:-}" = "--install" ]; then
    DEST="$HOME/Applications/BridgePlay Menu.app"
    mkdir -p "$HOME/Applications"
    WAS_RUNNING=0
    if pgrep -x BridgePlayMenu >/dev/null 2>&1; then
        WAS_RUNNING=1
        pkill -x BridgePlayMenu || true
        sleep 1
    fi
    rm -rf "$DEST"
    cp -R "$APP" "$DEST"
    codesign --force --sign - "$DEST" >/dev/null 2>&1 || echo "warning: ad-hoc codesign failed"
    echo "==> Installed: $DEST"
    if [ "$WAS_RUNNING" = "1" ]; then
        open "$DEST"
        echo "    Relaunched."
    else
        echo "    Run:   open \"$DEST\""
    fi
fi
