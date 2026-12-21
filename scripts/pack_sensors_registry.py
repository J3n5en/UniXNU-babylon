#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
r"""Pack stock Xiaomi MIX Fold 3 (babylon, SM8550) sensor registry files into a
deterministic flat RO archive (`sensors_registry.bin`, magic `OPDSNSR1`) and
optionally write its SHA-256 pin manifest.

Format (`OPDSNSR1`, little-endian):
  Header (16 bytes):
    char     magic[8]   = "OPDSNSR1"
    uint32_t count      = number of entries (sorted lexicographically by path)
    uint32_t totalBytes = total archive byte size
  Entry[count] (104 bytes each):
    char     path[96]   = NUL-terminated virtual relative path
    uint32_t offset     = byte offset from start of archive
    uint32_t size       = byte length of file payload
  Payload bytes (each entry starts at 4-byte aligned offset).

Capture from stock babylon Android (HyperOS 3 / Android 16, rooted/TWRP):
  mkdir -p .cache/sensors/babylon_vendor_configs/soc0
  adb shell "for f in soc_id hw_platform platform_subtype platform_subtype_id platform_version revision; do cat /sys/devices/soc0/\$f > /data/local/tmp/\$f; done"
  adb pull /data/local/tmp/soc_id .cache/sensors/babylon_vendor_configs/soc0/
  # (repeat for the other 5 soc0 files)
  adb pull /vendor/etc/sensors .cache/sensors/babylon_vendor_configs/vendor/etc/sensors
  adb pull /odm/etc/sensors .cache/sensors/babylon_vendor_configs/odm/etc/sensors 2>/dev/null || true
  adb pull /odm/etc/sensor .cache/sensors/babylon_vendor_configs/odm/etc/sensor 2>/dev/null || true
  adb pull /mnt/vendor/persist/sensors/registry .cache/sensors/babylon_vendor_configs/mnt/vendor/persist/sensors/registry
"""
from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAGIC = b"OPDSNSR1"
ENTRY_FMT = "<96sII"
ENTRY_SIZE = struct.calcsize(ENTRY_FMT)  # 104 bytes
HEADER_FMT = "<8sII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # 16 bytes

# SM8550 (kalama / Xiaomi MIX Fold 3 babylon) synthetic /sys/devices/soc0/* fallback values.
# Always prefer live-pulled files under <capture_root>/soc0/ when available.
SYNTHETIC_SOCINFO = {
    "socinfo/soc_id": b"519\n",
    "socinfo/hw_platform": b"MTP\n",
    "socinfo/platform_subtype": b"Unknown\n",
    "socinfo/platform_subtype_id": b"0\n",
    "socinfo/platform_version": b"65536\n",
    "socinfo/revision": b"2.0\n",
}


def _add_dir_files(entries: dict[str, bytes], src_dir: Path, vprefix: str) -> int:
    if not src_dir.is_dir():
        return 0
    added = 0
    for p in sorted(src_dir.iterdir()):
        if not p.is_file():
            continue
        vpath = f"{vprefix}{p.name}"
        if len(vpath.encode("utf-8")) >= 96:
            raise ValueError(f"Virtual path too long (>=96B): {vpath}")
        entries[vpath] = p.read_bytes()
        added += 1
    return added


def _first_existing_dir(candidates: list[Path]) -> Path | None:
    for c in candidates:
        if c.is_dir():
            return c
    return None


