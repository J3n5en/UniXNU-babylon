#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Xiaomi MIX Fold 3 (babylon) — One-command 3-stage macOS 27.3 build + preflight audit.
#
# Usage:
#   bash scripts/build_and_audit.sh                    # Gate C fast-fail + kernel + payload + bootimg + full audit
#   bash scripts/build_and_audit.sh --build-only       # Gate C fast-fail + kernel + payload + bootimg (skip Gate A/D)
#   bash scripts/build_and_audit.sh --bootimg-only     # bootimg + full audit only
#   bash scripts/build_and_audit.sh --audit-only       # preflight_audit.py only
#   bash scripts/build_and_audit.sh --no-audit         # kernel + payload + bootimg without running any audit
#   bash scripts/build_and_audit.sh --no-fast-gate-c   # skip pre-compile Gate C fast-fail (still runs at [4/4])
#   bash scripts/build_and_audit.sh --skip-gate-c      # skip Gate C entirely
set -euo pipefail

BOARD_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="${UNIXNU_DIR:-$(cd "${BOARD_ROOT}/../UniXNU" && pwd)}"
UEFI_DIR="${UEFI_DIR:-$(cd "${BOARD_ROOT}/../uefi-sheng" && pwd)}"
OS_PROFILE="${OS_PROFILE:-macos-27.3-26C5035r}"
CHIP_ID="${BABYLON_CHIP_ID:-}"
if [[ -z "$CHIP_ID" && -f "${BOARD_ROOT}/.babylon_chip_id" ]]; then
  CHIP_ID="$(tr -d '[:space:]' < "${BOARD_ROOT}/.babylon_chip_id")"
fi
MACOS_SDK="${MACOS_SDK:-/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk}"

AUDIT_ONLY=0
BUILD_ONLY=0
BOOTIMG_ONLY=0
RUN_AUDIT=1
FAST_GATE_C=1
SKIP_GATE_C=0

usage() {
  cat <<'EOF'
Usage: bash scripts/build_and_audit.sh [options]

Options:
  --build-only          Run kernel + payload + bootimg (skip final Gate A/D audit)
  --bootimg-only        Run bootimg + audit only (skip kernel & payload)
  --audit-only          Run preflight_audit.py only (no build)
  --no-audit            Run kernel + payload + bootimg without any audit gates
  --no-fast-gate-c      Skip pre-compile Gate C fast-fail (still runs in final audit)
  --skip-gate-c         Skip Gate C unit tests
  --unixnu DIR          Override UniXNU repo path (default: ../UniXNU)
  --uefi DIR            Override uefi-sheng path (default: ../uefi-sheng)
  --unique-chip-id HEX  Device unique-chip-id (required for payload; or set BABYLON_CHIP_ID / .babylon_chip_id)
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --audit-only)     AUDIT_ONLY=1; shift ;;
    --build-only)     BUILD_ONLY=1; shift ;;
    --bootimg-only)   BOOTIMG_ONLY=1; shift ;;
    --no-audit)       RUN_AUDIT=0; FAST_GATE_C=0; shift ;;
    --no-fast-gate-c) FAST_GATE_C=0; shift ;;
    --skip-gate-c)    SKIP_GATE_C=1; shift ;;
    --unixnu)         UNIXNU_DIR="${2:-}"; shift 2 ;;
    --uefi)           UEFI_DIR="${2:-}"; shift 2 ;;
    --unique-chip-id) CHIP_ID="${2:-}"; shift 2 ;;
    -h|--help)        usage; exit 0 ;;
    *)                echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

MODE_COUNT=$((AUDIT_ONLY + BUILD_ONLY + BOOTIMG_ONLY))
if [[ "$MODE_COUNT" -gt 1 ]]; then
  echo "ERROR: --audit-only, --build-only, and --bootimg-only are mutually exclusive" >&2
  exit 2
fi

if [[ ! -d "$MACOS_SDK" ]]; then
  MACOS_SDK="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
fi
if [[ ! -d "$MACOS_SDK" ]]; then
  echo "ERROR: macOS SDK not found (set MACOS_SDK or install Xcode)" >&2
  exit 1
fi

