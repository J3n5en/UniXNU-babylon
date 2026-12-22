#!/bin/bash
# Build & package BabylonTouchControl.app (Native macOS 27 Liquid Glass Control Center,
# Dual-Screen Switcher, Virtual Keyboard with HID Report 7 + CGEvent fallback, and 6 ControlWidgets).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${1:-/tmp/babylon-build/BabylonTouchControl}"
APP="$OUT_DIR/BabylonTouchControl.app"
APPEX="$APP/Contents/PlugIns/BabylonTouchControlWidget.appex"
unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TOOLCHAIN="/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain"
PLATFORM_PLUGINS="$(cd "$(dirname "$SDK")/../usr/lib/swift/host/plugins" 2>/dev/null && pwd || true)"
PLUGIN_ARGS=()
if [ -n "$PLATFORM_PLUGINS" ] && [ -d "$PLATFORM_PLUGINS" ] && [ -x "$TOOLCHAIN/usr/bin/swift-plugin-server" ]; then
  PLUGIN_ARGS=(-external-plugin-path "$PLATFORM_PLUGINS#$TOOLCHAIN/usr/bin/swift-plugin-server")
fi
AIMP="$TOOLCHAIN/usr/bin/appintentsmetadataprocessor"
ARCH="arm64"
TARGET="arm64-apple-macos26.0"

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Helpers" "$APP/Contents/Resources" "$APPEX/Contents/MacOS" "$APPEX/Contents/Resources"

echo "==> [0/5] Compiling signed BTM exec trampoline (babylon-exec)..."
clang -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" -O2 -Wall -Wextra -Werror \
  "$SCRIPT_DIR/babylon-exec.c" -o "$APP/Contents/Helpers/babylon-exec"

echo "==> [1/5] Compiling ObjC++ bridges (OPDHidBridge + OPDTelemetryBridge)..."
clang++ -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$SCRIPT_DIR/Headers" \
  -c "$SCRIPT_DIR/OPDHidBridge.mm" \
  -o "$OUT_DIR/OPDHidBridge.o"
clang++ -arch "$ARCH" -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra \
  -I"$SCRIPT_DIR/../../package" \
  -I"$SCRIPT_DIR/../BabylonCamera" \
  -c "$SCRIPT_DIR/OPDTelemetryBridge.mm" \
  -o "$OUT_DIR/OPDTelemetryBridge.o"

echo "==> [2/5] Compiling BabylonTouchControl.app..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -import-objc-header "$SCRIPT_DIR/OPDHidBridge.h" \
  "$SCRIPT_DIR/OPDInteractionCore.swift" \
  "$SCRIPT_DIR/OPDRotationWindowAdapter.swift" \
  "$SCRIPT_DIR/OPDLiquidGlassUI.swift" \
  "$SCRIPT_DIR/OPDPopoverView.swift" \
  "$SCRIPT_DIR/OPDMainWindow.swift" \
  "$SCRIPT_DIR/OPDHardwareMonitorView.swift" \
  "$SCRIPT_DIR/OPDSettingsViews.swift" \
  "$SCRIPT_DIR/OPDFingerprintClient.swift" \
  "$SCRIPT_DIR/OPDUnlockSettingsView.swift" \
  "$SCRIPT_DIR/ControlWidgetReload.swift" \
  "$SCRIPT_DIR/Keyboard/OPDInputSourceManager.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardEngine.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardIPC.swift" \
  "$SCRIPT_DIR/Keyboard/OPDQuickTypeEngine.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardLayout.swift" \
  "$SCRIPT_DIR/Keyboard/OPDTopBarView.swift" \
  "$SCRIPT_DIR/Keyboard/OPDMultiTouchKeyView.swift" \
  "$SCRIPT_DIR/Keyboard/OPDFloatingShortcuts.swift" \
  "$SCRIPT_DIR/Keyboard/OPDKeyboardPanel.swift" \
  "$SCRIPT_DIR/Keyboard/OPDFocusMonitor.swift" \
  "$OUT_DIR/OPDHidBridge.o" \
  "$OUT_DIR/OPDTelemetryBridge.o" \
  -framework AppKit -framework SwiftUI -framework Combine -framework Charts -framework QuartzCore \
  -framework IOKit -framework CoreFoundation -framework WidgetKit -framework Carbon \
  -framework ApplicationServices -framework AVFoundation -framework CoreAudio \
  -Xlinker -lc++ \
  -o "$APP/Contents/MacOS/BabylonTouchControl"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleDisplayName</key>
    <string>MIX Fold 3 控制中心</string>
    <key>CFBundleExecutable</key>
    <string>BabylonTouchControl</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.BabylonTouchControl</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>MIX Fold 3 控制中心</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>MacOSX</string>
    </array>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST

