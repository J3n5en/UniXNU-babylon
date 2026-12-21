#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Build, sign, verify, and emit static-TrustCache CDHash manifest for
Xiaomi MIX Fold 3 (babylon) Camera CMIOExtension package:
  - BabylonCamera.app
  - BabylonCamera.app/Contents/Library/SystemExtensions/com.babylon.Camera.Extension.systemextension
  - babylon-camera-ctl

Default signing identity: set BABYLON_CODESIGN_ID / BABYLON_TEAM_ID (or pass --sign)
with --generate-entitlement-der so both static TrustCache (Path B) and
optional embedded.provisionprofile (Path A) work seamlessly on macOS 27.3.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parent
REPO = SOURCE.parents[1]
PACKAGE_INC = REPO / "package"

TEAM_ID = os.environ.get("BABYLON_TEAM_ID", "TEAMID0000")
DEFAULT_SIGN_ID = os.environ.get("BABYLON_CODESIGN_ID", "-")
HOST_ID = "com.babylon.Camera"
EXT_ID = "com.babylon.Camera.Extension"
CTL_ID = "com.babylon.Camera.ctl"
APP_GROUP = f"{TEAM_ID}.{HOST_ID}"
MACH_SERVICE = f"{APP_GROUP}.Extension.service"

ENTITLEMENTS = {
    HOST_ID: {
        "com.apple.developer.system-extension.install": True,
        "com.apple.security.application-groups": [APP_GROUP],
    },
    EXT_ID: {
        "com.apple.security.app-sandbox": True,
        "com.apple.security.application-groups": [APP_GROUP],
        "com.apple.security.temporary-exception.iokit-user-client-class": [
            "BabylonCameraUserClient",
        ],
        "com.babylon.camera.client": True,
    },
    CTL_ID: {
        "com.apple.security.device.camera": True,
        "com.babylon.camera.client": True,
    },
}


def run(cmd: list[str], *, env: dict[str, str] | None = None, check: bool = True) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, env=env, capture_output=True, check=check)


def has_der_entitlements(macho_bytes: bytes) -> bool:
    if len(macho_bytes) < 32:
        return False
    magic, cpu, _sub, _ft, ncmds, _sz, _fl, _res = struct.unpack_from("<8I", macho_bytes, 0)
    if magic != 0xFEEDFACF or cpu != 0x0100000C:
        return False
    off = 32
    for _ in range(ncmds):
        if off + 8 > len(macho_bytes):
            return False
        cmd_id, cmd_sz = struct.unpack_from("<2I", macho_bytes, off)
        if cmd_sz < 8 or off + cmd_sz > len(macho_bytes):
            return False
        if cmd_id == 0x1D:  # LC_CODE_SIGNATURE
            data_off, data_sz = struct.unpack_from("<2I", macho_bytes, off + 8)
            if data_off + 12 > len(macho_bytes):
                return False
            sb_magic, sb_len, sb_cnt = struct.unpack_from(">3I", macho_bytes, data_off)
            if sb_magic != 0xFADE0CC0 or sb_len > data_sz:
                return False
            for idx in range(sb_cnt):
                slot_type, slot_off = struct.unpack_from(">2I", macho_bytes, data_off + 12 + idx * 8)
                if slot_type == 7:  # CSSLOT_DER_ENTITLEMENTS
                    e_magic, e_len = struct.unpack_from(">2I", macho_bytes, data_off + slot_off)
                    return e_magic == 0xFADE7172 and e_len > 8
            return False
        off += cmd_sz
    return False


