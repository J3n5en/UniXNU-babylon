#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Xiaomi MIX Fold 3 (babylon) — Pure Read-Only Prerequisite & Readiness Checker.
#
# Safety guarantee: 100% READ-ONLY. Never flashes, erases, formats, or writes
# to any device partition, GPT sector, or system setting.
set -uo pipefail

BOARD_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="${UNIXNU_DIR:-$(cd "${BOARD_ROOT}/../UniXNU" && pwd)}"
OS_PROFILE="${OS_PROFILE:-macos-27.3-26C5035r}"
OUT_BASE="${UNIXNU_DIR}/out/babylon/${OS_PROFILE}/sheng_macos"
BOOT_IMG="${OUT_BASE}/boot/boot.img"
BOOT_JSON="${OUT_BASE}/boot/boot.json"
INPUTS_JSON="${OUT_BASE}/runtime/inputs.json"

SERIAL="${BABYLON_SERIAL:-}"
ROOT_LBA=92224000
LAST_LBA=124322810
DATA_GIB=96
DEFAULT_DATA_UUID="47C209D2-944C-496B-8FDA-26E47912A431"
SEED_FILE=""
OFFLINE=0

PASS_CNT=0
WARN_CNT=0
FAIL_CNT=0

usage() {
  cat <<'EOF'
Usage: bash scripts/check_prereqs.sh [options]

Options:
  --serial SERIAL   Expected Fastboot/ADB serial (default: auto-pick or BABYLON_SERIAL)
  --data-gib N      Target Data volume size in GiB (default: 96)
  --root-lba LBA    Expected SHNGROOT 4 KiB LBA on userdata (default: 92224000)
  --seed FILE       Validate a custom DBRDISK1 .dbr[.zst] seed against babylon UUID
  --offline         Skip USB fastboot/adb device probing (host & artifacts only)
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial)   SERIAL="${2:-}"; shift 2 ;;
    --data-gib) DATA_GIB="${2:-}"; shift 2 ;;
    --root-lba) ROOT_LBA="${2:-}"; shift 2 ;;
    --seed)     SEED_FILE="${2:-}"; shift 2 ;;
    --offline)  OFFLINE=1; shift ;;
    -h|--help)  usage; exit 0 ;;
    *)          echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

ok()   { printf "  \033[1;32m[PASS]\033[0m %s\n" "$1"; PASS_CNT=$((PASS_CNT + 1)); }
warn() { printf "  \033[1;33m[WARN]\033[0m %s\n" "$1"; WARN_CNT=$((WARN_CNT + 1)); }
fail() { printf "  \033[1;31m[FAIL]\033[0m %s\n" "$1"; FAIL_CNT=$((FAIL_CNT + 1)); }
info() { printf "  \033[1;36m[INFO]\033[0m %s\n" "$1"; }

run_with_timeout() {
  local sec="$1"; shift
  if command -v timeout >/dev/null 2>&1; then
    timeout "${sec}" "$@"
  elif command -v gtimeout >/dev/null 2>&1; then
    gtimeout "${sec}" "$@"
  else
    python3 -c '
import subprocess, sys
t = float(sys.argv[1])
try:
    sys.exit(subprocess.run(sys.argv[2:], timeout=t).returncode)
except subprocess.TimeoutExpired:
    sys.exit(124)
' "$sec" "$@"
  fi
}

echo "========================================================================"
echo "  Xiaomi MIX Fold 3 (babylon) macOS 27.3 — 只读前置体检 (Read-Only)"
echo "========================================================================"

echo ""
echo "[1/3] 宿主机工具与构建产物校验"
for bin in python3 fastboot mcopy mtype clang++; do
  if command -v "$bin" >/dev/null 2>&1; then
    ok "已安装 ${bin}: $(command -v "$bin")"
  else
    fail "缺少工具 ${bin}（macOS 可运行: brew install mtools android-platform-tools）"
  fi
done

for opt in adb zstd; do
  if command -v "$opt" >/dev/null 2>&1; then
    ok "已安装 ${opt}: $(command -v "$opt")"
  else
    warn "未检测到可选工具 ${opt}"
  fi
