#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Grow or inspect a Xiaomi MIX Fold 3 (babylon) DBRDISK1 macOS Data seed.

Grows a smaller base DBRDISK1 seed (e.g. 2 GiB `base.dbr` or `.dbr.zst`) to a
chosen integer GiB size (3..1024 GiB) on macOS (`hdiutil` + `diskutil apfs`)
without `sudo` or kernel rebuilds, while preserving and verifying babylon's
fixed APFS Data volume UUID (`47C209D2-944C-496B-8FDA-26E47912A431`).

Note: APFS containers can only be grown (`target > logical`), never shrunk, and
changing Data seed size invalidates an existing SHNGDATA overlay (back up user
data before booting with `--init-data` / `data-reset=1`).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

PAGE = 4096
GIB = 1024**3
MIB = 1024**2
MAX_INPUT = 256 * 1024**2
MAX_LOGICAL = 1024**4
MAX_GIB = 1024
ZERO = bytes(1024**2)
PLAIN_HASH_LIMIT = 2 * GIB

# babylon macOS 27.3 (26C5035r) fixed Data volume UUID & userdata geometry
DEFAULT_VOLUME_UUID = "47C209D2-944C-496B-8FDA-26E47912A431"
DEFAULT_ROOT_IMAGE_MIB = 16900  # ~16.5 GiB SHNGROOT v2 (16.395 GiB actual + margin)
DEFAULT_RESERVE_MIB = 1024      # NativeUfs kDefaultReserveMiB (log + export reserve)
GUARD_BLOCKS = 1024             # NativeUfs 4 MiB guard between root image and Data store
BABYLON_USERDATA_FIRST_LBA = 3094592
BABYLON_USERDATA_LAST_LBA = 124322810


def dbr_regions(blob: bytes) -> tuple[int, list[tuple[int, memoryview]]]:
    if len(blob) < 32 or len(blob) > MAX_INPUT:
        raise ValueError("Packed input size out of bounds")
    magic, version, page, logical, count = struct.unpack_from("<8sIIQQ", blob)
    if (
        magic != b"DBRDISK1"
        or version != 1
        or page != PAGE
        or not (0 < logical <= MAX_LOGICAL)
        or (logical % PAGE) != 0
        or count > 65536
        or count > (len(blob) - 32) // 16
    ):
        raise ValueError("Invalid packed RAM disk header")
    cursor = 32 + 16 * count
    end = 0
    result: list[tuple[int, memoryview]] = []
    for _ in range(count):
        offset, length = struct.unpack_from("<QQ", blob, 32 + 16 * len(result))
        if (
            not length
            or ((offset | length) % PAGE) != 0
            or offset < end
            or offset > logical
            or length > logical - offset
            or length > len(blob) - cursor
        ):
            raise ValueError("Invalid packed RAM disk extent")
        result.append((offset, memoryview(blob)[cursor : cursor + length]))
        end = offset + length
        cursor += length
    if cursor != len(blob):
        raise ValueError("Trailing packed RAM disk bytes")
    return logical, result


