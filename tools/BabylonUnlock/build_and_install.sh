#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign & optionally deploy BabylonUnlock (BabylonUnlockPlugin.bundle + babylon-unlockd + babylon-unlock-ctl).
#
# Usage:
#   bash tools/BabylonUnlock/build_and_install.sh [--deploy] [out_dir]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
DEPLOY=0
OUT_DIR=""

for arg in "$@"; do
  case "$arg" in
    --deploy) DEPLOY=1 ;;
    *) OUT_DIR="$arg" ;;
  esac
done
[ -z "$OUT_DIR" ] && OUT_DIR="$REPO_ROOT/out/BabylonUnlock"

BUNDLE="$OUT_DIR/BabylonUnlockPlugin.bundle"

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

mkdir -p "$OUT_DIR"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

echo "==> [1/4] Compiling babylon-unlock-ctl & babylon-unlockd..."
xcrun clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Headers" \
  "$SCRIPT_DIR/babylon-unlock-ctl.mm" \
  -framework Foundation -framework ApplicationServices -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/babylon-unlock-ctl"

xcrun clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Headers" \
  "$SCRIPT_DIR/babylon-unlockd.mm" \
  -framework Foundation -framework CoreGraphics -framework ImageIO -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/babylon-unlockd"

echo "==> [2/4] Compiling BabylonUnlockPlugin (ObjC++ mechanism + Liquid Glass 3x3 Pattern/PIN SwiftUI)..."
xcrun clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Plugin" \
  -c "$SCRIPT_DIR/Plugin/BabylonUnlockMechanism.mm" \
  -o "$OUT_DIR/BabylonUnlockMechanism.o"

xcrun swiftc -parse-as-library -whole-module-optimization -target arm64-apple-macos26.0 -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -module-name BabylonUnlockPlugin \
  -emit-object \
  "$SCRIPT_DIR/Plugin/BabylonPatternGridView.swift" \
  "$SCRIPT_DIR/Plugin/BabylonPinPadView.swift" \
  "$SCRIPT_DIR/Plugin/BabylonAdminAuthView.swift" \
  -o "$OUT_DIR/BabylonUnlockSwiftUI.o"

echo "==> [3/4] Linking BabylonUnlockPlugin.bundle..."
xcrun swiftc -target arm64-apple-macos26.0 -sdk "$SDK" \
  -Xlinker -bundle \
  "$OUT_DIR/BabylonUnlockMechanism.o" "$OUT_DIR/BabylonUnlockSwiftUI.o" \
  -framework Cocoa -framework SwiftUI -framework Combine -framework ImageIO \
  -framework OpenDirectory -framework Security -framework IOKit -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE/Contents/MacOS/BabylonUnlockPlugin"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>BabylonUnlockPlugin</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.BabylonUnlockPlugin</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>BabylonUnlockPlugin</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
</dict>
</plist>
PLIST

echo "==> [4/4] Signing & verifying binaries + AuthorizationPlugin bundle..."
SIGN_ID="${BABYLON_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ] || ! security find-identity -v -p codesigning 2>/dev/null | grep -Fq "$SIGN_ID"; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
[ -z "$SIGN_ID" ] && SIGN_ID="-"
echo "    Signing identity: $SIGN_ID"

codesign --force --sign "$SIGN_ID" "$OUT_DIR/babylon-unlock-ctl"
codesign --force --sign "$SIGN_ID" "$OUT_DIR/babylon-unlockd"
codesign --force --sign "$SIGN_ID" "$BUNDLE"

codesign --verify --strict "$OUT_DIR/babylon-unlock-ctl"
codesign --verify --strict "$OUT_DIR/babylon-unlockd"
codesign --verify --deep --strict "$BUNDLE"

echo "PASS: Built & verified BabylonUnlockPlugin.bundle ($(du -sh "$BUNDLE" | awk '{print $1}')), babylon-unlockd, babylon-unlock-ctl"

