#!/usr/bin/env python3
"""Dual-boot ANDROID! v4 boot image packer / verifier / unpacker for Xiaomi MIX Fold 3 (babylon).

Combines:
  [0 .. selector_off)            Stock HyperOS ARM64 kernel (zero-padded to orig image_size = 0x2E00000)
                                 with ONLY code1 (+0x4 -> B selector) and image_size (+0x10) patched
  [selector_off .. +0x4000)      Zero-relocation AArch64 babylon-selector + 64B BSL1 metadata header
  [uefi_off .. ramdisk_off)      BootShim + SILICIUM_UEFI.fd (aligned to 4 KiB)
  [ramdisk_off .. total_end)     Packed UNXNFAT1 macOS ramdisk

boot.ramdisk_size is strictly 0 so stock HyperOS never sees the macOS ramdisk.
When booting UEFI (macOS), babylon-selector patches FDT /chosen/linux,initrd-{start,end}
in-place AND populates the 0xA70FF000 UNXNRDK1 mailbox.

Supports:
  pack    (--stock-boot ... --fd ... --ramdisk ... -o OUT [--verify])
  verify  (--verify IMG [--stock-boot STOCK])
  unpack  (--unpack IMG --out-kernel OUT) -> byte-identical stock HyperOS kernel!
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

BOOT_PARTITION_LIMIT = 192 * 1024 * 1024  # babylon boot_a / boot_b = 192 MiB
PAGE_SIZE = 4096
V4_HEADER_SIZE = 1584
SELECTOR_SLOT_BYTES = 0x4000  # 16 KiB reserved for selector code + 4 KiB private stack
BSL1_MAGIC = 0x314C5342       # "BSL1"


def align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def encode_aarch64_b(from_off: int, to_off: int) -> int:
    delta = to_off - from_off
    if (delta & 3) != 0:
        raise ValueError(f"branch delta not 4-byte aligned: {delta:#x}")
    imm26 = delta >> 2
    if not (-(1 << 25) <= imm26 < (1 << 25)):
        raise ValueError(f"branch delta out of +-128 MiB range: {delta:#x}")
    return 0x14000000 | (imm26 & 0x03FFFFFF)


def decode_aarch64_b(insn: int) -> int:
    if (insn >> 26) != 0x05:
        raise ValueError(f"not an unconditional AArch64 B instruction: {insn:#010x}")
    imm26 = insn & 0x03FFFFFF
    if imm26 & (1 << 25):
        imm26 -= 1 << 26
    return imm26 * 4


def parse_boot_v4(data: bytes) -> dict:
    if len(data) < PAGE_SIZE or data[:8] != b"ANDROID!":
        raise ValueError("not an ANDROID! boot image")
    ksize, rsize, os_ver, hdr_size = struct.unpack_from("<4I", data, 8)
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver != 4 or hdr_size != V4_HEADER_SIZE:
        raise ValueError(f"expected boot header v4 (1584 B), got v{hdr_ver} ({hdr_size} B)")
    cmdline = data[44 : 44 + 1536].split(b"\x00", 1)[0].decode("ascii", errors="replace")
    sig_size = struct.unpack_from("<I", data, 1580)[0]
    if PAGE_SIZE + ksize > len(data):
        raise ValueError("truncated kernel inside boot image")
    return {
        "kernel_size": ksize,
        "ramdisk_size": rsize,
        "os_version": os_ver,
        "header_size": hdr_size,
        "header_version": hdr_ver,
        "cmdline": cmdline,
        "signature_size": sig_size,
        "kernel": data[PAGE_SIZE : PAGE_SIZE + ksize],
    }


def build_boot_v4(kernel: bytes, os_version: int = 0, cmdline: str = "") -> bytes:
    if len(cmdline.encode("ascii")) >= 1536:
        raise ValueError("cmdline exceeds 1535 bytes")
    hdr = bytearray(PAGE_SIZE)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<4I", hdr, 8, len(kernel), 0, os_version, V4_HEADER_SIZE)
    struct.pack_into("<I", hdr, 40, 4)  # header_version = 4
    cmd_bytes = cmdline.encode("ascii")
    hdr[44 : 44 + len(cmd_bytes)] = cmd_bytes
    struct.pack_into("<I", hdr, 1580, 0)  # signature_size = 0
    k_padded_len = align_up(len(kernel), PAGE_SIZE)
    out = bytes(hdr) + kernel + (b"\x00" * (k_padded_len - len(kernel)))
    if len(out) > BOOT_PARTITION_LIMIT:
        raise ValueError(f"packed boot image ({len(out)} B) exceeds 192 MiB boot_a/boot_b partition!")
    return out


def find_llvm_tool(name: str) -> str:
    candidates = [
        f"/opt/homebrew/opt/llvm/bin/{name}",
        str(Path(__file__).resolve().parents[2] / "uefi-toolchain" / name),
        shutil.which(name) or "",
    ]
    for c in candidates:
        if c and Path(c).is_file():
            return c
    raise FileNotFoundError(f"required tool not found: {name}")


def compile_selector(selector_dir: Path, scratch: Path) -> bytes:
    clang = find_llvm_tool("clang")
    ld_lld = find_llvm_tool("ld.lld")
    objcopy = find_llvm_tool("llvm-objcopy")

    entry_o = scratch / "selector_entry.o"
    main_o = scratch / "selector.o"
    elf = scratch / "selector.elf"
    raw = scratch / "selector.bin"

    common_flags = [
        "--target=aarch64-none-elf",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-pic",
        "-fno-pie",
        "-mgeneral-regs-only",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Os",
    ]
    subprocess.check_call([clang, *common_flags, "-c", str(selector_dir / "selector_entry.S"), "-o", str(entry_o)])
    subprocess.check_call([clang, *common_flags, "-c", str(selector_dir / "selector.c"), "-o", str(main_o)])
    subprocess.check_call(
        [
            ld_lld,
            "-nostdlib",
            "--no-dynamic-linker",
            "-T",
            str(selector_dir / "selector.ld"),
            str(entry_o),
            str(main_o),
            "-o",
            str(elf),
        ]
    )
    subprocess.check_call([objcopy, "-O", "binary", str(elf), str(raw)])
    data = raw.read_bytes()
    # Verify ELF memory footprint (including .bss.stack) fits inside SELECTOR_SLOT_BYTES
    readelf = find_llvm_tool("llvm-readelf")
    secs = subprocess.check_output([readelf, "-S", str(elf)], text=True)
    # Check total size via nm _sel_stack_top
    nm = find_llvm_tool("llvm-nm")
    syms = subprocess.check_output([nm, "-n", str(elf)], text=True)
    top = 0
    for line in syms.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] == "_sel_stack_top":
            top = int(parts[0], 16)
    if top == 0 or top > SELECTOR_SLOT_BYTES or len(data) > SELECTOR_SLOT_BYTES:
        raise RuntimeError(f"selector exceeds {SELECTOR_SLOT_BYTES:#x} B (bin={len(data):#x}, stack_top={top:#x})\n{secs}")
    magic = struct.unpack_from("<I", data, 4)[0]
    if magic != BSL1_MAGIC:
        raise RuntimeError(f"selector magic mismatch: {magic:#010x}")
    return data


def compile_bootshim(uefi_dir: Path, fd_base: int, fd_size: int, scratch: Path) -> bytes:
    clang = find_llvm_tool("clang")
    objcopy = find_llvm_tool("llvm-objcopy")
    nm = find_llvm_tool("llvm-nm")
    src = uefi_dir / "BootShim/BootShim.S"
    obj = scratch / "shim.o"
    out = scratch / "shim.bin"
    subprocess.check_call(
        [
            clang,
            "--target=aarch64-none-elf",
            "-c",
            f"-DFD_BASE={fd_base}",
            f"-DFD_SIZE={fd_size}",
            "-DREQUIRES_KERNEL_HEADER=1",
            str(src),
            "-o",
            str(obj),
        ]
    )
    subprocess.check_call([objcopy, "-O", "binary", str(obj), str(out)])
    shim = out.read_bytes()
    syms = subprocess.check_output([nm, "-n", str(obj)], text=True)
    payload_off = next((int(l.split()[0], 16) for l in syms.splitlines() if l.endswith(" _Payload")), None)
    if payload_off != len(shim) or shim[56:60] != b"ARM\x64":
        raise RuntimeError("BootShim layout verification failed")
    return shim


def pack_dualboot(
    stock_boot_path: Path,
    selector_dir: Path,
    uefi_dir: Path,
    fd_path: Path,
    ramdisk_path: Path,
    out_path: Path,
    fd_base: int = 0xA7100000,
    fd_size: int = 0x300000,
) -> dict:
    stock = parse_boot_v4(stock_boot_path.read_bytes())
    stock_kernel = stock["kernel"]
    if len(stock_kernel) < 64 or stock_kernel[56:60] != b"ARM\x64":
        raise ValueError("stock boot kernel lacks ARM64 magic")
    orig_code0, orig_code1, orig_text_off, orig_image_size, orig_flags = struct.unpack_from("<IIQQQ", stock_kernel, 0)
    decode_aarch64_b(orig_code1)  # ensure stock code1 is an unconditional AArch64 branch

    fd_bytes = fd_path.read_bytes()
    if len(fd_bytes) != fd_size:
        raise ValueError(f"FD size {len(fd_bytes):#x} != expected {fd_size:#x}")

    ramdisk_bytes = ramdisk_path.read_bytes()
    if ramdisk_bytes[:8] != b"UNXNFAT1":
        raise ValueError("ramdisk must be a packed UNXNFAT1 uefi-chunks blob")

    with tempfile.TemporaryDirectory(prefix="pack-dualboot-") as tmp:
        scratch = Path(tmp)
        selector_bin = bytearray(compile_selector(selector_dir, scratch))
        shim_bytes = compile_bootshim(uefi_dir, fd_base, fd_size, scratch)

    # Place selector right after max(orig_image_size, len(stock_kernel)), aligned to 4 KiB
    selector_off = align_up(max(orig_image_size, len(stock_kernel)), PAGE_SIZE)
    uefi_rel_off = SELECTOR_SLOT_BYTES
    uefi_blob = shim_bytes + fd_bytes
    ramdisk_rel_off = align_up(uefi_rel_off + len(uefi_blob), PAGE_SIZE)
    total_kernel_len = align_up(selector_off + ramdisk_rel_off + len(ramdisk_bytes), PAGE_SIZE)
    new_image_size = align_up(total_kernel_len, 0x10000)

    # Patch selector BSL1 header fields (+0x08..+0x38)
    struct.pack_into(
        "<IIQQQQQ",
        selector_bin,
        8,
        orig_code1,
        orig_image_size,
        selector_off,
        uefi_rel_off,
        ramdisk_rel_off,
        len(ramdisk_bytes),
        len(stock_kernel),
    )

    combined = bytearray(total_kernel_len)
    combined[0 : len(stock_kernel)] = stock_kernel
    # Patch ONLY code1 (+0x04) and image_size (+0x10) in ARM64 header
    patched_code1 = encode_aarch64_b(4, selector_off)
    struct.pack_into("<I", combined, 4, patched_code1)
    struct.pack_into("<Q", combined, 16, new_image_size)
    # Place selector, BootShim+UEFI, and UNXNFAT1 ramdisk
    combined[selector_off : selector_off + len(selector_bin)] = selector_bin
    u_start = selector_off + uefi_rel_off
    combined[u_start : u_start + len(uefi_blob)] = uefi_blob
    r_start = selector_off + ramdisk_rel_off
    combined[r_start : r_start + len(ramdisk_bytes)] = ramdisk_bytes

    boot_img = build_boot_v4(bytes(combined), os_version=stock["os_version"], cmdline=stock["cmdline"])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(boot_img)

    return {
        "output": str(out_path),
        "image_bytes": len(boot_img),
        "image_sha256": sha256_bytes(boot_img),
        "stock_kernel_sha256": sha256_bytes(stock_kernel),
        "selector_off": selector_off,
        "uefi_off": u_start,
        "ramdisk_off": r_start,
        "ramdisk_bytes": len(ramdisk_bytes),
        "new_image_size": new_image_size,
        "fd_sha256": sha256_bytes(fd_bytes),
    }


def unpack_kernel(dualboot_path: Path, out_kernel_path: Path | None = None) -> tuple[bytes, dict]:
    info = parse_boot_v4(dualboot_path.read_bytes())
    if info["ramdisk_size"] != 0:
        raise ValueError(f"dualboot image MUST have ramdisk_size == 0, got {info['ramdisk_size']}")
    k = info["kernel"]
    if len(k) < 64 or k[56:60] != b"ARM\x64":
        raise ValueError("dualboot kernel missing ARM64 magic")
    code1 = struct.unpack_from("<I", k, 4)[0]
    selector_off = 4 + decode_aarch64_b(code1)
    if selector_off < 64 or selector_off + 64 > len(k):
        raise ValueError(f"selector offset out of bounds: {selector_off:#x}")
    magic = struct.unpack_from("<I", k, selector_off + 4)[0]
    if magic != BSL1_MAGIC:
        raise ValueError(f"BSL1 magic missing at {selector_off:#x}: {magic:#010x}")
    (
        orig_code1,
        orig_image_size,
        hdr_sel_off,
        uefi_rel_off,
        ramdisk_rel_off,
        ramdisk_size,
        orig_kernel_size,
    ) = struct.unpack_from("<IIQQQQQ", k, selector_off + 8)
    if hdr_sel_off != selector_off:
        raise ValueError(f"selector_offset mismatch: header={hdr_sel_off:#x} branch={selector_off:#x}")
    if orig_kernel_size < 64 or orig_kernel_size > selector_off:
        raise ValueError(f"invalid orig_kernel_size: {orig_kernel_size}")

    u_start = selector_off + uefi_rel_off
    r_start = selector_off + ramdisk_rel_off
    if k[u_start + 56 : u_start + 60] != b"ARM\x64":
        raise ValueError("BootShim ARM64 magic missing inside dualboot image")
    if k[r_start : r_start + 8] != b"UNXNFAT1":
        raise ValueError("UNXNFAT1 ramdisk magic missing inside dualboot image")
    if r_start + ramdisk_size > len(k):
        raise ValueError("embedded UNXNFAT1 ramdisk truncated")

    restored = bytearray(k[:orig_kernel_size])
    struct.pack_into("<I", restored, 4, orig_code1)
    struct.pack_into("<Q", restored, 16, orig_image_size)
    restored_bytes = bytes(restored)
    if out_kernel_path is not None:
        out_kernel_path.parent.mkdir(parents=True, exist_ok=True)
        out_kernel_path.write_bytes(restored_bytes)

    meta = {
        "selector_off": selector_off,
        "uefi_off": u_start,
        "ramdisk_off": r_start,
        "ramdisk_size": ramdisk_size,
        "orig_kernel_size": orig_kernel_size,
        "restored_kernel_sha256": sha256_bytes(restored_bytes),
    }
    return restored_bytes, meta


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stock-boot", type=Path, help="Original stock boot_a.img (ANDROID! v4)")
    ap.add_argument("--selector-dir", type=Path, default=Path(__file__).resolve().parents[1] / "firmware/selector")
    ap.add_argument("--uefi-dir", type=Path, default=Path(__file__).resolve().parents[2] / "uefi-sheng")
    ap.add_argument("--fd", type=Path, help="SILICIUM_UEFI.fd (3 MiB)")
    ap.add_argument("--ramdisk", type=Path, help="Packed UNXNFAT1 uefi-chunks ramdisk")
    ap.add_argument("-o", "--output", type=Path, help="Output dual-boot ANDROID! v4 image")
    ap.add_argument("--verify", nargs="?", const="__OUTPUT__", help="Verify packed dual-boot image")
    ap.add_argument("--unpack", type=Path, help="Unpack stock HyperOS kernel from dual-boot image")
    ap.add_argument("--out-kernel", type=Path, help="Destination path for --unpack")
    args = ap.parse_args()

    if args.unpack is not None:
        _, meta = unpack_kernel(args.unpack, args.out_kernel)
        print(f"UNPACK OK: orig_kernel={meta['orig_kernel_size']} B sha256={meta['restored_kernel_sha256']}")
        if args.stock_boot is not None:
            stock = parse_boot_v4(args.stock_boot.read_bytes())
            stock_sha = sha256_bytes(stock["kernel"])
            if meta["restored_kernel_sha256"] != stock_sha:
                raise SystemExit(f"MISMATCH: unpacked={meta['restored_kernel_sha256']} stock={stock_sha}")
            print(f"EXACT BYTE-FOR-BYTE MATCH with stock kernel ({stock_sha})")
        return 0

    if args.verify and args.verify != "__OUTPUT__" and args.output is None:
        img = Path(args.verify)
        _, meta = unpack_kernel(img, None)
        print(f"VERIFY OK: {img} ({img.stat().st_size} B, sha256={sha256_file(img)})")
        print(f"  selector={meta['selector_off']:#x} uefi={meta['uefi_off']:#x} ramdisk={meta['ramdisk_off']:#x} ({meta['ramdisk_size']} B)")
        if args.stock_boot is not None:
            stock = parse_boot_v4(args.stock_boot.read_bytes())
            stock_sha = sha256_bytes(stock["kernel"])
            assert meta["restored_kernel_sha256"] == stock_sha, "stock kernel sha mismatch!"
            print(f"  unpacked stock kernel matches 100% ({stock_sha})")
        return 0

    if not (args.stock_boot and args.fd and args.ramdisk and args.output):
        ap.error("packing requires --stock-boot, --fd, --ramdisk, and -o/--output")

    report = pack_dualboot(args.stock_boot, args.selector_dir, args.uefi_dir, args.fd, args.ramdisk, args.output)
    print(f"PACK OK: {report['output']} ({report['image_bytes']} B = {report['image_bytes'] / (1024*1024):.2f} MiB)")
    print(f"  image_sha256        = {report['image_sha256']}")
    print(f"  fd_sha256           = {report['fd_sha256']}")
    print(f"  stock_kernel_sha256 = {report['stock_kernel_sha256']}")
    print(f"  selector_off={report['selector_off']:#x} uefi_off={report['uefi_off']:#x} ramdisk_off={report['ramdisk_off']:#x} ({report['ramdisk_bytes']} B)")

    if args.verify:
        _, meta = unpack_kernel(args.output, None)
        assert meta["restored_kernel_sha256"] == report["stock_kernel_sha256"], "round-trip unpack mismatch!"
        print(f"VERIFY OK: --unpack round-trip 100% byte-identical ({meta['restored_kernel_sha256']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