def seed_identity(logical: int, extents: list[tuple[int, memoryview]]) -> str:
    digest = hashlib.sha256()
    digest.update(b"SHNGSEED2" + struct.pack("<Q", logical))
    for offset, data in extents:
        for at in range(0, len(data), PAGE):
            page = bytes(data[at : at + PAGE])
            if any(page):
                digest.update(struct.pack("<Q", (offset + at) // PAGE) + page)
    return digest.hexdigest()


def extract_volume_uuids(extents: list[tuple[int, memoryview]]) -> list[str]:
    found: set[str] = set()
    for _, data in extents:
        for at in range(0, len(data), PAGE):
            blk = data[at : at + PAGE]
            if blk[32:36] == b"APSB":
                found.add(str(uuid.UUID(bytes=bytes(blk[240:256]))).upper())
    return sorted(found)


def min_unixnu_bytes(
    logical_bytes: int,
    root_mib: int = DEFAULT_ROOT_IMAGE_MIB,
    reserve_mib: int = DEFAULT_RESERVE_MIB,
) -> int:
    """Minimum contiguous UFS space required by babylon NativeUfs.cpp (root + 4MiB guard + SHNGDATA + log)."""
    pages = logical_bytes // PAGE
    bitmap_blocks = (pages + 8 * PAGE - 1) // (8 * PAGE)
    root_bytes = root_mib * MIB
    guard_bytes = GUARD_BLOCKS * PAGE
    store_bytes = (1 + bitmap_blocks + pages) * PAGE
    return root_bytes + guard_bytes + store_bytes + reserve_mib * MIB


def recommended_root_lba(min_tail_bytes: int, last_lba: int = BABYLON_USERDATA_LAST_LBA) -> int:
    """1 MiB-aligned absolute 4 KiB LBA inside babylon userdata leaving ~1 GiB headroom."""
    tail_blocks = (min_tail_bytes + GIB + PAGE - 1) // PAGE
    raw_lba = last_lba + 1 - tail_blocks
    # Align down to 1 MiB (256 * 4 KiB blocks)
    return (raw_lba // 256) * 256


def read_maybe_zst(path: Path, scratch_dir: Path) -> bytes:
    if not path.is_file():
        sys.exit(f"ERROR: Seed not found: {path}")
    if path.suffix == ".zst" or path.read_bytes()[:4] == b"\x28\xb5\x2f\xfd":
        if not shutil.which("zstd"):
            sys.exit("ERROR: `zstd` is required to read .dbr.zst seeds")
        plain = scratch_dir / "input.dbr"
        subprocess.run(["zstd", "-d", "-f", "-q", str(path), "-o", str(plain)], check=True)
        return plain.read_bytes()
    return path.read_bytes()


def data_ranges(stream, logical: int):
    fd = stream.fileno()
    pos = 0
    while pos < logical:
        try:
            start = os.lseek(fd, pos, os.SEEK_DATA)
        except OSError:
            return
        end = min(os.lseek(fd, start, os.SEEK_HOLE), logical)
        yield start, end
        pos = end


def dbr_pack(source: Path, destination: Path) -> dict:
    logical = source.stat().st_size
    if not (0 < logical <= MAX_LOGICAL) or (logical % PAGE) != 0:
        raise ValueError("Raw input must be page aligned and at most 1 TiB")
    extents: list[tuple[int, bytearray]] = []
    total = 32
    large = logical > PLAIN_HASH_LIMIT
    with source.open("rb") as stream:
        def chunk_bases():
            for start, end in data_ranges(stream, logical):
                first = (start // len(ZERO)) * len(ZERO)
                for chunk_start in range(first, end, len(ZERO)):
                    yield chunk_start

        bases = chunk_bases() if large else range(0, logical, len(ZERO))
        last = -1
        for base in bases:
            if base <= last:
                continue
            last = base
            stream.seek(base)
            chunk = stream.read(min(len(ZERO), logical - base))
            if len(chunk) != min(len(ZERO), logical - base):
                raise ValueError("Raw input changed during packing")
            for at in range(0, len(chunk), PAGE):
                page = chunk[at : at + PAGE]
                if not any(page):
                    continue
                offset = base + at
                if extents and extents[-1][0] + len(extents[-1][1]) == offset:
                    extents[-1][1].extend(page)
                else:
                    extents.append((offset, bytearray(page)))
                    total += 16
                total += PAGE
                if total > MAX_INPUT or len(extents) > 65536:
                    raise ValueError("Nonzero input exceeds packed format bound")

    with destination.open("xb") as out:
        out.write(struct.pack("<8sIIQQ", b"DBRDISK1", 1, PAGE, logical, len(extents)))
        for offset, data in extents:
            out.write(struct.pack("<QQ", offset, len(data)))
        for _, data in extents:
            out.write(data)

    blob = destination.read_bytes()
    out_logical, out_extents = dbr_regions(blob)
    if out_logical != logical:
        raise ValueError("Packed logical size mismatch")
    return {
        "bytes": out_logical,
        "sha256": seed_identity(out_logical, out_extents) if large else hashlib.sha256(blob).hexdigest(),
        "encoded_bytes": len(blob),
        "encoded_sha256": hashlib.sha256(blob).hexdigest(),
        "volume_uuids": extract_volume_uuids(out_extents),
        "packed": True,
    }


def run(*args: str) -> str:
    try:
        return subprocess.run(args, check=True, capture_output=True, text=True).stdout
    except subprocess.CalledProcessError as err:
        sys.stderr.write(err.stdout or "")
        sys.stderr.write(err.stderr or "")
        raise


def attached_devices(attached: dict) -> tuple[str, str | None]:
    container_hint = "EF57347C-0000-11AA-AA11-00306543ECAC"
    physical, containers = set(), set()
    for entry in attached.get("system-entities", []):
        dev = entry.get("dev-entry", "")
        if not re.fullmatch(r"/dev/disk\d+", dev):
            continue
        if entry.get("content-hint", "").upper() == container_hint:
            containers.add(dev.removeprefix("/dev/"))
        else:
            physical.add(dev.removeprefix("/dev/"))
    if len(physical) != 1 or len(containers) > 1:
        sys.exit(f"Unexpected raw image attachment: physical={sorted(physical)}, containers={sorted(containers)}")
    return physical.pop(), next(iter(containers), None)


def wait_for_container(store: str, expected_uuid: str, timeout: float = 30.0, reference: str | None = None) -> str:
    deadline = time.monotonic() + timeout
    observed = "none"
    print(f"Waiting for APFS container (store={store}, uuid={expected_uuid})...", file=sys.stderr, flush=True)
    while True:
        try:
            listing = plistlib.loads(
                subprocess.check_output(
                    ["diskutil", "apfs", "list", "-plist", reference or store],
                    timeout=min(10, max(0.1, deadline - time.monotonic())),
                )
            )
            containers = listing.get("Containers", [])
            matches = [
                e for e in containers
                if any(p.get("DeviceIdentifier") == store for p in e.get("PhysicalStores", []))
            ]
            if len(matches) > 1:
                sys.exit(f"Multiple APFS containers claim physical store {store}")
            if matches:
                entry = matches[0]
                if entry.get("APFSContainerUUID", "").lower() != expected_uuid.lower():
                    sys.exit(
                        f"APFS UUID mismatch on {store}: expected {expected_uuid}, "
                        f"found {entry.get('APFSContainerUUID', 'missing')}"
                    )
                return entry["ContainerReference"]
            observed = ", ".join(
                f"{e.get('ContainerReference', '?')}:"
                + "/".join(p.get("DeviceIdentifier", "?") for p in e.get("PhysicalStores", []))
                for e in containers
            ) or "none"
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as err:
            observed = f"diskutil query failed ({type(err).__name__})"
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            sys.exit(
                f"No APFS container found on {store} after {timeout}s "
                f"(expected {expected_uuid}; observed {observed})"
            )
        time.sleep(min(0.5, remaining))


def inspect_seed(path: Path, expected_uuid: str, root_mib: int, reserve_mib: int) -> int:
    with tempfile.TemporaryDirectory(prefix="babylon-seed-inspect-") as td:
        blob = read_maybe_zst(path, Path(td))
    logical, extents = dbr_regions(blob)
    uuids = extract_volume_uuids(extents)
    if expected_uuid:
        want = expected_uuid.strip().upper()
        if want not in uuids:
            sys.exit(f"ERROR: Volume UUID mismatch: expected {want}, found {uuids}")
    min_b = min_unixnu_bytes(logical, root_mib=root_mib, reserve_mib=reserve_mib)
    rec_lba = recommended_root_lba(min_b)
    android_max_gib = round((rec_lba - BABYLON_USERDATA_FIRST_LBA) * PAGE / GIB, 2)
    report = {
        "path": str(path),
        "logical_bytes": logical,
        "logical_gib": round(logical / GIB, 4),
        "encoded_bytes": len(blob),
        "encoded_sha256": hashlib.sha256(blob).hexdigest(),
        "seed_sha256": seed_identity(logical, extents) if logical > PLAIN_HASH_LIMIT else hashlib.sha256(blob).hexdigest(),
        "volume_uuids": uuids,
        "min_tail_bytes": min_b,
        "min_tail_gib": round(min_b / GIB, 4),
        "recommended_root_lba": rec_lba,
        "max_android_f2fs_gib": android_max_gib,
    }
    print(json.dumps(report, indent=2))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--gib", type=int, default=None, help="Target APFS container size in whole GiB (3..1024)")
    ap.add_argument("--inspect", type=Path, default=None, help="Read-only inspect & validate a .dbr[.zst] seed")
    ap.add_argument(
        "--expected-uuid",
        default=DEFAULT_VOLUME_UUID,
        help=f"Required APFS Data volume UUID (default: {DEFAULT_VOLUME_UUID}; empty to skip)",
    )
    ap.add_argument("--root-mib", type=int, default=DEFAULT_ROOT_IMAGE_MIB, help="SHNGROOT image size in MiB (default: 16900)")
    ap.add_argument("--reserve-mib", type=int, default=DEFAULT_RESERVE_MIB, help="Log reserve in MiB (default: 1024)")
    ap.add_argument("base", type=Path, nargs="?", help="Input base seed (.dbr or .dbr.zst)")
    ap.add_argument("output", type=Path, nargs="?", help="Output packed .dbr path (must not already exist)")
    args = ap.parse_args()

    if args.inspect is not None:
        return inspect_seed(args.inspect, args.expected_uuid, args.root_mib, args.reserve_mib)

    if args.gib is None or args.base is None or args.output is None:
        ap.error("growing requires --gib N BASE OUTPUT (or use --inspect FILE)")

    if platform.system() != "Darwin":
        sys.exit("ERROR: grow_data_seed.py requires macOS (`hdiutil` and `diskutil apfs resizeContainer`).")
    if args.output.exists():
        sys.exit(f"ERROR: Refuse to overwrite existing file: {args.output}")
    if not (3 <= args.gib <= MAX_GIB):
        sys.exit(f"ERROR: --gib {args.gib} is outside allowed range 3..{MAX_GIB}")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="babylon-seed-grow-", dir=args.output.parent) as scratch:
        scratch_p = Path(scratch)
        blob = read_maybe_zst(args.base, scratch_p)
        logical, extents = dbr_regions(blob)
        target = args.gib * GIB
        if target <= logical:
            sys.exit(
                f"ERROR: Input seed is already {logical // GIB} GiB; target must be larger than {logical // GIB} GiB.\n"
                "Always start from a smaller base seed (e.g. 2 GiB base.dbr)."
            )

        raw = scratch_p / "seed.raw"
        with raw.open("wb") as fh:
            fh.truncate(target)
            for offset, data in extents:
                fh.seek(offset)
                fh.write(data)
        with raw.open("rb") as fh:
            header = fh.read(PAGE)
        if header[32:36] != b"NXSB":
            sys.exit("ERROR: Input seed does not start with an APFS container (NXSB)")
        container_uuid = str(uuid.UUID(bytes=header[72:88]))

        attached = plistlib.loads(
            run(
                "hdiutil", "attach",
                "-imagekey", "diskimage-class=CRawDiskImage",
                "-nomount", "-nobrowse", "-plist",
                str(raw),
            ).encode()
        )
        store, reference = attached_devices(attached)
        try:
            container = wait_for_container(store, container_uuid, reference=reference)
            print(f"Growing APFS container {container} to {args.gib} GiB...", file=sys.stderr, flush=True)
            run("diskutil", "apfs", "resizeContainer", container, "0")
        finally:
            subprocess.run(["hdiutil", "detach", store, "-force"], capture_output=True)

        with raw.open("rb") as fh:
            header = fh.read(PAGE)
        if header[32:36] != b"NXSB":
            sys.exit("ERROR: Grown image lost APFS container header (NXSB)")
        if str(uuid.UUID(bytes=header[72:88])) != container_uuid:
            sys.exit("ERROR: Grown image APFS container UUID changed unexpectedly")
        block_size = int.from_bytes(header[36:40], "little")
        blocks = int.from_bytes(header[40:48], "little")
        if block_size != PAGE or blocks * block_size > target or blocks * block_size < target - 64 * MIB:
            sys.exit(f"ERROR: Grown container is {blocks * block_size} B, expected ~{target} B")

        meta = dbr_pack(raw, args.output)
        if args.expected_uuid:
            want = args.expected_uuid.strip().upper()
            if want not in meta["volume_uuids"]:
                args.output.unlink(missing_ok=True)
                sys.exit(
                    f"ERROR: Volume UUID verification failed: expected {want}, found {meta['volume_uuids']}"
                )

    min_b = min_unixnu_bytes(target, root_mib=args.root_mib, reserve_mib=args.reserve_mib)
    rec_lba = recommended_root_lba(min_b)
    report = {
        "base": str(args.base),
        "output": str(args.output),
        "gib": args.gib,
        "container_bytes": blocks * block_size,
        "min_tail_bytes": min_b,
        "min_tail_gib": round(min_b / GIB, 4),
        "recommended_root_lba": rec_lba,
        "max_android_f2fs_gib": round((rec_lba - BABYLON_USERDATA_FIRST_LBA) * PAGE / GIB, 2),
        **meta,
    }
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
