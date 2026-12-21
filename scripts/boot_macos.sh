#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Xiaomi MIX Fold 3 (babylon) — Zero-Write Memory-Only macOS 27.3 Fastboot Launcher.
#
# Safety guarantees:
#   - Verifies SHA-256 of boot.img against boot.json when present.
#   - Probes `fastboot devices` & `fastboot -s <serial> getvar product == babylon`.
#   - Strictly runs `fastboot boot` (RAM-only). NEVER flashes or erases any partition!
#   - Optional `--init-data`, `--seed`, or `--kernel-arg` repacks a temporary copy via
#     `scripts/repack-sheng-boot.py` (preserving babylon's uefi-chunks compression and
#     never modifying the original boot.img).
set -euo pipefail

BOARD_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="${UNIXNU_DIR:-$(cd "${BOARD_ROOT}/../UniXNU" && pwd)}"
OS_PROFILE="${OS_PROFILE:-macos-27.3-26C5035r}"
DEFAULT_IMG="${UNIXNU_DIR}/out/babylon/${OS_PROFILE}/sheng_macos/boot/boot.img"
DEFAULT_DATA_UUID="47C209D2-944C-496B-8FDA-26E47912A431"

SERIAL="${BABYLON_SERIAL:-}"
IMAGE_PATH="$DEFAULT_IMG"
CUSTOM_SEED=""
INIT_DATA=0
DRY_RUN=0
ASSUME_YES=0
SKIP_PRODUCT_CHECK=0
EXTRA_ARGS=()

usage() {
  cat <<'EOF'
Usage: bash scripts/boot_macos.sh [options]

Options:
  --image FILE          Boot a specific boot.img (default: ../UniXNU/out/babylon/.../boot/boot.img)
  --serial SERIAL       Fastboot device serial (default: auto-pick single device; or set BABYLON_SERIAL)
  --seed FILE           Swap EFI/UniXNU/Payloads/scratch-data.img with a DBRDISK1 .dbr[.zst] seed
                        in a temporary repacked copy (verifies babylon Data UUID first)
  --kernel-arg ARG      Temporarily add/override one kernel boot-arg via repack-sheng-boot.py
                        (repeatable, e.g. --kernel-arg awdl=1)
  --init-data           FIRST-TIME / RE-INIT ONLY: append `data-reset=1` in a temporary copy
                        to initialize (or wipe & recreate) the macOS SHNGDATA volume
  --dry-run             Verify image, optional repack, and fastboot readiness without booting
  --yes                 Skip interactive INIT-DATA confirmation for --init-data
  --skip-product-check  Do not require `fastboot getvar product == babylon`
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --image)              IMAGE_PATH="${2:-}"; shift 2 ;;
    --serial)             SERIAL="${2:-}"; shift 2 ;;
    --seed)               CUSTOM_SEED="${2:-}"; shift 2 ;;
    --kernel-arg)         EXTRA_ARGS+=("${2:-}"); shift 2 ;;
    --init-data)          INIT_DATA=1; shift ;;
    --dry-run)            DRY_RUN=1; shift ;;
    --yes)                ASSUME_YES=1; shift ;;
    --skip-product-check) SKIP_PRODUCT_CHECK=1; shift ;;
    -h|--help)            usage; exit 0 ;;
    *)                    echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

sha256_file() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

if [[ ! -f "$IMAGE_PATH" ]]; then
  echo "ERROR: boot image not found: $IMAGE_PATH" >&2
  echo "  Tip: build it first with: bash scripts/build_and_audit.sh" >&2
  exit 1
fi

echo "[1/4] Verifying boot image..."
IMG_BYTES="$(wc -c < "$IMAGE_PATH" | tr -d ' ')"
IMG_SHA="$(sha256_file "$IMAGE_PATH")"
echo "  file:   $IMAGE_PATH ($IMG_BYTES B)"
echo "  sha256: $IMG_SHA"

BOOT_JSON="$(dirname "$IMAGE_PATH")/boot.json"
if [[ -f "$BOOT_JSON" ]]; then
  EXPECTED_SHA="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("image_sha256",""))' "$BOOT_JSON")"
  if [[ -n "$EXPECTED_SHA" && "$EXPECTED_SHA" != "$IMG_SHA" ]]; then
    echo "ERROR: boot.img SHA-256 mismatch against $BOOT_JSON" >&2
    echo "  expected: $EXPECTED_SHA" >&2
    echo "  actual:   $IMG_SHA" >&2
    exit 1
  fi
  echo "  OK: matches boot.json SHA-256"
fi

TMP_DIR=""
cleanup() {
  if [[ -n "$TMP_DIR" && -d "$TMP_DIR" ]]; then
    rm -rf "$TMP_DIR"
  fi
}
trap cleanup EXIT