def write_info_plist(bundle: Path, bundle_id: str, executable: str, version: str, build: str) -> None:
    contents = bundle / "Contents"
    (contents / "MacOS").mkdir(parents=True, exist_ok=True)
    info: dict[str, object] = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": bundle_id,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": executable,
        "CFBundlePackageType": "SYSX" if bundle_id == EXT_ID else "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": build,
        "LSMinimumSystemVersion": "14.0",
    }
    if bundle_id == EXT_ID:
        info.update({
            "CFBundleDisplayName": "Xiaomi MIX Fold 3 Camera Extension",
            "CMIOExtension": {"CMIOExtensionMachServiceName": MACH_SERVICE},
            "NSSystemExtensionUsageDescription": "Publishes Xiaomi MIX Fold 3 front and rear cameras to macOS.",
        })
    else:
        info.update({
            "CFBundleDisplayName": "Xiaomi MIX Fold 3 Camera",
            "LSUIElement": True,
            "NSSystemExtensionUsageDescription": "Installs and manages the Xiaomi MIX Fold 3 Camera system extension.",
        })
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))


def sign_target(target: Path, bundle_id: str, sign_id: str, ent_path: Path) -> dict[str, str]:
    cmd = [
        "codesign", "--force", "--sign", sign_id,
        "--timestamp=none", "--generate-entitlement-der",
        "--identifier", bundle_id,
        "--entitlements", str(ent_path),
        str(target),
    ]
    res = run(cmd, check=False)
    if res.returncode != 0:
        raise SystemExit(f"codesign failed for {target}: {res.stderr.decode('utf-8', 'replace')}")

    ver = run(["codesign", "--verify", "--deep", "--strict", str(target)], check=False)
    if ver.returncode != 0:
        raise SystemExit(f"codesign --verify failed for {target}: {ver.stderr.decode('utf-8', 'replace')}")

    meta = run(["codesign", "-dvvv", "--arch", "arm64", str(target)]).stderr.decode("utf-8", "replace")
    fields = dict(re.findall(r"^(Identifier|TeamIdentifier|CDHash)=(.+)$", meta, re.M))
    if fields.get("Identifier") != bundle_id or not re.fullmatch(r"[0-9a-f]{40}", fields.get("CDHash", "")):
        raise SystemExit(f"unexpected codesign metadata for {target}: {fields}")

    ent_out = run(["codesign", "-d", "--arch", "arm64", "--entitlements", ":-", str(target)]).stdout
    if plistlib.loads(ent_out) != ENTITLEMENTS[bundle_id]:
        raise SystemExit(f"signed entitlements mismatch for {target}")
    return fields


