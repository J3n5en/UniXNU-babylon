#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Xiaomi MIX Fold 3 (babylon) Pre-Flight Mechanical Audit Gate.

Runs offline verification gates before any `fastboot boot`:
  Gate A: Kernel driver object audit (stack frames, 0 new ___chkstk_darwin,
          0 weak externals on Babylon* objects, required driver presence).
  Gate C: Parallel cached Mac host C/C++ ASan+UBSan unit tests auto-discovered
          under `tests/*_host_test.{cpp,c}`.
  Gate D: Boot image & payload integrity (`boot.img` <= 202,375,168 B,
          `boot.json` SHA-256 match, `uefi-chunks` decode check, `unixnu.toml`
          kernel args < 1000 B + critical babylon redlines, Data UUID pin).
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

BOARD_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_UNIXNU = (BOARD_ROOT / "../UniXNU").resolve()
DEFAULT_OS = "macos-27.3-26C5035r"
DEFAULT_DEFCONFIG = "sheng_macos"
DEFAULT_DATA_UUID = "47C209D2-944C-496B-8FDA-26E47912A431"
MAX_BOOT_IMG_BYTES = 202_375_168
MAX_KERNEL_ARGS_BYTES = 999

# Pre-existing upstream objects with ___chkstk_darwin; any NEW object triggers Gate A failure.
BASELINE_CHKSTK_ALLOWLIST = frozenset({
    "NvtProtocol.o",
    "NativeRamBlock.late.o",
})

REQUIRED_OBJECTS = (
    "NativeUfs.late.o",
    "NativeRamBlock.late.o",
    "NativeHidInput.late.o",
    "NativeLegacyDisplay.late.o",
    "TouchProbe.o",
    "ButtonProbe.o",
    "BootWatchdogPolicy.o",
)

# Critical boot-args redlines that must never be accidentally dropped from babylon boot.img.
REQUIRED_BOOT_ARGS = (
    "native-ufs-root-base=36665600",
    "data-persist=2",
)
ALLOWED_DPU_SCANOUT_ARGS = (
    "dpu-scanout=0",
    "dpu-scanout=1",
    "dpu-scanout=2",
)

GATE_C_CACHE_DIR = BOARD_ROOT / ".cache/gate_c"
GATE_C_CACHE_VERSION = "babylon-v1"
_LOCAL_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
_SUB_SP_RE = re.compile(r"\bsub\s+sp,\s+sp,\s+#(0x[0-9a-fA-F]+|\d+)")


def find_objdump() -> str:
    for cand in (
        shutil.which("llvm-objdump"),
        "/opt/homebrew/opt/llvm/bin/llvm-objdump",
        "/usr/local/opt/llvm/bin/llvm-objdump",
        shutil.which("objdump"),
    ):
        if cand and Path(cand).is_file():
            return str(cand)
    raise RuntimeError("objdump / llvm-objdump not found in PATH")


def find_nm() -> str:
    for cand in (
        shutil.which("llvm-nm"),
        "/opt/homebrew/opt/llvm/bin/llvm-nm",
        shutil.which("nm"),
    ):
        if cand and Path(cand).is_file():
            return str(cand)
    raise RuntimeError("nm / llvm-nm not found in PATH")


