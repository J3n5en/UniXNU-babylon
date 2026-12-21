#!/usr/bin/env python3
"""Route AppleUSBXHCI transfer completion events to Interrupter 0 (GIC_SPI 133) on SM8550 DWC3.

On Qualcomm SM8550 DWC3 (usb@a600000), only Interrupter 0 (interrupt_out[0]) is wired to
APPS GIC_SPI 133; secondary interrupters (1..N) belong to ADSP USB Audio Offload / IPA GSI.
AppleUSBXHCI's primaryInterrupt (Interrupter 0) natively handles kTRBTypeTransferEvent (0x20),
while AppleUSBXHCIRequest::prepare / AppleUSBXHCISparseRequest::prepare hardcode Interrupter 1
(0x00400000) and AppleUSBXHCIIsochronousRequest::prepare hardcodes Interrupter 2 (0x00800000).

This tool patches those 10 verified 32-bit ARM64 instructions in-place inside a prelinked
kernel.macho (zero segment/section size change, zero __TEXT growth), asserting exact symbol
resolution and exact expected before/after instruction words at every site.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import subprocess
import sys
from pathlib import Path

# (symbol, offset, orig_insn, patched_insn, description)
SITES = (
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x0F5C,
        0x72A00808,  # movk w8, #0x40, lsl #16 (Setup TRB DW2 -> Interrupter 1)
        0xD503201F,  # nop                      (w8 stays 0x8 -> Interrupter 0)
        "AppleUSBXHCIRequest::prepare Setup TRB DW2",
    ),
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x14F4,
        0x320A0108,  # orr  w8, w8, #0x400000   (Data/Normal non-last TRB DW2 -> Interrupter 1)
        0xD503201F,  # nop                      (keep TD_Size<<17, Interrupter 0)
        "AppleUSBXHCIRequest::prepare Data/Normal non-last TRB DW2",
    ),
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x14FC,
        0x52A00809,  # mov  w9, #0x400000       (Data/Normal last TRB DW2 -> Interrupter 1)
        0x52800009,  # mov  w9, #0              (TD_Size=0, Interrupter 0)
        "AppleUSBXHCIRequest::prepare Data/Normal last TRB DW2",
    ),
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x17C4,
        0x52A00808,  # mov  w8, #0x400000       (Status/ZLP TRB DW2 -> Interrupter 1)
        0x52800008,  # mov  w8, #0              (Interrupter 0)
        "AppleUSBXHCIRequest::prepare Status/ZLP TRB DW2",
    ),
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x18E0,
        0x52A00808,  # mov  w8, #0x400000       (Control Status TRB DW2 -> Interrupter 1)
        0x52800008,  # mov  w8, #0              (Interrupter 0)
        "AppleUSBXHCIRequest::prepare Control Status TRB DW2",
    ),
    (
        "__ZN19AppleUSBXHCIRequest7prepareEv",
        0x199C,
        0x52A0080A,  # mov  w10, #0x400000      (Control Status/Event TRB DW2 -> Interrupter 1)
        0x5280000A,  # mov  w10, #0             (Interrupter 0)
        "AppleUSBXHCIRequest::prepare Control Status2 TRB DW2",
    ),
    (
        "__ZN25AppleUSBXHCISparseRequest7prepareEv",
        0x0204,
        0x52A0080B,  # mov  w11, #0x400000      (Sparse TRB DW2 -> Interrupter 1)
        0x5280000B,  # mov  w11, #0             (Interrupter 0)
        "AppleUSBXHCISparseRequest::prepare TRB DW2",
    ),
    (
        "__ZN30AppleUSBXHCIIsochronousRequest7prepareEv",
        0x1208,
        0x52A0100B,  # mov  w11, #0x800000      (Isoch TRB DW2 -> Interrupter 2)
        0x5280000B,  # mov  w11, #0             (Interrupter 0)
        "AppleUSBXHCIIsochronousRequest::prepare TRB DW2 (1)",
    ),
    (
        "__ZN30AppleUSBXHCIIsochronousRequest7prepareEv",
        0x16B4,
        0x32090129,  # orr  w9, w9, #0x800000   (Isoch TRB DW2 -> Interrupter 2)
        0xD503201F,  # nop                      (Interrupter 0)
        "AppleUSBXHCIIsochronousRequest::prepare TRB DW2 (2)",
    ),
    (
        "__ZN30AppleUSBXHCIIsochronousRequest7prepareEv",
        0x2408,
        0x52A01009,  # mov  w9, #0x800000       (Isoch TRB DW2 -> Interrupter 2)
        0x52800009,  # mov  w9, #0              (Interrupter 0)
        "AppleUSBXHCIIsochronousRequest::prepare TRB DW2 (3)",
    ),
)


def parse_segments(data: bytes) -> list[tuple[str, int, int, int, int]]:
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", data, 0)
    if magic != 0xFEEDFACF:
        raise ValueError(f"not a 64-bit Mach-O (magic={magic:#x})")
    off = 32
    segs = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16sQQQQ", data, off + 8)
            segs.append((segname.rstrip(b"\x00").decode("ascii", errors="replace"), vmaddr, vmsize, fileoff, filesize))
        off += cmdsize
    return segs


def va_to_fileoff(segs: list[tuple[str, int, int, int, int]], va: int) -> int:
    for _, vmaddr, vmsize, fileoff, filesize in segs:
        if vmaddr <= va < vmaddr + vmsize:
            delta = va - vmaddr
            if delta + 4 > filesize:
                raise ValueError(f"VA {va:#x} beyond file-backed segment")
            return fileoff + delta
    raise ValueError(f"VA {va:#x} not found in any LC_SEGMENT_64")


def resolve_symbols(kernel: Path, needed: set[str]) -> dict[str, int]:
    out = subprocess.check_output(["nm", "-g", str(kernel)], text=True, errors="ignore")
    found: dict[str, int] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] == "T" and parts[2] in needed:
            found[parts[2]] = int(parts[0], 16)
    missing = needed - set(found)
    if missing:
        raise RuntimeError(f"missing AppleUSBXHCI symbols in {kernel}: {sorted(missing)}")
    return found


def patch_kernel(kernel: Path, verify_only: bool) -> int:
    data = bytearray(kernel.read_bytes())
    segs = parse_segments(data)
    syms = resolve_symbols(kernel, {s[0] for s in SITES})

    changed = 0
    already = 0
    for sym, rel, orig_word, new_word, desc in SITES:
        va = syms[sym] + rel
        fo = va_to_fileoff(segs, va)
        cur = struct.unpack_from("<I", data, fo)[0]
        if verify_only:
            if cur != new_word:
                raise RuntimeError(
                    f"VERIFY FAIL at {va:#x} ({desc}): got {cur:#010x}, expected patched {new_word:#010x}"
                )
            already += 1
        else:
            if cur == orig_word:
                struct.pack_into("<I", data, fo, new_word)
                changed += 1
            elif cur == new_word:
                already += 1
            else:
                raise RuntimeError(
                    f"MISMATCH at {va:#x} ({desc}): got {cur:#010x}, expected orig {orig_word:#010x} or patched {new_word:#010x}"
                )
        print(f"  {va:#018x} (fo={fo:#x}): {cur:#010x} -> {new_word:#010x}  [{desc}]")

    if not verify_only and changed > 0:
        tmp = kernel.with_suffix(kernel.suffix + ".xhci-tmp")
        tmp.write_bytes(data)
        tmp.replace(kernel)

    digest = hashlib.sha256(data).hexdigest()
    mode = "VERIFIED" if verify_only else f"PATCHED ({changed} updated, {already} already)"
    print(f"patch_xhci_interrupter0: {mode} {len(SITES)}/10 sites in {kernel} (sha256={digest})")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("kernel", type=Path, help="Path to prelinked kernel.macho")
    ap.add_argument("--verify", action="store_true", help="Verify all 10 sites are patched without modifying")
    args = ap.parse_args()
    return patch_kernel(args.kernel, verify_only=args.verify)


if __name__ == "__main__":
    sys.exit(main())
