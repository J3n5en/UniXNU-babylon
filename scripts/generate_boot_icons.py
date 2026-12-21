#!/usr/bin/env python3
"""Generate 160x160 RGBA8888 UNXICON1 boot icons (macOS & HyperOS) and preview PNGs.

Pure Python standard library (zero external dependencies), deterministic output.
Binary format UNXICON1:
  [0..7]   ASCII magic "UNXICON1"
  [8..9]   uint16 LE width  (1..512)
  [10..11] uint16 LE height (1..512)
  [12..15] uint32 LE flags  (0 = straight RGBA8888)
  [16..]   width * height * 4 bytes (R, G, B, A per pixel, top-to-bottom)
"""

from __future__ import annotations

import argparse
import math
import struct
import zlib
from pathlib import Path

MAGIC = b"UNXICON1"


def clamp(v: float, lo: float = 0.0, hi: float = 1.0) -> float:
    return lo if v < lo else (hi if v > hi else v)


def smoothstep(e0: float, e1: float, x: float) -> float:
    t = clamp((x - e0) / (e1 - e0))
    return t * t * (3.0 - 2.0 * t)


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def blend_over(
    dst: tuple[float, float, float, float],
    src: tuple[float, float, float, float],
) -> tuple[float, float, float, float]:
    sr, sg, sb, sa = src
    dr, dg, db, da = dst
    out_a = sa + da * (1.0 - sa)
    if out_a <= 1e-6:
        return (0.0, 0.0, 0.0, 0.0)
    inv = 1.0 / out_a
    r = (sr * sa + dr * da * (1.0 - sa)) * inv
    g = (sg * sa + dg * da * (1.0 - sa)) * inv
    b = (sb * sa + db * da * (1.0 - sa)) * inv
    return (r, g, b, out_a)


def sd_squircle(x: float, y: float, r: float, p: float = 4.6) -> float:
    """Approximate signed distance to a centered superellipse of radius r."""
    ax = abs(x) / r
    ay = abs(y) / r
    d = (ax**p + ay**p) ** (1.0 / p)
    return (d - 1.0) * r


def sd_rounded_box(x: float, y: float, bx: float, by: float, rad: float) -> float:
    qx = abs(x) - bx + rad
    qy = abs(y) - by + rad
    outside = math.hypot(max(qx, 0.0), max(qy, 0.0))
    inside = min(max(qx, qy), 0.0)
    return outside + inside - rad


def sd_capsule(
    x: float, y: float, ax: float, ay: float, bx: float, by: float, rad: float
) -> float:
    pax = x - ax
    pay = y - ay
    bax = bx - ax
    bay = by - ay
    denom = bax * bax + bay * bay
    h = clamp((pax * bax + pay * bay) / denom) if denom > 1e-9 else 0.0
    return math.hypot(pax - bax * h, pay - bay * h) - rad


def sd_arc(
    x: float,
    y: float,
    cx: float,
    cy: float,
    radius: float,
    angle_half: float,
    thickness: float,
) -> float:
    """Signed distance to a downward-curving smile arc centered at (cx, cy)."""
    dx = x - cx
    dy = y - cy
    ang = math.atan2(dx, dy)  # 0 at bottom (0, +radius)
    if abs(ang) <= angle_half:
        return abs(math.hypot(dx, dy) - radius) - thickness
    ex = cx + radius * math.sin(angle_half if ang >= 0 else -angle_half)
    ey = cy + radius * math.cos(angle_half)
    return math.hypot(x - ex, y - ey) - thickness