def build_all(out_dir: Path, sign_id: str, version: str, build_num: str,
              app_profile: Path | None, ext_profile: Path | None) -> Path:
    xcode_dev = Path("/Applications/Xcode.app/Contents/Developer")
    sdk = xcode_dev / "Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
    if not sdk.is_dir():
        raise SystemExit(f"Xcode MacOSX.sdk not found at {sdk}")

    env = dict(os.environ, DEVELOPER_DIR=str(xcode_dev))
    out_dir.mkdir(parents=True, exist_ok=True)
    app_bundle = out_dir / "BabylonCamera.app"
    ext_bundle = app_bundle / "Contents/Library/SystemExtensions" / f"{EXT_ID}.systemextension"
    ctl_bin = out_dir / "babylon-camera-ctl"

    if app_bundle.exists():
        shutil.rmtree(app_bundle)

    write_info_plist(app_bundle, HOST_ID, "BabylonCamera", version, build_num)
    write_info_plist(ext_bundle, EXT_ID, "BabylonCameraExtension", version, build_num)

    if app_profile:
        shutil.copy2(app_profile, app_bundle / "Contents/embedded.provisionprofile")
    if ext_profile:
        shutil.copy2(ext_profile, ext_bundle / "Contents/embedded.provisionprofile")

    common_flags = [
        "-arch", "arm64",
        "-isysroot", str(sdk),
        "-mmacosx-version-min=14.0",
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-fobjc-arc",
        "-I", str(PACKAGE_INC),
        "-I", str(SOURCE),
    ]

    # 1. Compile CMIOExtension (ObjC++; executable name 'BabylonCameraExtension' -> 16-char p_comm 'BabylonCameraExt')
    ext_exe = ext_bundle / "Contents/MacOS/BabylonCameraExtension"
    ext_cmd = [
        "xcrun", "--sdk", "macosx", "clang++", "-std=c++17", *common_flags,
        str(SOURCE / "BabylonCameraExtension.mm"),
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "CoreMediaIO",
        "-framework", "CoreMedia",
        "-framework", "CoreVideo",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-framework", "Accelerate",
        "-o", str(ext_exe),
    ]
    res = run(ext_cmd, env=env, check=False)
    if res.returncode != 0:
        raise SystemExit(f"Extension build failed:\n{res.stderr.decode('utf-8', 'replace')}")

    # 2. Compile container host app (ObjC)
    app_exe = app_bundle / "Contents/MacOS/BabylonCamera"
    app_cmd = [
        "xcrun", "--sdk", "macosx", "clang", *common_flags,
        str(SOURCE / "BabylonCameraApp.m"),
        "-framework", "Foundation",
        "-framework", "AppKit",
        "-framework", "SystemExtensions",
        "-o", str(app_exe),
    ]
    res = run(app_cmd, env=env, check=False)
    if res.returncode != 0:
        raise SystemExit(f"Host app build failed:\n{res.stderr.decode('utf-8', 'replace')}")

    # 3. Compile CLI helper (ObjC++)
    ctl_cmd = [
        "xcrun", "--sdk", "macosx", "clang++", "-std=c++17", *common_flags,
        str(SOURCE / "babylon-camera-ctl.mm"),
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "AVFoundation",
        "-framework", "IOKit",
        "-o", str(ctl_bin),
    ]
    res = run(ctl_cmd, env=env, check=False)
    if res.returncode != 0:
        raise SystemExit(f"CLI build failed:\n{res.stderr.decode('utf-8', 'replace')}")

    # 4. Sign inside-out (extension -> app -> cli) and collect TrustCache CDHash manifest
    manifest_entries = []
    with tempfile.TemporaryDirectory(prefix="babylon-cam-ent-") as td:
        for bundle_id, target, exe_path in (
            (EXT_ID, ext_bundle, ext_exe),
            (HOST_ID, app_bundle, app_exe),
            (CTL_ID, ctl_bin, ctl_bin),
        ):
            ent_file = Path(td) / f"{bundle_id}.entitlements.plist"
            ent_file.write_bytes(plistlib.dumps(ENTITLEMENTS[bundle_id]))
            fields = sign_target(target, bundle_id, sign_id, ent_file)
            raw = exe_path.read_bytes()
            if not has_der_entitlements(raw):
                raise SystemExit(f"missing DER entitlements slot in {exe_path}")
            manifest_entries.append({
                "identifier": bundle_id,
                "team": fields.get("TeamIdentifier", ""),
                "arch": "arm64",
                "cdhash": fields["CDHash"],
                "sha256": hashlib.sha256(raw).hexdigest(),
                "path": exe_path.relative_to(out_dir).as_posix(),
            })

    manifest_path = out_dir / "cdhashes.json"
    manifest_path.write_text(json.dumps({
        "sign_identity": sign_id,
        "version": version,
        "build": build_num,
        "executables": manifest_entries,
    }, indent=2) + "\n")
    return manifest_path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=REPO / "out/BabylonCamera",
                    help="Output directory for built app, systemextension, CLI, and cdhashes.json")
    ap.add_argument("--sign", default=DEFAULT_SIGN_ID, help="codesign identity (default: Developer ID)")
    ap.add_argument("--version", default="1.0", help="CFBundleShortVersionString")
    ap.add_argument("--build", default="2", help="CFBundleVersion")
    ap.add_argument("--app-profile", type=Path, default=None, help="Optional host app embedded.provisionprofile")
    ap.add_argument("--ext-profile", type=Path, default=None, help="Optional extension embedded.provisionprofile")
    args = ap.parse_args()

    manifest = build_all(args.out.resolve(), args.sign, args.version, args.build,
                         args.app_profile, args.ext_profile)
    print(f"PASS: built & signed BabylonCamera package -> {manifest}")
    print(manifest.read_text(), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