done

if [[ -f "$BOOT_IMG" && -f "$BOOT_JSON" ]]; then
  ACTUAL_SHA="$(shasum -a 256 "$BOOT_IMG" | awk '{print $1}')"
  EXPECT_SHA="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("image_sha256",""))' "$BOOT_JSON")"
  IMG_SZ="$(wc -c < "$BOOT_IMG" | tr -d ' ')"
  if [[ "$ACTUAL_SHA" == "$EXPECT_SHA" && "$IMG_SZ" -le 202375168 ]]; then
    ok "boot.img 校验通过 (${IMG_SZ} B <= 202,375,168 B, sha256=${ACTUAL_SHA:0:16}...)"
  else
    fail "boot.img 与 boot.json 校验不一致或超过大小上限 (${IMG_SZ} B)"
  fi
else
  warn "尚未构建 boot.img（运行 bash scripts/build_and_audit.sh 生成）"
fi

if [[ -f "$INPUTS_JSON" ]]; then
  GOT_UUID="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("data_volume_uuid","").upper())' "$INPUTS_JSON")"
  if [[ "$GOT_UUID" == "$DEFAULT_DATA_UUID" ]]; then
    ok "runtime Data Volume UUID 匹配: ${GOT_UUID}"
  else
    fail "runtime Data Volume UUID 漂移: got=${GOT_UUID} expect=${DEFAULT_DATA_UUID}"
  fi
fi

if [[ -n "$SEED_FILE" ]]; then
  if python3 "${BOARD_ROOT}/scripts/grow_data_seed.py" --inspect "$SEED_FILE" --expected-uuid "$DEFAULT_DATA_UUID" >/dev/null 2>&1; then
    ok "自定义种子校验通过: $(basename "$SEED_FILE") (UUID=${DEFAULT_DATA_UUID})"
  else
    fail "自定义种子校验失败: $SEED_FILE"
  fi
fi

# Check dual-boot tail capacity arithmetic (root_lba .. last_lba)
read -r TAIL_GIB MIN_TAIL_GIB FIT_OK <<< "$(python3 - "$ROOT_LBA" "$LAST_LBA" "$DATA_GIB" <<'PY'
import sys
root_lba, last_lba, data_gib = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
GIB = 1024**3
tail = (last_lba - root_lba + 1) * 4096
pages = data_gib * GIB // 4096
bb = (pages + 32767) // 32768
# 16.5 GiB root image + 4 MiB guard + SHNGDATA window + 1 GiB log reserve
need = int(16.5 * GIB) + (4 << 20) + (1 + bb + pages) * 4096 + GIB
print(f"{tail / GIB:.2f} {need / GIB:.2f} {1 if tail >= need else 0}")
PY
)"
if [[ "$FIT_OK" -eq 1 ]]; then
  ok "双系统尾部分区余量充足: root_lba=${ROOT_LBA} 起共 ${TAIL_GIB} GiB (需 >= ${MIN_TAIL_GIB} GiB 容纳 ${DATA_GIB} GiB Data)"
else
  fail "双系统尾部分区不足: ${TAIL_GIB} GiB < ${MIN_TAIL_GIB} GiB (无法容纳 ${DATA_GIB} GiB Data)"
fi

echo ""
echo "[2/3] 实机连接状态探测（只读，不阻塞）"
DETECTED_MODE="none"

if [[ "$OFFLINE" -eq 1 ]]; then
  info "已指定 --offline，跳过 USB Fastboot / ADB 实机探测"