def render_macos_icon(size: int = 160) -> bytearray:
    """macOS Finder-inspired squircle icon (blue-left / ice-white-right + face)."""
    buf = bytearray(size * size * 4)
    half = size * 0.5
    inv_half = 1.0 / half
    aa = 1.6 * inv_half  # crisp ~1.6px analytical AA edge

    for py in range(size):
        ny = (py + 0.5 - half) * inv_half  # [-1, 1]
        row_off = py * size * 4
        for px in range(size):
            nx = (px + 0.5 - half) * inv_half

            # Base squircle mask (radius 0.88 leaves subtle padding inside 160x160)
            d_sq = sd_squircle(nx, ny, 0.88, 4.6)
            mask = 1.0 - smoothstep(-aa, aa, d_sq)
            if mask <= 1e-4:
                continue

            t_y = clamp((ny + 0.88) / 1.76)

            # Classic macOS Finder split contour: smooth curve sweeping gently left
            # down to the nose tip at y ~ 0.08, then a crisp horizontal step right
            # back toward center before curving gently down to the chin.
            if ny < 0.08:
                u = clamp((ny + 0.88) / 0.96)
                split_x = 0.045 - 0.145 * (u**1.35)
            else:
                u = clamp((ny - 0.08) / 0.80)
                # Smooth step right at nose base (y in [0.08, 0.14]), then gentle curve
                step = smoothstep(0.08, 0.135, ny)
                split_x = lerp(-0.100, 0.025, step) - 0.055 * (u**1.2)

            side_t = smoothstep(-aa * 0.9, aa * 0.9, nx - split_x)

            # Left half: rich macOS cobalt/azure vertical gradient
            lr = lerp(0.24, 0.05, t_y)
            lg = lerp(0.67, 0.36, t_y)
            lb = lerp(1.00, 0.97, t_y)

            # Right half: luminous ice-white to soft cool silver gradient
            rr = lerp(0.97, 0.82, t_y)
            rg = lerp(0.99, 0.90, t_y)
            rb = lerp(1.00, 0.98, t_y)

            cr = lerp(lr, rr, side_t)
            cg = lerp(lg, rg, side_t)
            cb = lerp(lb, rb, side_t)

            # Subtle cast shadow from the left face plane onto the right cheek
            nose_shadow = (
                math.exp(-((nx - split_x - 0.04) / 0.055) ** 2)
                * smoothstep(-aa, 0.04, nx - split_x)
                * 0.11
            )
            cr -= nose_shadow
            cg -= nose_shadow * 0.78
            cb -= nose_shadow * 0.30

            # Subtle top specular glass sheen
            gloss = (1.0 - smoothstep(-0.88, -0.08, ny)) * 0.11
            cr = clamp(cr + gloss)
            cg = clamp(cg + gloss)
            cb = clamp(cb + gloss)

            # Subtle inner rim highlight
            rim = smoothstep(-0.065, -0.012, d_sq) * (1.0 - smoothstep(-0.012, 0.008, d_sq))
            rim_boost = lerp(0.16, 0.08, t_y) * rim
            cr = clamp(cr + rim_boost)
            cg = clamp(cg + rim_boost)
            cb = clamp(cb + rim_boost)

            col = (cr, cg, cb, mask)

            # Finder eyes (two clean rounded vertical capsules)
            d_eye_l = sd_capsule(nx, ny, -0.35, -0.26, -0.35, -0.08, 0.048)
            d_eye_r = sd_capsule(nx, ny, 0.35, -0.26, 0.35, -0.08, 0.048)
            a_eyes = max(
                1.0 - smoothstep(-aa, aa, d_eye_l),
                1.0 - smoothstep(-aa, aa, d_eye_r),
            )
            if a_eyes > 1e-4:
                col = blend_over(col, (0.06, 0.14, 0.30, a_eyes * mask))

            # Finder iconic broad smile arc
            d_smile = sd_arc(nx, ny, 0.0, -0.10, 0.56, 0.78, 0.038)
            a_smile = 1.0 - smoothstep(-aa, aa, d_smile)
            if a_smile > 1e-4:
                col = blend_over(col, (0.06, 0.14, 0.30, a_smile * mask))

            idx = row_off + px * 4
            buf[idx] = int(clamp(col[0]) * 255.0 + 0.5)
            buf[idx + 1] = int(clamp(col[1]) * 255.0 + 0.5)
            buf[idx + 2] = int(clamp(col[2]) * 255.0 + 0.5)
            buf[idx + 3] = int(clamp(col[3]) * 255.0 + 0.5)
    return buf