def gate_a_binary_audit(out_base: Path) -> list[str]:
    print("[Gate A] Binary object audit (stack frames / 0 new chkstk / Babylon* strict rules)...")
    build_dir = out_base / "tree/build"
    if not build_dir.is_dir():
        return [f"Gate A: build directory not found: {build_dir}"]

    objs: list[Path] = []
    for sub in ("sheng-source-drivers", "sheng-source-storage", "native-legacy-display", "native-legacy-display/board"):
        d = build_dir / sub
        if d.is_dir():
            objs.extend(sorted(d.glob("*.o")))

    objs = [o for o in objs if o.is_file() and not o.name.endswith(".partial.o")]
    late_stems = {o.name.replace(".late.o", ".o") for o in objs if o.name.endswith(".late.o")}
    objs = [o for o in objs if o.name not in late_stems]
    if not objs:
        return [f"Gate A: no built driver .o objects found under {build_dir}"]

    objdump = find_objdump()
    nm = find_nm()
    errs: list[str] = []
    max_by_name: dict[str, int] = {}

    for obj in objs:
        nm_out = subprocess.check_output([nm, "-u", "-m", str(obj)], text=True, stderr=subprocess.DEVNULL)
        has_chkstk = "___chkstk_darwin" in nm_out
        weak_syms = [ln.strip() for ln in nm_out.splitlines() if "weak external" in ln]
        dis_out = subprocess.check_output([objdump, "-d", str(obj)], text=True, stderr=subprocess.DEVNULL)
        max_frame = 0
        for m in _SUB_SP_RE.finditer(dis_out):
            val = int(m.group(1), 0)
            if val > max_frame:
                max_frame = val
        max_by_name[obj.name] = max_frame

        is_babylon_new = obj.name.startswith("Babylon")
        is_display = obj.parent.name == "native-legacy-display"
        frame_limit = 512 if is_babylon_new else (1024 if is_display else 4096)

        if max_frame > frame_limit:
            errs.append(f"Gate A: {obj.parent.name}/{obj.name} stack frame {max_frame}B exceeds limit {frame_limit}B")
        if has_chkstk and obj.name not in BASELINE_CHKSTK_ALLOWLIST:
            errs.append(f"Gate A: NEW ___chkstk_darwin reference in {obj.parent.name}/{obj.name}")
        if is_babylon_new and weak_syms:
            errs.append(f"Gate A: {obj.name} has {len(weak_syms)} weak external symbol(s)")

    for req in REQUIRED_OBJECTS:
        alt = req.replace(".late.o", ".o") if req.endswith(".late.o") else req.replace(".o", ".late.o")
        if req not in max_by_name and alt not in max_by_name:
            errs.append(f"Gate A: required built object missing: {req}")

    # Permanent guard against XnuPrelink place_text_split() emitting unmapped SEG __NATIVE_RODATA:
    # com.apple.kernel __TEXT must fit inside the fixed 0x1db000 (1,945,600 B) __PRELINK_TEXT hole.
    kernel_macho = out_base / "kernel/kernel.macho"
    raw_mach = build_dir / "xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
    text_budget = 0x1DB000
    text_info = ""
    if kernel_macho.is_file():
        kdata = kernel_macho.read_bytes()
        if len(kdata) >= 32 and struct.unpack_from("<I", kdata, 0)[0] == 0xFEEDFACF:
            ncmds = struct.unpack_from("<I", kdata, 16)[0]
            koff = 32
            root_segs: list[str] = []
            for _ in range(ncmds):
                if koff + 8 > len(kdata):
                    break
                cmd, csz = struct.unpack_from("<II", kdata, koff)
                if cmd == 0x19 and koff + 24 <= len(kdata):
                    sname = kdata[koff + 8 : koff + 24].split(b"\0", 1)[0].decode("latin1")
                    root_segs.append(sname)
                koff += csz
            if "__NATIVE_RODATA" in root_segs:
                errs.append(
                    f"Gate A: {kernel_macho.name} contains unmapped SEG __NATIVE_RODATA "
                    f"({len(root_segs)} root segments; com.apple.kernel __TEXT overflowed {text_budget:#x}!)"
                )
    if raw_mach.is_file():
        mdata = raw_mach.read_bytes()
        if len(mdata) >= 32 and struct.unpack_from("<I", mdata, 0)[0] == 0xFEEDFACF:
            ncmds = struct.unpack_from("<I", mdata, 16)[0]
            moff = 32
            text_end = 0
            for _ in range(ncmds):
                if moff + 8 > len(mdata):
                    break
                cmd, csz = struct.unpack_from("<II", mdata, moff)
                if cmd == 0x19 and moff + 72 <= len(mdata):
                    sname = mdata[moff + 8 : moff + 24].split(b"\0", 1)[0].decode("latin1")
                    if sname == "__TEXT":
                        seg_vm, seg_vsz, _fo, _fsz = struct.unpack_from("<QQQQ", mdata, moff + 24)
                        nsects = struct.unpack_from("<I", mdata, moff + 64)[0]
                        so = moff + 72
                        max_sec = 0
                        for _ in range(nsects):
                            if so + 80 > len(mdata):
                                break
                            s_addr, s_sz = struct.unpack_from("<QQ", mdata, so + 32)
                            end_rel = (s_addr + s_sz) - seg_vm
                            if end_rel > max_sec:
                                max_sec = end_rel
                            so += 80
                        text_end = max_sec if max_sec else seg_vsz
                        break
                moff += csz
            if text_end:
                headroom = text_budget - text_end
                text_info = f", __TEXT={text_end:#x}/{text_budget:#x} (headroom={headroom:+d}B, 0 __NATIVE_RODATA)"
                if text_end > text_budget:
                    errs.append(
                        f"Gate A: com.apple.kernel __TEXT {text_end:#x} exceeds {text_budget:#x} "
                        f"by {-headroom}B (triggers XnuPrelink __NATIVE_RODATA split!)"
                    )

    if not errs:
        peak_name = max(max_by_name, key=lambda k: max_by_name[k])
        print(
            f"  PASS: {len(objs)} objects audited, 0 new ___chkstk_darwin, "
            f"peak={peak_name} ({max_by_name[peak_name]}B <= 4096B){text_info}"
        )
    return errs