elif command -v fastboot >/dev/null 2>&1; then
  FB_DEVS="$(run_with_timeout 4 fastboot devices 2>/dev/null | awk 'NF >= 2 {print $0}' || true)"
  if [[ -n "$FB_DEVS" ]]; then
    DETECTED_MODE="fastboot"
    ok "检测到 Fastboot 设备: ${FB_DEVS}"
    FB_FLAG=()
    [[ -n "$SERIAL" ]] && FB_FLAG=(-s "$SERIAL")
    FB_PROD="$(run_with_timeout 4 fastboot "${FB_FLAG[@]}" getvar product 2>&1 | awk -F': ' '/product:/ {print $2; exit}' | tr -d '\r' || true)"
    FB_UNLOCK="$(run_with_timeout 4 fastboot "${FB_FLAG[@]}" getvar unlocked 2>&1 | awk -F': ' '/unlocked:/ {print $2; exit}' | tr -d '\r' || true)"
    if [[ "$FB_PROD" == "babylon" ]]; then
      ok "Fastboot product = babylon（确认为 Xiaomi MIX Fold 3）"
    elif [[ -n "$FB_PROD" ]]; then
      fail "Fastboot product = '${FB_PROD}'（非 babylon！）"
    else
      warn "无法读取 fastboot product"
    fi
    if [[ "$FB_UNLOCK" == "yes" ]]; then
      ok "Bootloader 已解锁 (unlocked=yes)"
    elif [[ -n "$FB_UNLOCK" ]]; then
      fail "Bootloader 状态 unlocked=${FB_UNLOCK}"
    fi
  fi
fi

if [[ "$OFFLINE" -eq 0 && "$DETECTED_MODE" == "none" ]] && command -v adb >/dev/null 2>&1; then
  ADB_DEVS="$(run_with_timeout 4 adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}' || true)"
  if [[ -n "$ADB_DEVS" ]]; then
    DETECTED_MODE="adb"
    ok "检测到 Android ADB 设备: ${ADB_DEVS}"
    DEV="$(adb shell getprop ro.product.device 2>/dev/null | tr -d '\r' || true)"
    LOCKED="$(adb shell getprop ro.boot.flash.locked 2>/dev/null | tr -d '\r' || true)"
    if [[ "$DEV" == "babylon" ]]; then
      ok "机型核验通过: ro.product.device=babylon"
    else
      fail "机型不匹配: ro.product.device=${DEV:-?}"
    fi
    if [[ "$LOCKED" == "0" ]]; then
      ok "Bootloader 已解锁 (ro.boot.flash.locked=0)"
    else
      fail "Bootloader 未解锁 (ro.boot.flash.locked=${LOCKED:-?})"
    fi

    if adb shell su -c "id" 2>/dev/null | grep -q "uid=0"; then
      ok "ADB Root 可用（执行只读 userdata 魔数巡检）"
      UD_FIRST=3094592
      REL_ROOT=$((ROOT_LBA - UD_FIRST))
      ROOT_MAGIC="$(adb shell su -c "dd if=/dev/block/by-name/userdata bs=4096 skip=${REL_ROOT} count=1 2>/dev/null | head -c 8 | tr -cd 'A-Za-z0-9'" 2>/dev/null | tr -d '\r' || true)"
      if [[ "$ROOT_MAGIC" == "SHNGROOT" ]]; then
        ok "userdata @ LBA ${ROOT_LBA} 检测到 SHNGROOT 根系统镜像"
      else
        warn "userdata @ LBA ${ROOT_LBA} 未命中 SHNGROOT（当前: '${ROOT_MAGIC:-empty}'）"
      fi
    else
      info "未检测到 ADB Root，跳过 userdata 尾部只读魔数巡检"
    fi
  fi
fi

if [[ "$OFFLINE" -eq 0 && "$DETECTED_MODE" == "none" ]]; then
  info "当前未检测到 USB Fastboot / ADB 设备（若手机正在运行 macOS，可通过 Wi-Fi SSH 访问）"
fi

echo ""
echo "[3/3] 体检结果汇总"
echo "------------------------------------------------------------------------"
printf "  PASS: %d  |  WARN: %d  |  FAIL: %d\n" "$PASS_CNT" "$WARN_CNT" "$FAIL_CNT"
echo "------------------------------------------------------------------------"
if [[ "$FAIL_CNT" -gt 0 ]]; then
  echo "  结论：存在 FAIL 项，请先修复后再引导！"
  exit 1
fi
echo "  结论：前置体检通过。"
exit 0