def collect_files(capture_root: Path) -> list[tuple[str, bytes]]:
    entries: dict[str, bytes] = {}

    # 1. /sys/devices/soc0/* (prefer live-pulled ground truth, fallback to SM8550 defaults)
    soc0_dir = capture_root / "soc0"
    for k, default_v in SYNTHETIC_SOCINFO.items():
        fname = k.split("/", 1)[1]
        p = soc0_dir / fname
        if p.is_file() and p.stat().st_size > 0:
            raw = p.read_bytes().replace(b"\r\n", b"\n")
            if not raw.endswith(b"\n"):
                raw += b"\n"
            entries[k] = raw
        else:
            entries[k] = default_v

    # 2. /vendor/etc/sensors/sns_reg_config (or sns_reg.conf) & /vendor/etc/sensors/config/*
    vendor_sns = _first_existing_dir([
        capture_root / "vendor/etc/sensors",
        capture_root / "vendor_sensors",
    ])
    if vendor_sns is None:
        raise FileNotFoundError(f"Missing vendor sensors dir under {capture_root}")
    reg_cfg = vendor_sns / "sns_reg_config"
    if not reg_cfg.is_file():
        alt = vendor_sns / "sns_reg.conf"
        if alt.is_file():
            reg_cfg = alt
        else:
            raise FileNotFoundError(f"Missing {reg_cfg}")
    entries["sensors/sns_reg.conf"] = reg_cfg.read_bytes()
    for p in sorted(vendor_sns.iterdir()):
        if not p.is_file() or p.name in ("sns_reg_config", "sns_reg.conf"):
            continue
        vpath = f"sensors/vendor/{p.name}"
        if len(vpath.encode("utf-8")) < 96:
            entries[vpath] = p.read_bytes()
    _add_dir_files(entries, vendor_sns / "config", "sensors/config/")

    # 2b. Optional Xiaomi / OEM ODM overlays: support both /odm/etc/sensors, /odm/etc/sensor, and raw odm_sensors/
    odm_sensors = _first_existing_dir([
        capture_root / "odm/etc/sensors",
        capture_root / "odm_sensors",
    ])
    if odm_sensors is not None:
        _add_dir_files(entries, odm_sensors, "odm/sensors/")
        _add_dir_files(entries, odm_sensors / "config", "odm/sensors/config/")

    odm_sensor = capture_root / "odm/etc/sensor"
    _add_dir_files(entries, odm_sensor, "odm/sensor/")
    _add_dir_files(entries, odm_sensor / "config", "odm/config/")

    # 3. /mnt/vendor/persist/sensors/* (top-level calibration & sensors_list.txt)
    persist_sensors = _first_existing_dir([
        capture_root / "mnt/vendor/persist/sensors",
        capture_root / "persist/sensors",
        capture_root / "persist_sensors_all",
    ])
    if persist_sensors is not None:
        _add_dir_files(entries, persist_sensors, "sensors/persist/")

    # 4. /mnt/vendor/persist/sensors/registry/{sns_reg_version, parsed_file_list.csv (optional)}
    persist_root = _first_existing_dir([
        capture_root / "mnt/vendor/persist/sensors/registry",
        capture_root / "persist/sensors/registry",
        capture_root / "persist_sensors_all/registry",
        capture_root / "persist_registry",
    ])
    if persist_root is None:
        raise FileNotFoundError(
            f"Missing persist sensors registry under {capture_root}"
        )
    ver_file = persist_root / "sns_reg_version"
    if not ver_file.is_file():
        raise FileNotFoundError(f"Missing {ver_file}")
    entries["sensors/regroot/sns_reg_version"] = ver_file.read_bytes()

    # Optional on babylon (HyperOS 3 SM8550 does not ship parsed_file_list.csv)
    for opt_name in ("parsed_file_list.csv", "file1", "file2"):
        p = persist_root / opt_name
        if p.is_file():
            entries[f"sensors/regroot/{opt_name}"] = p.read_bytes()

    # 5. Pre-parsed registry files under persist/sensors/registry/registry/*
    reg_dir = persist_root / "registry"
    if not reg_dir.is_dir():
        raise FileNotFoundError(f"Missing {reg_dir}")
    reg_count = _add_dir_files(entries, reg_dir, "sensors/registry/")
    if reg_count == 0:
        raise FileNotFoundError(f"No pre-parsed registry files found in {reg_dir}")

    return sorted(entries.items(), key=lambda kv: kv[0].encode("utf-8"))