def _collect_local_includes(entry_files: list[Path], include_dirs: list[Path]) -> list[Path]:
    seen: dict[Path, None] = {}
    stack = [p.resolve() for p in entry_files if p.is_file()]
    resolved_dirs = [d.resolve() for d in include_dirs if d.is_dir()]
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen[cur] = None
        try:
            txt = cur.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for inc in _LOCAL_INCLUDE_RE.findall(txt):
            for base in (cur.parent, *resolved_dirs):
                cand = (base / inc).resolve()
                if cand.is_file():
                    if cand not in seen:
                        stack.append(cand)
                    break
    return sorted(seen.keys())


def _compute_cache_key(label: str, files: list[Path], extra_tokens: list[str]) -> str:
    h = hashlib.sha256()
    h.update(f"{GATE_C_CACHE_VERSION}|{label}|{platform.machine()}|{sys.platform}\0".encode())
    for tok in extra_tokens:
        h.update(tok.encode("utf-8", "replace") + b"\0")
    for fp in sorted({p.resolve() for p in files if p.is_file()}):
        h.update(str(fp).encode("utf-8", "replace") + b"\0")
        h.update(fp.read_bytes() + b"\0")
    return h.hexdigest()


def _read_cache(label: str, key: str) -> str | None:
    p = GATE_C_CACHE_DIR / f"{label}.json"
    if not p.is_file():
        return None
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
        if data.get("key") == key and isinstance(data.get("output"), str):
            return data["output"]
    except (OSError, ValueError):
        return None
    return None


def _write_cache(label: str, key: str, output: str) -> None:
    try:
        GATE_C_CACHE_DIR.mkdir(parents=True, exist_ok=True)
        (GATE_C_CACHE_DIR / f"{label}.json").write_text(
            json.dumps({"key": key, "output": output}), encoding="utf-8"
        )
    except OSError:
        pass