def render_hyperos_icon(size: int = 160) -> bytearray:
    """Xiaomi HyperOS-inspired squircle icon (Xiaomi orange gradient + crisp 'mi' mark)."""
    buf = bytearray(size * size * 4)
    half = size * 0.5
    inv_half = 1.0 / half
    aa = 1.6 * inv_half

    for py in range(size):
        ny = (py + 0.5 - half) * inv_half
        row_off = py * size * 4
        for px in range(size):
            nx = (px + 0.5 - half) * inv_half

            d_sq = sd_squircle(nx, ny, 0.88, 4.4)
            mask = 1.0 - smoothstep(-aa, aa, d_sq)
            if mask <= 1e-4:
                continue

            # Luminous diagonal Xiaomi orange -> warm amber-coral gradient
            tg = clamp((nx * 0.45 + ny * 0.85 + 0.95) / 1.90)
            cr = lerp(1.00, 0.93, tg)
            cg = lerp(0.50, 0.25, tg)
            cb = lerp(0.08, 0.00, tg)

            # Soft radial highlight at top-left for depth
            glow = math.exp(-((nx + 0.38) ** 2 + (ny + 0.42) ** 2) / 0.55) * 0.16
            cr = clamp(cr + glow * 0.6)
            cg = clamp(cg + glow * 0.9)
            cb = clamp(cb + glow * 0.5)

            # Crisp inner glass bevel rim
            rim = smoothstep(-0.065, -0.012, d_sq) * (1.0 - smoothstep(-0.012, 0.008, d_sq))
            rim_boost = lerp(0.18, 0.06, clamp((ny + 0.88) / 1.76)) * rim
            cr = clamp(cr + rim_boost)
            cg = clamp(cg + rim_boost * 0.85)
            cb = clamp(cb + rim_boost * 0.6)

            col = (cr, cg, cb, mask)

            # Minimalist geometric Xiaomi 'mi' emblem in crisp pure white:
            # 'm' outer arch: left vertical bar, top bar with rounded top-right corner,
            # right vertical bar, and inner center vertical pillar; plus right 'i' bar.
            # Coordinate span: x in [-0.48, +0.48], y in [-0.28, +0.28]
            m_left = -0.47
            m_right = 0.20
            m_top = -0.27
            m_bot = 0.27
            stroke = 0.115

            # Outer rounded-top-right rectangle for 'm' minus interior cutout
            # Use box with top-right radius = 0.20, other corners sharp-ish (0.025)
            mx = nx - (m_left + m_right) * 0.5
            my = ny - (m_top + m_bot) * 0.5
            mbx = (m_right - m_left) * 0.5
            mby = (m_bot - m_top) * 0.5
            tr_rad = 0.21 if (mx > 0.0 and my < 0.0) else 0.022
            d_m_outer = sd_rounded_box(mx, my, mbx, mby, tr_rad)

            # Interior cutout of 'm' (open at bottom)
            in_left = m_left + stroke
            in_right = m_right - stroke
            in_top = m_top + stroke
            in_bot = m_bot + 0.20
            ix = nx - (in_left + in_right) * 0.5
            iy = ny - (in_top + in_bot) * 0.5
            ibx = (in_right - in_left) * 0.5
            iby = (in_bot - in_top) * 0.5
            itr_rad = 0.105 if (ix > 0.0 and iy < 0.0) else 0.018
            d_m_inner = sd_rounded_box(ix, iy, ibx, iby, itr_rad)
            d_m_arch = max(d_m_outer, -d_m_inner)

            # Center pillar inside 'm'
            cx_m = (m_left + m_right) * 0.5
            d_m_mid = sd_rounded_box(
                nx - cx_m,
                ny - (m_top + stroke + 0.065 + m_bot) * 0.5,
                stroke * 0.48,
                (m_bot - (m_top + stroke + 0.065)) * 0.5,
                0.020,
            )

            # Right 'i' vertical bar
            i_cx = 0.405
            d_i_bar = sd_rounded_box(
                nx - i_cx,
                ny - (m_top + m_bot) * 0.5,
                stroke * 0.50,
                mby,
                0.022,
            )

            d_glyph = min(d_m_arch, d_m_mid, d_i_bar)
            a_glyph = 1.0 - smoothstep(-aa, aa, d_glyph)
            if a_glyph > 1e-4:
                # Subtle warm drop shadow behind white glyph
                col = blend_over(col, (1.00, 0.99, 0.98, a_glyph * mask))

            idx = row_off + px * 4
            buf[idx] = int(clamp(col[0]) * 255.0 + 0.5)
            buf[idx + 1] = int(clamp(col[1]) * 255.0 + 0.5)
            buf[idx + 2] = int(clamp(col[2]) * 255.0 + 0.5)
            buf[idx + 3] = int(clamp(col[3]) * 255.0 + 0.5)
    return buf


def write_unxicon(path: Path, width: int, height: int, rgba: bytes | bytearray) -> None:
    assert len(rgba) == width * height * 4
    header = MAGIC + struct.pack("<HHI", width, height, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header + bytes(rgba))