def build_archive(items: list[tuple[str, bytes]]) -> bytes:
    count = len(items)
    data_start = HEADER_SIZE + count * ENTRY_SIZE
    cursor = (data_start + 3) & ~3

    table = bytearray()
    payload = bytearray()
    if cursor > data_start:
        payload.extend(b"\x00" * (cursor - data_start))

    for vpath, blob in items:
        path_b = vpath.encode("utf-8")
        if len(path_b) >= 96:
            raise ValueError(f"Virtual path too long (>=96B): {vpath}")
        table.extend(struct.pack(ENTRY_FMT, path_b, cursor, len(blob)))
        payload.extend(blob)
        cursor += len(blob)
        pad = (4 - (cursor & 3)) & 3
        if pad:
            payload.extend(b"\x00" * pad)
            cursor += pad

    total_bytes = HEADER_SIZE + len(table) + len(payload)
    assert total_bytes == cursor
    header = struct.pack(HEADER_FMT, MAGIC, count, total_bytes)
    return bytes(header) + bytes(table) + bytes(payload)


def print_sensor_hints(items: list[tuple[str, bytes]]) -> None:
    interesting = (
        "hinge", "fold", "hall", "orient", "accel",
        "als", "light", "lux", "rgb",
        "lsm", "icm", "bmi", "ak09", "tcs", "stk", "tsl",
    )
    matches = [vp for vp, _ in items if any(tok in vp.lower() for tok in interesting)]
    print(f"Detected {len(matches)} key sensor/hinge/hall/ALS/IMU registry entries (showing up to 30):")
    for vp in matches[:30]:
        print(f"  - {vp}")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Pack Xiaomi MIX Fold 3 (babylon / SM8550) sensor registry archive + .pins"
    )
    ap.add_argument(
        "--capture-root",
        type=Path,
        default=ROOT / ".cache/sensors/babylon_vendor_configs",
    )
    ap.add_argument(
        "--out",
        type=Path,
        default=ROOT / ".cache/sensors/sensors_registry.bin",
    )
    ap.add_argument(
        "--pins",
        type=Path,
        default=ROOT / "configs/sensors-registry.pins",
    )
    ap.add_argument("--write-pins", action="store_true", help="Write/update .pins manifest")
    ap.add_argument("--print-hints", action="store_true", help="List detected hinge/hall/IMU entries")
    args = ap.parse_args()

    items = collect_files(args.capture_root)
    blob = build_archive(items)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(blob)
    sha = hashlib.sha256(blob).hexdigest()
    print(f"Packed {len(items)} babylon sensor registry files -> {args.out} ({len(blob)} bytes, sha256={sha})")

    if args.print_hints:
        print_sensor_hints(items)

    if args.write_pins:
        args.pins.parent.mkdir(parents=True, exist_ok=True)
        pins_txt = (
            "# Xiaomi MIX Fold 3 (babylon / SM8550) ADSP SSC Sensor Registry Archive SHA-256 pin.\n"
            "#\n"
            "# Proprietary sensor calibration & registry blobs are NEVER committed to Git;\n"
            "# local builds pack them read-only from .cache/sensors/babylon_vendor_configs/ into\n"
            "# .cache/sensors/sensors_registry.bin via:\n"
            "#   python3 scripts/pack_sensors_registry.py --write-pins --print-hints\n"
            "#\n"
            f"# Contains {len(items)} files: sns_reg_config, vendor/odm sensor configs,\n"
            "# persist/sensors/registry pre-parsed entries, and soc0/*.\n"
            "#\n"
            "# <sha256>                                                          <bytes>  <filename>\n"
            f"{sha}  {len(blob)}  sensors_registry.bin\n"
        )
        args.pins.write_text(pins_txt)
        print(f"Wrote pin manifest -> {args.pins}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