def gate_c_host_unit_test(use_cache: bool = True) -> list[str]:
    print("[Gate C] Parallel cached Mac host ASan+UBSan unit tests (tests/*_host_test.{cpp,c})...")
    tests_dir = BOARD_ROOT / "tests"
    suites: list[tuple[str, Path, bool]] = []
    if tests_dir.is_dir():
        for p in sorted(tests_dir.glob("*_host_test.cpp")):
            suites.append((p.stem, p, True))
        for p in sorted(tests_dir.glob("*_host_test.c")):
            suites.append((p.stem, p, False))

    if not suites:
        print("  SKIP: no tests/*_host_test.{cpp,c} found yet")
        return []

    inc_dirs = [
        d for d in (
            BOARD_ROOT / "package",
            BOARD_ROOT / "drivers/ShengHidInput",
            BOARD_ROOT / "drivers/ShengUfs",
        )
        if d.is_dir()
    ]

    sdk_flags: list[str] = []
    if sys.platform == "darwin" and shutil.which("xcrun"):
        try:
            sdk_path = subprocess.check_output(
                ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True, stderr=subprocess.DEVNULL
            ).strip()
            if sdk_path and Path(sdk_path).is_dir():
                sdk_flags = ["-isysroot", sdk_path]
        except subprocess.CalledProcessError:
            pass

    def _run_suite(label: str, src: Path, is_cpp: bool) -> tuple[str, str, str, bool]:
        compiler = ["xcrun", "clang++"] if (sys.platform == "darwin" and shutil.which("xcrun") and is_cpp) else (
            ["xcrun", "clang"] if (sys.platform == "darwin" and shutil.which("xcrun")) else (
                ["clang++"] if is_cpp else ["clang"]
            )
        )
        std_flag = "-std=c++17" if is_cpp else "-std=c11"
        flags = [std_flag, "-Wall", "-Wextra", "-Werror", "-O2", "-fsanitize=address,undefined", *sdk_flags]
        deps = _collect_local_includes([src], inc_dirs)
        key = _compute_cache_key(label, deps, [*compiler, *flags])
        if use_cache:
            cached = _read_cache(label, key)
            if cached is not None:
                return label, "PASS", cached, True
        with tempfile.TemporaryDirectory(prefix=f"babylon-gatec-{label}-") as td:
            exe = Path(td) / label
            cmd = [*compiler, *flags]
            for d in inc_dirs:
                cmd.extend(["-I", str(d)])
            cmd.extend([str(src), "-o", str(exe)])
            c = subprocess.run(cmd, capture_output=True, text=True)
            if c.returncode != 0:
                return label, "FAIL", f"Gate C ({label}): compile failed:\n{c.stderr}", False
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            if r.returncode != 0:
                return label, "FAIL", f"Gate C ({label}): test failed (rc={r.returncode}):\n{r.stdout}\n{r.stderr}", False
            out = (r.stdout.strip().splitlines() or ["PASS"])[-1]
            if use_cache:
                _write_cache(label, key, out)
            return label, "PASS", out, False

    errs: list[str] = []
    passed = 0
    cached_hits = 0
    workers = min(8, os.cpu_count() or 4, len(suites))
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(_run_suite, l, p, is_cpp) for l, p, is_cpp in suites]
        for fut in futs:
            label, status, msg, was_cached = fut.result()
            if status == "PASS":
                passed += 1
                if was_cached:
                    cached_hits += 1
                tag = " [cached]" if was_cached else ""
                print(f"  PASS: {label}: {msg}{tag}")
            else:
                errs.append(msg)

    if not errs:
        print(f"  SUMMARY: {passed} passed ({cached_hits} cached)")
    return errs


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def gate_d_image_check(out_base: Path, unixnu_dir: Path, boot_img: Path) -> list[str]:
    print("[Gate D] Boot image, uefi-chunks ramdisk, unixnu.toml args & Data UUID audit...")
    errs: list[str] = []
    if not boot_img.is_file():
        return [f"Gate D: missing boot image {boot_img}"]

    sz = boot_img.stat().st_size
    if sz > MAX_BOOT_IMG_BYTES:
        errs.append(f"Gate D: {boot_img.name} is {sz:,} B > max_image_bytes {MAX_BOOT_IMG_BYTES:,} B")
    if sz < 10 * 1024 * 1024:
        errs.append(f"Gate D: {boot_img.name} unexpectedly small ({sz:,} B)")

    img_sha = sha256_file(boot_img)
    boot_json = boot_img.with_name("boot.json")
    if boot_json.is_file():
        meta = json.loads(boot_json.read_text(encoding="utf-8"))
        if meta.get("image_bytes") != sz:
            errs.append(f"Gate D: boot.json image_bytes={meta.get('image_bytes')} != actual {sz}")
        if meta.get("image_sha256") != img_sha:
            errs.append(f"Gate D: boot.json image_sha256 mismatch (actual {img_sha[:16]}...)")
        if meta.get("ramdisk_encoding") != "uefi-chunks":
            errs.append(f"Gate D: unexpected ramdisk_encoding={meta.get('ramdisk_encoding')} (expected uefi-chunks)")
    else:
        errs.append(f"Gate D: missing {boot_json}")

    # Parse Android boot image v0 header and decode uefi-chunks ramdisk
    raw = boot_img.read_bytes()
    if len(raw) < 4096 or raw[:8] != b"ANDROID!":
        return errs + [f"Gate D: {boot_img} missing ANDROID! magic"]
    ksize, _, rsize, _, _, _, _, page, hver = struct.unpack_from("<9I", raw, 8)
    if hver != 0 or page not in (2048, 4096):
        return errs + [f"Gate D: unsupported boot header version={hver} page={page}"]
    r_off = page + ((ksize + page - 1) // page) * page
    if r_off + rsize > len(raw):
        return errs + ["Gate D: boot image ramdisk truncated"]

    sys.path.insert(0, str(unixnu_dir / "scripts"))
    try:
        from unixnu import ramdisk as codec  # type: ignore
    except ImportError as exc:
        return errs + [f"Gate D: cannot import unixnu.ramdisk from {unixnu_dir}/scripts: {exc}"]

    with tempfile.TemporaryDirectory(prefix="babylon-gated-") as td:
        td_p = Path(td)
        packed = td_p / "ramdisk.packed"
        packed.write_bytes(raw[r_off : r_off + rsize])
        fat_img = packed
        if codec.packed(packed):
            decoded = td_p / "ramdisk.fat"
            codec.decode(packed, decoded, unixnu_dir)
            fat_img = decoded
        else:
            errs.append("Gate D: ramdisk is not uefi-chunks encoded")

        if not shutil.which("mtype"):
            errs.append("Gate D: mtools (mtype) required to inspect unixnu.toml inside FAT ramdisk")
        else:
            toml_text = subprocess.check_output(
                ["mtype", "-i", str(fat_img), "::/EFI/UniXNU/unixnu.toml"],
                text=True,
            )
            parsed = tomllib.loads(toml_text)
            xnu_entries = [e for e in parsed.get("entry", []) if e.get("type") == "xnu"]
            if not xnu_entries:
                errs.append("Gate D: unixnu.toml has no type='xnu' entries")
            for ent in xnu_entries:
                ent_id = ent.get("id", "?")
                arg_str = ent.get("args", "")
                arg_len = len(arg_str.encode("utf-8"))
                if arg_len > MAX_KERNEL_ARGS_BYTES:
                    errs.append(f"Gate D: entry '{ent_id}' args is {arg_len} B (> {MAX_KERNEL_ARGS_BYTES} B limit)")
                toks = set(arg_str.split())
                for req in REQUIRED_BOOT_ARGS:
                    if req not in toks:
                        errs.append(f"Gate D: entry '{ent_id}' missing required babylon boot-arg '{req}'")
                scanout_toks = [t for t in toks if t.startswith("dpu-scanout=")]
                if len(scanout_toks) != 1 or scanout_toks[0] not in ALLOWED_DPU_SCANOUT_ARGS:
                    errs.append(
                        f"Gate D: entry '{ent_id}' must specify exactly one of "
                        f"{'/'.join(ALLOWED_DPU_SCANOUT_ARGS)} (got {scanout_toks or ['<missing>']})"
                    )
                elif scanout_toks[0] == "dpu-scanout=2" and "ca-fb-8bit=1" not in toks:
                    errs.append(
                        f"Gate D: entry '{ent_id}' enables dpu-scanout=2 without required 'ca-fb-8bit=1'"
                    )

    # Check Data volume UUID preservation in runtime/inputs.json if present
    inputs_json = out_base / "runtime/inputs.json"
    if inputs_json.is_file():
        inp = json.loads(inputs_json.read_text(encoding="utf-8"))
        got_uuid = str(inp.get("data_volume_uuid", "")).upper()
        if got_uuid and got_uuid != DEFAULT_DATA_UUID:
            errs.append(f"Gate D: Data volume UUID drifted ({got_uuid} != {DEFAULT_DATA_UUID})")

    if not errs:
        print(
            f"  PASS: {boot_img.name} ({sz:,} B = {sz / (1024*1024):.2f} MiB <= 193.0 MiB, "
            f"SHA256={img_sha[:16]}..., uefi-chunks OK, args <= {MAX_KERNEL_ARGS_BYTES} B, UUID={DEFAULT_DATA_UUID})"
        )
    return errs


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--unixnu", type=Path, default=DEFAULT_UNIXNU, help=f"Path to UniXNU repo (default: {DEFAULT_UNIXNU})")
    ap.add_argument("--os", dest="os_profile", default=DEFAULT_OS, help=f"OS profile (default: {DEFAULT_OS})")
    ap.add_argument("--boot-img", type=Path, default=None, help="Explicit boot.img path for Gate D")
    ap.add_argument("--gate-a-only", action="store_true", help="Run only Gate A")
    ap.add_argument("--gate-c-only", action="store_true", help="Run only Gate C")
    ap.add_argument("--gate-d-only", action="store_true", help="Run only Gate D")
    ap.add_argument("--skip-gate-c", action="store_true", help="Skip Gate C (when already run as fast-fail)")
    ap.add_argument("--no-cache", action="store_true", help="Disable Gate C content hash cache")
    args = ap.parse_args()

    unixnu_dir = args.unixnu.resolve()
    out_base = unixnu_dir / "out/babylon" / args.os_profile / DEFAULT_DEFCONFIG
    boot_img = args.boot_img.resolve() if args.boot_img else (out_base / "boot/boot.img")

    only = args.gate_a_only or args.gate_c_only or args.gate_d_only
    errs: list[str] = []

    if not only or args.gate_a_only:
        errs.extend(gate_a_binary_audit(out_base))
    if (not only and not args.skip_gate_c) or args.gate_c_only:
        errs.extend(gate_c_host_unit_test(use_cache=not args.no_cache))
    if not only or args.gate_d_only:
        errs.extend(gate_d_image_check(out_base, unixnu_dir, boot_img))

    if errs:
        print("\nPREFLIGHT AUDIT FAILED:", file=sys.stderr)
        for e in errs:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print("\nPREFLIGHT AUDIT PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
