#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Emergency 1-second AuthorizationDB recovery script for Xiaomi MIX Fold 3 (babylon).
# NEVER touches /Library/Preferences/com.apple.windowserver.displays.plist!
#
# Usage:
#   On phone (as root):
#     sudo bash "/Library/Application Support/org.unixnu.BabylonUnlock/restore_authdb.sh" [--no-restart] [--keep-plugin] [--enable-autologin]
#   From Mac host over Wi-Fi SSH:
#     bash tools/BabylonUnlock/restore_authdb.sh --remote [--no-restart] [--keep-plugin] [--enable-autologin]

set -euo pipefail

BACKUP_DIR="/Library/Application Support/org.unixnu.BabylonUnlock/backup"
PLUGIN_DIR="/Library/Security/SecurityAgentPlugins"
DEFAULT_USER="${BABYLON_USER:-babylon}"

MODE="local"
NO_RESTART=0
KEEP_PLUGIN=0
ENABLE_AUTOLOGIN=0

for arg in "$@"; do
  case "$arg" in
    --remote) MODE="remote" ;;
    --no-restart) NO_RESTART=1 ;;
    --keep-plugin) KEEP_PLUGIN=1 ;;
    --enable-autologin) ENABLE_AUTOLOGIN=1 ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

if [ "$MODE" = "remote" ]; then
  HOST="${BABYLON_HOST:?Set BABYLON_HOST to target device IP}"
  PASS="${BABYLON_PASS:?Set BABYLON_PASS to target SSH password}"
  REMOTE_FLAGS=""
  [ "$NO_RESTART" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --no-restart"
  [ "$KEEP_PLUGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --keep-plugin"
  [ "$ENABLE_AUTOLOGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --enable-autologin"
  sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o PubkeyAuthentication=no \
    -o PreferredAuthentications=password,keyboard-interactive "${DEFAULT_USER}@${HOST}" \
    "printf '%s\n' '$PASS' | sudo -S bash '/Library/Application Support/org.unixnu.BabylonUnlock/restore_authdb.sh' ${REMOTE_FLAGS}"
  exit $?
fi

if [ "$(id -u)" -ne 0 ]; then
  echo "FAIL: restore_authdb.sh must run as root (use sudo)" >&2
  exit 1
fi

CONSOLE_BAK="$BACKUP_DIR/system.login.console.plist"
SCREENSAVER_BAK="$BACKUP_DIR/system.login.screensaver.plist"
ADMIN_RULES=(
  "system.privilege.admin"
  "system.preferences"
  "system.preferences.security"
  "system.preferences.accounts"
  "system.preferences.network"
  "system.install.software"
  "com.apple.ServiceManagement.blesshelper"
  "com.apple.ServiceManagement.daemons.modify"
  "system.preferences.accessibility"
  "system.preferences.datetime"
  "system.preferences.energysaver"
  "system.preferences.location"
  "system.preferences.printing"
  "system.preferences.softwareupdate"
  "system.preferences.startupdisk"
  "system.preferences.timemachine"
  "com.apple.SoftwareUpdate.modify-settings"
  "system.preferences.sharing"
  "system.services.networkextension.filtering"
  "system.services.networkextension.vpn"
  "system.services.systemconfiguration.network"
  "system.install.apple-software"
  "system.install.app-store-software"
)
CUSTOM_ADMIN_RULES=(
  "org.unixnu.babylon.admin-auth"
  "org.unixnu.babylon.admin-auth-nonshared"
)

FOUND_ANY=0
[ -f "$CONSOLE_BAK" ] && FOUND_ANY=1
[ -f "$SCREENSAVER_BAK" ] && FOUND_ANY=1
for r in "${ADMIN_RULES[@]}"; do
  [ -f "$BACKUP_DIR/${r}.plist" ] && FOUND_ANY=1
done

if [ "$FOUND_ANY" -eq 0 ]; then
  echo "FAIL: no AuthorizationDB backup files found in $BACKUP_DIR" >&2
  exit 1
fi

normalize_plist_sha256() {
  local src="$1"
  local tmp
  tmp="$(mktemp /tmp/babylon_authdb_norm.XXXXXX)"
  cp "$src" "$tmp"
  /usr/libexec/PlistBuddy -c "Delete :created" "$tmp" >/dev/null 2>&1 || true
  /usr/libexec/PlistBuddy -c "Delete :modified" "$tmp" >/dev/null 2>&1 || true
  /usr/bin/plutil -convert xml1 "$tmp"
  local sha
  sha="$(/usr/bin/shasum -a 256 "$tmp" | awk '{print $1}')"
  rm -f "$tmp"
  printf "%s" "$sha"
}

restore_one() {
  local right="$1"
  local bak="$2"
  local cur_tmp
  cur_tmp="$(mktemp /tmp/babylon_authdb_cur.XXXXXX)"

  /usr/bin/security authorizationdb write "$right" < "$bak" >/dev/null 2>&1
  /usr/bin/security authorizationdb read "$right" > "$cur_tmp" 2>/dev/null

  local exp_sha got_sha
  exp_sha="$(normalize_plist_sha256 "$bak")"
  got_sha="$(normalize_plist_sha256 "$cur_tmp")"
  rm -f "$cur_tmp"

  if [ "$exp_sha" != "$got_sha" ]; then
    echo "FAIL: restored $right normalized SHA256 mismatch! expected=$exp_sha got=$got_sha" >&2
    exit 1
  fi
  echo "OK: restored $right (normalized SHA256=$got_sha)"
}

[ -f "$CONSOLE_BAK" ] && restore_one "system.login.console" "$CONSOLE_BAK"
[ -f "$SCREENSAVER_BAK" ] && restore_one "system.login.screensaver" "$SCREENSAVER_BAK"
for r in "${ADMIN_RULES[@]}"; do
  if [ -f "$BACKUP_DIR/${r}.plist" ]; then
    restore_one "$r" "$BACKUP_DIR/${r}.plist"
  fi
done
for cr in "${CUSTOM_ADMIN_RULES[@]}"; do
  /usr/bin/security authorizationdb remove "$cr" >/dev/null 2>&1 || true
done

if [ "$KEEP_PLUGIN" -eq 0 ]; then
  rm -rf "$PLUGIN_DIR/BabylonUnlockPlugin.bundle"
  echo "OK: removed BabylonUnlockPlugin.bundle from $PLUGIN_DIR"
fi

if [ "$ENABLE_AUTOLOGIN" -eq 1 ]; then
  /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow autoLoginUser -string "$DEFAULT_USER"
  echo "OK: re-enabled autoLoginUser=$DEFAULT_USER"
fi

if [ "$NO_RESTART" -eq 0 ]; then
  /usr/bin/killall -9 SecurityAgent authorizationhosthelper 2>/dev/null || true
  /usr/bin/killall -HUP loginwindow 2>/dev/null || /usr/bin/killall -9 loginwindow 2>/dev/null || true
  echo "OK: signaled SecurityAgent & loginwindow restart"
fi

echo "PASS: restore_authdb.sh completed cleanly."