if command -v brew >/dev/null 2>&1; then
  _LLVM_PREFIX="$(brew --prefix llvm 2>/dev/null || true)"
  if [[ -n "$_LLVM_PREFIX" && -d "$_LLVM_PREFIX/bin" ]]; then
    case ":$PATH:" in
      *":$_LLVM_PREFIX/bin:"*) ;;
      *) export PATH="$_LLVM_PREFIX/bin:$PATH" ;;
    esac
  fi
  unset _LLVM_PREFIX
fi

if [[ "$AUDIT_ONLY" -eq 0 && "$BOOTIMG_ONLY" -eq 0 ]]; then
  if [[ -z "$CHIP_ID" ]]; then
    echo "ERROR: --unique-chip-id (or BABYLON_CHIP_ID / .babylon_chip_id) is required to build payload." >&2
    echo "       Never use a placeholder chip-id on an existing install (it changes IOPlatformUUID & Keychain!)." >&2
    exit 2
  fi
  echo "==> Using unique-chip-id: ${CHIP_ID}"
fi

T_START=$SECONDS
DID_FAST_GATE_C=0

if [[ "$AUDIT_ONLY" -eq 0 && "$BOOTIMG_ONLY" -eq 0 && "$RUN_AUDIT" -eq 1 && "$FAST_GATE_C" -eq 1 && "$SKIP_GATE_C" -eq 0 ]]; then
  echo "==> [0/4] Fast-Fail Gate C (host ASan/UBSan unit tests)..."
  T0=$SECONDS
  python3 "$BOARD_ROOT/scripts/preflight_audit.py" --unixnu "$UNIXNU_DIR" --os "$OS_PROFILE" --gate-c-only
  DID_FAST_GATE_C=1
  echo "    done in $((SECONDS - T0))s"
fi

if [[ "$AUDIT_ONLY" -eq 0 && "$BOOTIMG_ONLY" -eq 0 ]]; then
  echo "==> [1/4] Building kernel (env -u SDKROOT ./unixnu kernel)..."
  T1=$SECONDS
  (cd "$UNIXNU_DIR" && env -u SDKROOT ./unixnu kernel -D "$BOARD_ROOT" --os "$OS_PROFILE")
  echo "    done in $((SECONDS - T1))s"

  echo "==> [2/4] Building payload (SDKROOT=${MACOS_SDK} ./unixnu payload)..."
  T2=$SECONDS
  (cd "$UNIXNU_DIR" && SDKROOT="$MACOS_SDK" ./unixnu payload -D "$BOARD_ROOT" --os "$OS_PROFILE" --unique-chip-id "$CHIP_ID" --uefi "$UEFI_DIR")
  echo "    done in $((SECONDS - T2))s"
fi

if [[ "$AUDIT_ONLY" -eq 0 ]]; then
  echo "==> [3/4] Packing boot.img (SDKROOT=${MACOS_SDK} ./unixnu bootimg)..."
  T3=$SECONDS
  (cd "$UNIXNU_DIR" && SDKROOT="$MACOS_SDK" ./unixnu bootimg -D "$BOARD_ROOT" --os "$OS_PROFILE" --uefi "$UEFI_DIR")
  echo "    done in $((SECONDS - T3))s"
fi

if [[ "$RUN_AUDIT" -eq 1 && "$BUILD_ONLY" -eq 0 ]]; then
  echo "==> [4/4] Running pre-flight audit (scripts/preflight_audit.py)..."
  T4=$SECONDS
  AUDIT_ARGS=(--unixnu "$UNIXNU_DIR" --os "$OS_PROFILE")
  if [[ "$SKIP_GATE_C" -eq 1 || "$DID_FAST_GATE_C" -eq 1 ]]; then
    AUDIT_ARGS+=(--skip-gate-c)
  fi
  python3 "$BOARD_ROOT/scripts/preflight_audit.py" "${AUDIT_ARGS[@]}"
  echo "    done in $((SECONDS - T4))s"
fi

BOOT_IMG="${UNIXNU_DIR}/out/babylon/${OS_PROFILE}/sheng_macos/boot/boot.img"
echo "==> Total elapsed: $((SECONDS - T_START))s"
if [[ -f "$BOOT_IMG" ]]; then
  echo "==> Ready to boot (RAM-only): bash scripts/boot_macos.sh --image \"$BOOT_IMG\""
fi