BOOT_IMG="$IMAGE_PATH"
NEED_REPACK=0
if [[ "$INIT_DATA" -eq 1 || -n "$CUSTOM_SEED" || ${#EXTRA_ARGS[@]} -gt 0 ]]; then
  NEED_REPACK=1
fi

if [[ "$INIT_DATA" -eq 1 ]]; then
  echo ""
  echo "========================================================================"
  echo "  WARNING: --init-data (data-reset=1) MODE"
  echo "  This initializes (or WIPES & recreates) the babylon macOS SHNGDATA"
  echo "  persistent APFS volume at the tail of userdata."
  echo "  (Android f2fs front 340 GiB and SHNGROOT at root_lba are untouched.)"
  echo "========================================================================"
  if [[ "$DRY_RUN" -eq 0 && "$ASSUME_YES" -eq 0 ]]; then
    printf "Type 'INIT-DATA' to continue: "
    read -r CONFIRM
    if [[ "$CONFIRM" != "INIT-DATA" ]]; then
      echo "Aborted."
      exit 1
    fi
  fi
fi

if [[ "$NEED_REPACK" -eq 1 ]]; then
  echo "[2/4] Repacking temporary boot image via scripts/repack-sheng-boot.py..."
  TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/babylon-boot-XXXXXX")"
  REPACK_CMD=(python3 "${BOARD_ROOT}/scripts/repack-sheng-boot.py" "$IMAGE_PATH" "${TMP_DIR}/boot-repacked.img" --core "$UNIXNU_DIR")

  if [[ -n "$CUSTOM_SEED" ]]; then
    if [[ ! -f "$CUSTOM_SEED" ]]; then
      echo "ERROR: custom seed not found: $CUSTOM_SEED" >&2
      exit 1
    fi
    PLAIN_SEED="$CUSTOM_SEED"
    if [[ "$CUSTOM_SEED" == *.zst ]]; then
      if ! command -v zstd >/dev/null 2>&1; then
        echo "ERROR: zstd is required to decompress .dbr.zst seed files" >&2
        exit 1
      fi
      PLAIN_SEED="${TMP_DIR}/seed.dbr"
      zstd -d -f -q "$CUSTOM_SEED" -o "$PLAIN_SEED"
    fi
    python3 "${BOARD_ROOT}/scripts/grow_data_seed.py" --inspect "$PLAIN_SEED" --expected-uuid "$DEFAULT_DATA_UUID" >/dev/null
    REPACK_CMD+=(--payload-file "${PLAIN_SEED}=EFI/UniXNU/Payloads/scratch-data.img")
  fi

  if [[ "$INIT_DATA" -eq 1 ]]; then
    REPACK_CMD+=(--kernel-arg "data-reset=1")
  fi
  for a in "${EXTRA_ARGS[@]}"; do
    REPACK_CMD+=(--kernel-arg "$a")
  done

  "${REPACK_CMD[@]}"
  BOOT_IMG="${TMP_DIR}/boot-repacked.img"
else
  echo "[2/4] No repack needed (using original boot.img directly)."
fi

if ! command -v fastboot >/dev/null 2>&1; then
  echo "ERROR: fastboot not found in PATH. Install Android Platform-Tools first." >&2
  exit 1
fi

echo "[3/4] Checking Fastboot device readiness..."
FB_ARGS=()
if [[ -n "$SERIAL" ]]; then
  FB_ARGS=(-s "$SERIAL")
fi

DEVS="$(fastboot devices | awk 'NF >= 2 {print $0}')"
if [[ -z "$DEVS" ]]; then
  echo "ERROR: No Fastboot device detected." >&2
  echo "  Enter Xiaomi ABL Fastboot (Vol- + Power) and connect USB-C." >&2
  exit 1
fi
echo "  Detected: $DEVS"

if [[ -n "$SERIAL" ]] && ! echo "$DEVS" | awk '{print $1}' | grep -qx "$SERIAL"; then
  echo "ERROR: Fastboot serial '$SERIAL' not found among connected devices." >&2
  exit 1
fi

PROD="$(fastboot "${FB_ARGS[@]}" getvar product 2>&1 | awk -F': ' '/product:/ {print $2; exit}' | tr -d '\r' || true)"
echo "  Fastboot product: ${PROD:-unknown}"
if [[ "$SKIP_PRODUCT_CHECK" -eq 0 && "${PROD}" != "babylon" ]]; then
  echo "ERROR: Expected Fastboot product=babylon, got '${PROD:-unknown}'!" >&2
  echo "  Pass --skip-product-check only if you have manually verified the target device." >&2
  exit 1
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[4/4] Dry-run OK. Command that would run:"
  echo "  fastboot ${FB_ARGS[*]} boot \"$BOOT_IMG\""
  exit 0
fi

echo "[4/4] Booting macOS 27.3 in RAM (zero writes to boot_a / userdata)..."
fastboot "${FB_ARGS[@]}" boot "$BOOT_IMG"