if [ -f "$SCRIPT_DIR/Resources/AppIcon.icns" ]; then
  cp "$SCRIPT_DIR/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
fi

echo "==> [3/5] Compiling Control Center ControlWidget extension (.appex)..."
cat > "$OUT_DIR/protocols.json" <<'JSON'
[
  "AppIntent",
  "SetValueIntent",
  "WidgetConfigurationIntent",
  "ControlConfigurationIntent",
  "AppEntity",
  "AppEnum",
  "AppShortcutsProvider",
  "ControlWidget",
  "Widget",
  "WidgetBundle"
]
JSON
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -application-extension \
  -module-name BabylonTouchControlWidget \
  -Xfrontend -const-gather-protocols-file -Xfrontend "$OUT_DIR/protocols.json" \
  -Xfrontend -emit-const-values-path -Xfrontend "$OUT_DIR/widget.swiftconstvalues" \
  "$SCRIPT_DIR/OPDTouchControlWidget.swift" \
  -framework WidgetKit -framework SwiftUI -framework AppIntents -framework Foundation \
  -Xlinker -e -Xlinker _NSExtensionMain \
  -o "$APPEX/Contents/MacOS/BabylonTouchControlWidget"

cat > "$APPEX/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleDisplayName</key>
    <string>MIX Fold 3 控制项</string>
    <key>CFBundleExecutable</key>
    <string>BabylonTouchControlWidget</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.BabylonTouchControl.Widget</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>BabylonTouchControlWidget</string>
    <key>CFBundlePackageType</key>
    <string>XPC!</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleSupportedPlatforms</key>
    <array>
        <string>MacOSX</string>
    </array>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
    <key>NSExtension</key>
    <dict>
        <key>NSExtensionPointIdentifier</key>
        <string>com.apple.widgetkit-extension</string>
    </dict>
</dict>
</plist>
PLIST

echo "==> [4/5] Generating AppIntents Metadata.appintents..."
printf "%s\n" "$SCRIPT_DIR/OPDTouchControlWidget.swift" > "$OUT_DIR/src.list"
printf "%s\n" "$OUT_DIR/widget.swiftconstvalues" > "$OUT_DIR/constvals.list"
if [ -x "$AIMP" ]; then
  "$AIMP" \
    --output "$APPEX/Contents/Resources" \
    --toolchain-dir "$TOOLCHAIN" \
    --module-name BabylonTouchControlWidget \
    --sdk-root "$SDK" \
    --xcode-version 27A200c \
    --platform-family macOS \
    --deployment-target 26.0 \
    --target-triple "$TARGET" \
    --source-file-list "$OUT_DIR/src.list" \
    --swift-const-vals-list "$OUT_DIR/constvals.list" \
    --binary-file "$APPEX/Contents/MacOS/BabylonTouchControlWidget" \
    --force \
    --no-app-shortcuts-localization 2>&1 || true
fi

cat > "$OUT_DIR/widget.entitlements" <<'ENT'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>com.apple.security.app-sandbox</key>
    <true/>
    <key>com.apple.security.temporary-exception.files.absolute-path.read-write</key>
    <array>
        <string>/tmp/babylon_control_state.json</string>
        <string>/tmp/babylon_touch_mode.txt</string>
    </array>
</dict>
</plist>
ENT

echo "==> [5/5] Signing appex & app..."
SIGN_ID="${BABYLON_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
[ -z "$SIGN_ID" ] && SIGN_ID="-"
echo "    Signing identity: $SIGN_ID"
codesign --force --timestamp=none --sign "$SIGN_ID" "$APP/Contents/Helpers/babylon-exec"
codesign --force --timestamp=none --sign "$SIGN_ID" --entitlements "$OUT_DIR/widget.entitlements" "$APPEX"
codesign --force --timestamp=none --sign "$SIGN_ID" "$APP"

echo "PASS: Built $APP ($(du -sh "$APP" | awk '{print $1}'))"