def write_png(path: Path, width: int, height: int, rgba: bytes | bytearray) -> None:
    """Minimal deterministic RGBA PNG writer (stdlib only)."""
    assert len(rgba) == width * height * 4
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)  # Filter type 0 (None)
        raw.extend(rgba[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)


def render_canopy_mockup(
    macos_rgba: bytearray,
    hyperos_rgba: bytearray,
    icon_size: int,
    out_png: Path,
) -> None:
    """Render a 1/2-scale (958x1080) visual mockup of the 1916x2160 270deg Canopy screen."""
    w, h = 958, 1080
    bg = (0x0A, 0x0C, 0x10)
    buf = bytearray(w * h * 4)
    for i in range(0, len(buf), 4):
        buf[i], buf[i + 1], buf[i + 2], buf[i + 3] = bg[0], bg[1], bg[2], 255

    def fill_rrect(x0: int, y0: int, rw: int, rh: int, rad: int, col: tuple[int, int, int], border=None, bw: int = 2):
        cx = x0 + rw * 0.5
        cy = y0 + rh * 0.5
        for yy in range(max(0, y0), min(h, y0 + rh)):
            for xx in range(max(0, x0), min(w, x0 + rw)):
                d = sd_rounded_box(xx + 0.5 - cx, yy + 0.5 - cy, rw * 0.5, rh * 0.5, float(rad))
                if d <= 0.5:
                    idx = (yy * w + xx) * 4
                    c = border if (border is not None and d > -bw) else col
                    buf[idx], buf[idx + 1], buf[idx + 2], buf[idx + 3] = c[0], c[1], c[2], 255

    def blit_icon_half(rgba: bytearray, src_sz: int, dx: int, dy: int):
        dst_sz = src_sz // 2
        for y in range(dst_sz):
            for x in range(dst_sz):
                # 2x2 box downsample
                r = g = b = a = 0
                for oy in (0, 1):
                    for ox in (0, 1):
                        si = ((y * 2 + oy) * src_sz + (x * 2 + ox)) * 4
                        r += rgba[si]
                        g += rgba[si + 1]
                        b += rgba[si + 2]
                        a += rgba[si + 3]
                r //= 4
                g //= 4
                b //= 4
                a //= 4
                if a == 0:
                    continue
                di = ((dy + y) * w + (dx + x)) * 4
                inv = 255 - a
                buf[di] = (r * a + buf[di] * inv) // 255
                buf[di + 1] = (g * a + buf[di + 1] * inv) // 255
                buf[di + 2] = (b * a + buf[di + 2] * inv) // 255

    # Two centered primary cards (1916x2160 logical -> 958x1080 half scale)
    card_w, card_h, gap = 210, 240, 48
    total_w = card_w * 2 + gap
    start_x = (w - total_w) // 2
    card_y = 390
    # Card 0: macOS (selected)
    fill_rrect(start_x, card_y, card_w, card_h, 24, (0x1A, 0x20, 0x2C), border=(0x5E, 0xA8, 0xFF), bw=3)
    blit_icon_half(macos_rgba, icon_size, start_x + (card_w - icon_size // 2) // 2, card_y + 38)
    # Selection pill below icon
    fill_rrect(start_x + 48, card_y + 158, card_w - 96, 36, 12, (0x26, 0x35, 0x4E))

    # Card 1: HyperOS (unselected)
    c1x = start_x + card_w + gap
    fill_rrect(c1x, card_y, card_w, card_h, 24, (0x12, 0x15, 0x1C), border=(0x24, 0x29, 0x34), bw=2)
    blit_icon_half(hyperos_rgba, icon_size, c1x + (card_w - icon_size // 2) // 2, card_y + 38)

    # Bottom utility bar (3 low-saturation pills: Initialize, Restart, Power off)
    pill_w, pill_h, pgap = 128, 38, 18
    utotal = pill_w * 3 + pgap * 2
    ux = (w - utotal) // 2
    uy = 850
    for i in range(3):
        fill_rrect(ux + i * (pill_w + pgap), uy, pill_w, pill_h, 12, (0x14, 0x17, 0x1F), border=(0x25, 0x2B, 0x36), bw=1)

    write_png(out_png, w, h, buf)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, required=True, help="Directory for macos.bin and hyperos.bin")
    ap.add_argument("--preview-dir", type=Path, default=None, help="Optional directory for PNG previews")
    ap.add_argument("--size", type=int, default=160, help="Icon width/height in pixels (default: 160)")
    args = ap.parse_args()

    if not (32 <= args.size <= 512):
        raise SystemExit(f"size must be 32..512, got {args.size}")

    macos = render_macos_icon(args.size)
    hyperos = render_hyperos_icon(args.size)

    write_unxicon(args.out_dir / "macos.bin", args.size, args.size, macos)
    write_unxicon(args.out_dir / "hyperos.bin", args.size, args.size, hyperos)

    if args.preview_dir is not None:
        write_png(args.preview_dir / "macos.png", args.size, args.size, macos)
        write_png(args.preview_dir / "hyperos.png", args.size, args.size, hyperos)
        render_canopy_mockup(macos, hyperos, args.size, args.preview_dir / "canopy-mockup.png")

    print(f"generated {args.size}x{args.size} UNXICON1 icons in {args.out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