if [ "$DEPLOY" -eq 1 ]; then
  HOST="${BABYLON_HOST:?Set BABYLON_HOST to target device IP}"
  USER="${BABYLON_USER:-babylon}"
  PASS="${BABYLON_PASS:?Set BABYLON_PASS to target SSH password}"
  echo "==> Deploying BabylonUnlock suite to ${USER}@${HOST}..."
  COPYFILE_DISABLE=1 tar -cf - \
    -C "$OUT_DIR" BabylonUnlockPlugin.bundle babylon-unlockd babylon-unlock-ctl \
    -C "$SCRIPT_DIR" org.unixnu.babylon-unlockd.plist restore_authdb.sh \
  | sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o PubkeyAuthentication=no \
      -o PreferredAuthentications=password,keyboard-interactive "${USER}@${HOST}" "
    set -e
    rm -rf /tmp/babylon_unlock_stage && mkdir -p /tmp/babylon_unlock_stage
    tar -xf - -C /tmp/babylon_unlock_stage
    printf '%s\n' '$PASS' | sudo -S sh -c '
      set -e
      mkdir -p \"/Library/Application Support/org.unixnu.BabylonUnlock\" /usr/local/bin /Library/Security/SecurityAgentPlugins
      chmod 0700 \"/Library/Application Support/org.unixnu.BabylonUnlock\"
      chown root:wheel \"/Library/Application Support/org.unixnu.BabylonUnlock\"

      rm -rf /Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle
      cp -R /tmp/babylon_unlock_stage/BabylonUnlockPlugin.bundle /Library/Security/SecurityAgentPlugins/
      chown -R root:wheel /Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle
      chmod -R 755 /Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle

      cp /tmp/babylon_unlock_stage/babylon-unlock-ctl /usr/local/bin/babylon-unlock-ctl
      chown root:wheel /usr/local/bin/babylon-unlock-ctl
      chmod 0755 /usr/local/bin/babylon-unlock-ctl

      cp /tmp/babylon_unlock_stage/restore_authdb.sh \"/Library/Application Support/org.unixnu.BabylonUnlock/restore_authdb.sh\"
      chown root:wheel \"/Library/Application Support/org.unixnu.BabylonUnlock/restore_authdb.sh\"
      chmod 0700 \"/Library/Application Support/org.unixnu.BabylonUnlock/restore_authdb.sh\"

      cp /tmp/babylon_unlock_stage/babylon-unlockd \"/Library/Application Support/org.unixnu.BabylonUnlock/babylon-unlockd.new\"
      chown root:wheel \"/Library/Application Support/org.unixnu.BabylonUnlock/babylon-unlockd.new\"
      chmod 0700 \"/Library/Application Support/org.unixnu.BabylonUnlock/babylon-unlockd.new\"
      mv -f \"/Library/Application Support/org.unixnu.BabylonUnlock/babylon-unlockd.new\" \"/Library/Application Support/org.unixnu.BabylonUnlock/babylon-unlockd\"

      cp /tmp/babylon_unlock_stage/org.unixnu.babylon-unlockd.plist /Library/LaunchDaemons/org.unixnu.babylon-unlockd.plist
      chown root:wheel /Library/LaunchDaemons/org.unixnu.babylon-unlockd.plist
      chmod 0644 /Library/LaunchDaemons/org.unixnu.babylon-unlockd.plist

      launchctl enable system/org.unixnu.babylon-unlockd 2>/dev/null || true
      if launchctl print system/org.unixnu.babylon-unlockd >/dev/null 2>&1; then
        launchctl kickstart -k system/org.unixnu.babylon-unlockd
      else
        launchctl bootstrap system /Library/LaunchDaemons/org.unixnu.babylon-unlockd.plist
      fi
      sleep 0.6
      pgrep -x babylon-unlockd >/dev/null || { echo \"FAIL: babylon-unlockd did not start\" >&2; exit 1; }
      ls -la /var/run/org.unixnu.babylonunlock.sock /Library/Security/SecurityAgentPlugins/BabylonUnlockPlugin.bundle
    '
    rm -rf /tmp/babylon_unlock_stage
  "
fi
