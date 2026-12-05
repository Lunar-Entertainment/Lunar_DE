#!/usr/bin/env python3
"""Generate native multi-size, animated Xcursor mouse themes for Lunar DE.

Renders 8 crisp, supersampled vector cursor themes (24px, 32px, 48px) with soft
drop shadows, anti-aliased strokes, and 12-frame animated wait/progress spinners
directly into standard X11 binary Xcursor format (Xcur), plus preview sheets.
"""

from __future__ import annotations

import math
import os
import shutil
import struct
import sys
from pathlib import Path
from typing import Callable

import cairo
from PIL import Image, ImageFilter

ROOT_DIR = Path(__file__).resolve().parent.parent
OUT_ROOT = ROOT_DIR / "assets" / "cursors"

SIZES = (24, 32, 48)
SS = 6  # 6x supersampling for ultra-smooth anti-aliased rounded corners
XCURSOR_IMAGE_TYPE = 0xFFFD0002

# ---------------------------------------------------------------------------
# Theme Palettes
# ---------------------------------------------------------------------------

THEMES: list[dict[str, object]] = [
    {
        "id": "Lunar-Midnight",
        "name": "Lunar Midnight",
        "comment": "Signature Lunar DE obsidian-black cursor with crisp white rim and sky cyan accent",
        "fill": (0.059, 0.090, 0.165, 1.0),       # #0f172a
        "fill2": (0.118, 0.161, 0.231, 1.0),      # #1e293b
        "stroke": (0.973, 0.980, 0.988, 1.0),     # #f8fafc
        "accent": (0.220, 0.741, 0.973, 1.0),     # #38bdf8
        "accent2": (0.055, 0.647, 0.914, 1.0),    # #0ea5e9
        "shadow": (0.0, 0.0, 0.0, 0.44),
        "danger": (0.957, 0.247, 0.369, 1.0),     # #f43f5e
        "success": (0.204, 0.827, 0.600, 1.0),    # #34d399
    },
    {
        "id": "Lunar-Frost",
        "name": "Lunar Frost",
        "comment": "Luminous frost-white cursor with deep slate edge and cool sky accent",
        "fill": (0.973, 0.980, 0.988, 1.0),       # #f8fafc
        "fill2": (0.886, 0.910, 0.941, 1.0),      # #e2e8f0
        "stroke": (0.059, 0.090, 0.165, 1.0),     # #0f172a
        "accent": (0.008, 0.518, 0.780, 1.0),     # #0284c7
        "accent2": (0.220, 0.741, 0.973, 1.0),    # #38bdf8
        "shadow": (0.0, 0.0, 0.0, 0.34),
        "danger": (0.882, 0.114, 0.282, 1.0),     # #e11d48
        "success": (0.020, 0.588, 0.412, 1.0),    # #059669
    },
    {
        "id": "Lunar-Cyber",
        "name": "Lunar Cyber",
        "comment": "Stealth dark carbon cursor with glowing neon cyan edge",
        "fill": (0.035, 0.051, 0.086, 1.0),       # #090d16
        "fill2": (0.067, 0.102, 0.173, 1.0),      # #111a2c
        "stroke": (0.133, 0.827, 0.933, 1.0),     # #22d3ee
        "accent": (0.404, 0.910, 0.976, 1.0),     # #67e8f9
        "accent2": (0.910, 0.475, 0.976, 1.0),    # #e879f9
        "shadow": (0.02, 0.22, 0.28, 0.48),
        "danger": (0.984, 0.443, 0.522, 1.0),     # #fb7185
        "success": (0.204, 0.827, 0.600, 1.0),    # #34d399
    },
    {
        "id": "Lunar-Aurora",
        "name": "Lunar Aurora",
        "comment": "Deep indigo twilight cursor with violet-lavender edge and aurora glow",
        "fill": (0.118, 0.106, 0.294, 1.0),       # #1e1b4b
        "fill2": (0.192, 0.180, 0.506, 1.0),      # #312e81
        "stroke": (0.929, 0.914, 0.996, 1.0),     # #ede9fe
        "accent": (0.655, 0.545, 0.980, 1.0),     # #a78bfa
        "accent2": (0.204, 0.827, 0.600, 1.0),    # #34d399
        "shadow": (0.05, 0.02, 0.14, 0.46),
        "danger": (0.957, 0.247, 0.369, 1.0),
        "success": (0.204, 0.827, 0.600, 1.0),
    },
    {
        "id": "Lunar-Emerald",
        "name": "Lunar Emerald",
        "comment": "Dark pine-obsidian cursor with mint rim and vibrant emerald highlight",
        "fill": (0.024, 0.149, 0.118, 1.0),       # #06261e
        "fill2": (0.043, 0.239, 0.184, 1.0),      # #0b3d2f
        "stroke": (0.925, 0.992, 0.961, 1.0),     # #ecfdf5
        "accent": (0.063, 0.725, 0.506, 1.0),     # #10b981
        "accent2": (0.204, 0.827, 0.600, 1.0),    # #34d399
        "shadow": (0.0, 0.06, 0.04, 0.45),
        "danger": (0.957, 0.247, 0.369, 1.0),
        "success": (0.204, 0.827, 0.600, 1.0),
    },
    {
        "id": "Lunar-Solar",
        "name": "Lunar Solar",
        "comment": "Warm volcanic charcoal cursor with golden-amber rim and solar core",
        "fill": (0.110, 0.078, 0.051, 1.0),       # #1c140d
        "fill2": (0.204, 0.133, 0.067, 1.0),      # #342211
        "stroke": (0.996, 0.953, 0.780, 1.0),     # #fef3c7
        "accent": (0.961, 0.620, 0.043, 1.0),     # #f59e0b
        "accent2": (0.984, 0.749, 0.141, 1.0),    # #fbbf24
        "shadow": (0.08, 0.03, 0.0, 0.45),
        "danger": (0.937, 0.267, 0.267, 1.0),
        "success": (0.204, 0.827, 0.600, 1.0),
    },
    {
        "id": "Lunar-Crimson",
        "name": "Lunar Crimson",
        "comment": "Matte stealth onyx cursor with vivid rose-crimson border",
        "fill": (0.086, 0.043, 0.059, 1.0),       # #160b0f
        "fill2": (0.180, 0.071, 0.106, 1.0),      # #2e121b
        "stroke": (0.984, 0.443, 0.522, 1.0),     # #fb7185
        "accent": (0.957, 0.247, 0.369, 1.0),     # #f43f5e
        "accent2": (0.996, 0.804, 0.827, 1.0),    # #fecdd3
        "shadow": (0.12, 0.0, 0.03, 0.46),
        "danger": (0.957, 0.247, 0.369, 1.0),
        "success": (0.204, 0.827, 0.600, 1.0),
    },
    {
        "id": "Lunar-Glass",
        "name": "Lunar Glass",
        "comment": "Frosted translucent dark-glass cursor matching Lunar DE glassmorphism",
        "fill": (0.075, 0.114, 0.196, 0.74),      # translucent glass
        "fill2": (0.165, 0.235, 0.369, 0.82),
        "stroke": (0.945, 0.961, 0.976, 0.96),    # crisp glass rim
        "accent": (0.220, 0.741, 0.973, 0.95),    # #38bdf8
        "accent2": (0.580, 0.867, 0.992, 0.90),
        "shadow": (0.0, 0.02, 0.06, 0.36),
        "danger": (0.957, 0.247, 0.369, 0.95),
        "success": (0.204, 0.827, 0.600, 0.95),
    },
]

# Standard X11 + CSS + GTK + Qt + Electron cursor aliases
SYMLINKS: dict[str, list[str]] = {
    "left_ptr": [
        "default", "arrow", "top_left_arrow", "left-arrow",
    ],
    "hand2": [
        "pointer", "hand1", "hand", "pointing_hand",
        "e29285e634086352946a0e7090d73106",
        "9d800788f1b08800ae810202380a0822",
    ],
    "xterm": [
        "text", "ibeam", "sb_up_arrow",
    ],
    "vertical-text": [],
    "grab": [
        "openhand", "hand1_open",
        "9081237383d90e509aa00f00170e968f",
    ],
    "grabbing": [
        "closedhand", "dnd-none", "dnd-move",
        "4498f0e0c1937ffe01fd06f973665830",
        "fcf21c00b30f7e3f83fe0dfd12e71cff",
    ],
    "fleur": [
        "move", "all-scroll", "size_all",
    ],
    "crosshair": [
        "cross", "tcross", "plus", "cross_reverse", "diamond_cross",
    ],
    "cell": [],
    "sb_h_double_arrow": [
        "ew-resize", "col-resize", "size_hor", "h_double_arrow",
        "left_side", "right_side", "w-resize", "e-resize",
        "split_h", "028006030e0e7ebffc7f7070c0600140",
        "14fef782d02440884392942c11205230",
    ],
    "sb_v_double_arrow": [
        "ns-resize", "row-resize", "size_ver", "v_double_arrow",
        "top_side", "bottom_side", "n-resize", "s-resize",
        "split_v", "00008160000006810000408080010002",
        "2870a09082c103050810ffdffffe0204",
    ],
    "bd_double_arrow": [
        "nwse-resize", "size_fdiag", "top_left_corner", "bottom_right_corner",
        "nw-resize", "se-resize", "c7088f0f3e6c8088236ef8e1e3e70000",
    ],
    "fd_double_arrow": [
        "nesw-resize", "size_bdiag", "top_right_corner", "bottom_left_corner",
        "ne-resize", "sw-resize", "fcf1c3c7cd4491d801f1e1c78f100000",
    ],
    "watch": [
        "wait", "clock",
    ],
    "left_ptr_watch": [
        "progress", "half-busy",
        "3ecb610c1bf2410f44200f48c40d3599",
        "08e8e1c95fe2fc01f976f1e063a24ccd",
        "00000000000000020006000e7e9ffc3f",
    ],
    "not-allowed": [
        "crossed_circle", "no-drop", "forbidden", "circle", "pirate",
        "03b6e0fcb3499374a867c041f52298f0",
    ],
    "question_arrow": [
        "help", "whats_this", "left_ptr_help",
        "d9ce0ab605698f320427677b458ad60b",
        "5c6cd98b3f3ebcb1f9c7f1c204630408",
    ],
    "copy": [
        "dnd-copy", "plus_copy",
        "1081e37283d90000800003c07f3ef6bf",
        "6407b0e94181790501fd1e167b474872",
        "b66166c04f8c3109214a4fbd64a50fc8",
    ],
    "alias": [
        "dnd-link", "link",
        "3085a0e285430894940527032f8b26df",
        "640fb0e74195791501fd1ed57b41487f",
        "a2a266d0498c3104214a47bd64ab0fc8",
    ],
    "context-menu": [],
    "zoom-in": [],
    "zoom-out": [],
    "right_ptr": [],
}


# ---------------------------------------------------------------------------
# Rendering Helpers (4x Supersampling + Soft Drop Shadow -> Premul BGRA)
# ---------------------------------------------------------------------------

def _rgba(t: dict[str, object], key: str, alpha_override: float | None = None) -> tuple[float, float, float, float]:
    r, g, b, a = t[key]  # type: ignore[misc]
    return (r, g, b, a if alpha_override is None else alpha_override)


def _render_vector(
    size: int,
    theme: dict[str, object],
    draw_fn: Callable[[cairo.Context, dict[str, object]], None],
    shadow: bool = True,
) -> bytes:
    """Render a cursor in normalized [0..32] coordinates to premultiplied BGRA bytes."""
    hi = size * SS
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, hi, hi)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)
    ctx.scale(hi / 32.0, hi / 32.0)
    draw_fn(ctx, theme)
    surf.flush()

    # Convert premultiplied BGRA (Cairo) -> straight RGBA PIL Image for shadow + Lanczos downsample
    raw = bytes(surf.get_data())
    im_premul = Image.frombuffer("RGBA", (hi, hi), raw, "raw", "BGRA", 0, 1).copy()

    # Unpremultiply safely before Lanczos + shadow composition
    px = im_premul.load()
    if shadow:
        sr, sg, sb, sa = _rgba(theme, "shadow")
        alpha_ch = im_premul.getchannel("A")
        sh_im = Image.new("RGBA", (hi, hi), (int(sr * 255), int(sg * 255), int(sb * 255), 0))
        sh_alpha = alpha_ch.point(lambda v: int(v * sa * 0.88))
        sh_im.putalpha(sh_alpha)
        sh_im = sh_im.filter(ImageFilter.GaussianBlur(radius=max(1.8, hi * 0.036)))
        # Subtle modern down-right shadow offset
        off_x = max(1, int(round(hi * 0.018)))
        off_y = max(1, int(round(hi * 0.034)))
        canvas = Image.new("RGBA", (hi, hi), (0, 0, 0, 0))
        canvas.paste(sh_im, (off_x, off_y))
        # Unpremultiply foreground before alpha_composite
        fg = _unpremultiply_rgba(im_premul)
        canvas = Image.alpha_composite(canvas, fg)
    else:
        canvas = _unpremultiply_rgba(im_premul)

    down = canvas.resize((size, size), Image.Resampling.LANCZOS)
    return _pil_rgba_to_xcursor_bgra(down)


def _unpremultiply_rgba(im: Image.Image) -> Image.Image:
    raw = bytearray(im.tobytes())
    for i in range(0, len(raw), 4):
        a = raw[i + 3]
        if 0 < a < 255:
            raw[i] = min(255, (raw[i] * 255 + a // 2) // a)
            raw[i + 1] = min(255, (raw[i + 1] * 255 + a // 2) // a)
            raw[i + 2] = min(255, (raw[i + 2] * 255 + a // 2) // a)
    return Image.frombytes("RGBA", im.size, bytes(raw))


def _pil_rgba_to_xcursor_bgra(im: Image.Image) -> bytes:
    """Convert straight RGBA PIL image to little-endian premultiplied ARGB (bytes B,G,R,A)."""
    raw = im.tobytes()
    out = bytearray(len(raw))
    for i in range(0, len(raw), 4):
        r, g, b, a = raw[i], raw[i + 1], raw[i + 2], raw[i + 3]
        if a == 0:
            continue
        if a == 255:
            out[i] = b
            out[i + 1] = g
            out[i + 2] = r
            out[i + 3] = 255
        else:
            out[i] = (b * a + 127) // 255
            out[i + 1] = (g * a + 127) // 255
            out[i + 2] = (r * a + 127) // 255
            out[i + 3] = a
    return bytes(out)


def _write_xcursor(path: Path, frames: list[tuple[int, int, int, int, bytes]]) -> None:
    """Write native X11 Xcursor binary file.
    frames: list of (nominal_size, xhot, yhot, delay_ms, premul_bgra_bytes)
    """
    ntoc = len(frames)
    header_size = 16
    toc_size = ntoc * 12
    offset = header_size + toc_size

    toc_bytes = bytearray()
    chunks = bytearray()
    for sz, xhot, yhot, delay, pixels in frames:
        toc_bytes.extend(struct.pack("<III", XCURSOR_IMAGE_TYPE, sz, offset))
        chunk_hdr = struct.pack(
            "<IIIIIIIII",
            36, XCURSOR_IMAGE_TYPE, sz, 1,
            sz, sz,
            max(0, min(sz - 1, xhot)),
            max(0, min(sz - 1, yhot)),
            delay,
        )
        chunks.extend(chunk_hdr)
        chunks.extend(pixels)
        offset += len(chunk_hdr) + len(pixels)

    file_hdr = struct.pack("<4sIII", b"Xcur", 16, 0x00010000, ntoc)
    path.write_bytes(file_hdr + toc_bytes + chunks)


def _rounded_polygon(
    ctx: cairo.Context,
    pts: list[tuple[float, float]],
    radii: float | list[float],
) -> None:
    """Trace a closed polygon with smooth tangent Bezier corner fillets at every vertex."""
    n = len(pts)
    if n < 3:
        return
    r_list = [radii] * n if isinstance(radii, (int, float)) else list(radii)
    starts: list[tuple[float, float]] = []
    ends: list[tuple[float, float]] = []
    for i in range(n):
        p_prev = pts[(i - 1) % n]
        p_curr = pts[i]
        p_next = pts[(i + 1) % n]
        v1x, v1y = p_prev[0] - p_curr[0], p_prev[1] - p_curr[1]
        v2x, v2y = p_next[0] - p_curr[0], p_next[1] - p_curr[1]
        l1 = math.hypot(v1x, v1y)
        l2 = math.hypot(v2x, v2y)
        if l1 < 1e-6 or l2 < 1e-6:
            starts.append(p_curr)
            ends.append(p_curr)
            continue
        r = max(0.0, min(r_list[i], l1 * 0.45, l2 * 0.45))
        starts.append((p_curr[0] + v1x / l1 * r, p_curr[1] + v1y / l1 * r))
        ends.append((p_curr[0] + v2x / l2 * r, p_curr[1] + v2y / l2 * r))

    ctx.new_sub_path()
    ctx.move_to(*ends[-1])
    for i in range(n):
        p_curr = pts[i]
        s = starts[i]
        e = ends[i]
        ctx.line_to(*s)
        # Smooth cubic approximation of a quadratic fillet through vertex p_curr
        c1x = s[0] + (2.0 / 3.0) * (p_curr[0] - s[0])
        c1y = s[1] + (2.0 / 3.0) * (p_curr[1] - s[1])
        c2x = e[0] + (2.0 / 3.0) * (p_curr[0] - e[0])
        c2y = e[1] + (2.0 / 3.0) * (p_curr[1] - e[1])
        ctx.curve_to(c1x, c1y, c2x, c2y, e[0], e[1])
    ctx.close_path()


def _fill_grad(ctx: cairo.Context, theme: dict[str, object], x0: float, y0: float, x1: float, y1: float) -> None:
    pat = cairo.LinearGradient(x0, y0, x1, y1)
    pat.add_color_stop_rgba(0.0, *_rgba(theme, "fill2"))
    pat.add_color_stop_rgba(1.0, *_rgba(theme, "fill"))
    ctx.set_source(pat)


def _stroke_and_fill(ctx: cairo.Context, theme: dict[str, object], lw: float = 1.55,
                     gx0: float = 4, gy0: float = 4, gx1: float = 26, gy1: float = 28) -> None:
    ctx.set_line_join(cairo.LINE_JOIN_ROUND)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    _fill_grad(ctx, theme, gx0, gy0, gx1, gy1)
    ctx.fill_preserve()
    # Subtle inner glass sheen along top-left edge for modern depth
    ctx.save()
    ctx.clip_preserve()
    sheen = cairo.LinearGradient(gx0, gy0, gx1, gy1)
    sheen.add_color_stop_rgba(0.0, 1.0, 1.0, 1.0, 0.14)
    sheen.add_color_stop_rgba(0.45, 1.0, 1.0, 1.0, 0.02)
    sheen.add_color_stop_rgba(1.0, 0.0, 0.0, 0.0, 0.0)
    ctx.set_source(sheen)
    ctx.paint()
    ctx.restore()
    ctx.set_source_rgba(*_rgba(theme, "stroke"))
    ctx.set_line_width(lw)
    ctx.stroke()


# ---------------------------------------------------------------------------
# Vector Cursor Shapes (32x32 design space — Modern Smooth Rounded Geometry)
# ---------------------------------------------------------------------------

def draw_left_ptr(ctx: cairo.Context, theme: dict[str, object], scale: float = 1.0,
                  ox: float = 0.0, oy: float = 0.0) -> None:
    ctx.save()
    ctx.translate(ox, oy)
    ctx.scale(scale, scale)

    # Modern Bibata/macOS-inspired sculpted pointer:
    # Smoothly rounded precision tip, gently curved wings, soft rounded outer corners,
    # and an organic concave inner sweep flowing into a sleek pill-rounded tail.
    ctx.move_to(6.2, 3.8)
    # Soft rounded apex (hotspot at 5.2, 3.2)
    ctx.curve_to(5.1, 2.9, 4.7, 3.6, 4.7, 5.0)
    # Smooth left spine curving gently down to rounded bottom-left wing
    ctx.curve_to(4.7, 10.6, 4.8, 16.5, 4.9, 20.6)
    ctx.curve_to(4.95, 22.3, 6.2, 22.9, 7.6, 21.8)
    # Smooth inner left notch flowing into tail
    ctx.curve_to(8.8, 20.8, 9.6, 19.9, 10.3, 19.6)
    ctx.curve_to(10.8, 19.4, 11.2, 20.1, 11.7, 21.2)
    # Sleek tapered rounded tail
    ctx.line_to(13.2, 24.8)
    ctx.curve_to(13.8, 26.2, 15.4, 26.7, 16.6, 26.0)
    ctx.curve_to(17.7, 25.3, 17.9, 23.9, 17.2, 22.5)
    ctx.line_to(15.5, 19.0)
    # Smooth inner right notch sweeping cleanly to rounded right wing
    ctx.curve_to(15.0, 18.0, 15.4, 17.5, 16.6, 17.4)
    ctx.curve_to(17.8, 17.3, 19.1, 17.2, 20.1, 17.1)
    ctx.curve_to(21.7, 16.9, 22.1, 15.5, 20.9, 14.3)
    # Gently bowed modern right edge sweeping back to apex
    ctx.curve_to(16.9, 10.7, 11.2, 6.8, 6.2, 3.8)
    ctx.close_path()
    _stroke_and_fill(ctx, theme, lw=1.6, gx0=4.5, gy0=3.0, gx1=21.0, gy1=26.0)

    # Subtle curved inner accent gleam following the left spine
    ctx.move_to(7.5, 8.2)
    ctx.curve_to(7.5, 11.5, 7.55, 14.3, 7.6, 16.7)
    ctx.set_source_rgba(*_rgba(theme, "accent", 0.72))
    ctx.set_line_width(1.2)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.stroke()
    ctx.restore()


def draw_right_ptr(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    ctx.translate(32.0, 0.0)
    ctx.scale(-1.0, 1.0)
    draw_left_ptr(ctx, theme)
    ctx.restore()


def draw_hand_pointer(ctx: cairo.Context, theme: dict[str, object]) -> None:
    # Smooth modern rounded pointing hand (hotspot at fingertip 12, 4)
    ctx.save()
    ctx.move_to(12.2, 3.4)
    # Rounded index fingertip
    ctx.curve_to(13.8, 3.4, 14.6, 4.5, 14.6, 6.1)
    ctx.line_to(14.6, 11.8)
    # Smooth rounded middle finger
    ctx.curve_to(15.2, 10.9, 17.1, 10.9, 17.9, 11.9)
    ctx.curve_to(18.3, 12.4, 18.4, 13.0, 18.4, 13.6)
    # Smooth rounded ring finger
    ctx.curve_to(19.1, 12.7, 20.9, 12.8, 21.7, 13.8)
    ctx.curve_to(22.1, 14.3, 22.2, 15.0, 22.2, 15.6)
    # Smooth rounded pinky & outer palm curve
    ctx.curve_to(22.9, 14.9, 24.5, 15.3, 25.0, 16.6)
    ctx.curve_to(25.6, 18.1, 25.4, 20.4, 24.7, 22.5)
    ctx.curve_to(23.7, 25.5, 21.5, 27.6, 17.8, 27.7)
    ctx.line_to(13.6, 27.7)
    ctx.curve_to(10.8, 27.7, 9.1, 26.2, 7.6, 23.7)
    ctx.curve_to(6.6, 22.0, 5.7, 20.2, 4.8, 18.5)
    # Soft rounded thumb
    ctx.curve_to(3.9, 16.9, 4.9, 14.9, 6.7, 14.9)
    ctx.curve_to(8.0, 14.9, 8.9, 15.8, 9.8, 17.1)
    ctx.line_to(9.8, 6.1)
    ctx.curve_to(9.8, 4.5, 10.6, 3.4, 12.2, 3.4)
    ctx.close_path()
    _stroke_and_fill(ctx, theme, lw=1.55, gx0=5, gy0=3.5, gx1=25, gy1=27.5)

    # Soft pill highlight on fingertip
    ctx.arc(12.2, 6.2, 1.15, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "accent", 0.90))
    ctx.fill()

    # Subtle rounded knuckle creases
    ctx.set_source_rgba(*_rgba(theme, "stroke", 0.34))
    ctx.set_line_width(1.05)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    for lx, y0, y1 in ((14.6, 14.6, 18.4), (18.3, 15.2, 18.8), (21.9, 16.2, 19.2)):
        ctx.move_to(lx, y0)
        ctx.line_to(lx, y1)
    ctx.stroke()
    ctx.restore()


def draw_xterm(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    # Sleek modern smooth-curved I-beam with soft rounded serifs
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.set_line_join(cairo.LINE_JOIN_ROUND)

    def _path() -> None:
        ctx.move_to(11.6, 5.2)
        ctx.curve_to(13.8, 5.2, 15.2, 6.0, 16.0, 7.6)
        ctx.curve_to(16.8, 6.0, 18.2, 5.2, 20.4, 5.2)
        ctx.move_to(16.0, 7.3)
        ctx.line_to(16.0, 24.7)
        ctx.move_to(11.6, 26.8)
        ctx.curve_to(13.8, 26.8, 15.2, 26.0, 16.0, 24.4)
        ctx.curve_to(16.8, 26.0, 18.2, 26.8, 20.4, 26.8)

    # Outer stroke
    _path()
    ctx.set_source_rgba(*_rgba(theme, "stroke"))
    ctx.set_line_width(4.1)
    ctx.stroke()
    # Inner fill
    _path()
    ctx.set_source_rgba(*_rgba(theme, "fill"))
    ctx.set_line_width(1.85)
    ctx.stroke()
    # Smooth accent center pill
    ctx.move_to(13.6, 16.0)
    ctx.line_to(18.4, 16.0)
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.set_line_width(1.6)
    ctx.stroke()
    ctx.restore()


def draw_vertical_text(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    ctx.translate(16.0, 16.0)
    ctx.rotate(math.pi / 2.0)
    ctx.translate(-16.0, -16.0)
    draw_xterm(ctx, theme)
    ctx.restore()


def draw_grab(ctx: cairo.Context, theme: dict[str, object], closed: bool = False) -> None:
    ctx.save()
    if not closed:
        # Smooth modern open hand with softly rounded fingertips & valleys
        ctx.move_to(8.8, 14.8)
        ctx.line_to(8.8, 8.6)
        ctx.curve_to(8.8, 6.8, 11.4, 6.8, 11.4, 8.6)
        ctx.line_to(11.4, 12.2)
        ctx.curve_to(11.4, 12.6, 11.9, 12.6, 11.9, 12.0)
        ctx.line_to(11.9, 6.4)
        ctx.curve_to(11.9, 4.6, 14.6, 4.6, 14.6, 6.4)
        ctx.line_to(14.6, 11.8)
        ctx.curve_to(14.6, 12.4, 15.2, 12.4, 15.2, 11.8)
        ctx.line_to(15.2, 6.8)
        ctx.curve_to(15.2, 5.0, 17.9, 5.0, 17.9, 6.8)
        ctx.line_to(17.9, 12.4)
        ctx.curve_to(17.9, 13.0, 18.5, 13.0, 18.5, 12.4)
        ctx.line_to(18.5, 9.2)
        ctx.curve_to(18.5, 7.5, 21.3, 7.5, 21.3, 9.2)
        ctx.line_to(21.3, 18.4)
        ctx.curve_to(21.3, 23.4, 18.4, 26.6, 14.4, 26.6)
        ctx.curve_to(10.4, 26.6, 8.1, 24.4, 6.2, 20.8)
        ctx.line_to(4.6, 17.2)
        ctx.curve_to(3.7, 15.4, 5.4, 13.6, 7.1, 14.5)
        ctx.curve_to(7.8, 14.9, 8.4, 15.5, 8.8, 15.9)
        ctx.close_path()
    else:
        # Smooth rounded gripping fist
        ctx.move_to(8.8, 14.0)
        ctx.curve_to(8.8, 10.9, 11.7, 10.5, 12.3, 12.3)
        ctx.curve_to(12.7, 10.3, 15.7, 10.1, 16.3, 12.1)
        ctx.curve_to(16.9, 10.5, 19.7, 10.7, 20.1, 12.7)
        ctx.curve_to(21.3, 11.7, 23.6, 12.6, 23.6, 14.9)
        ctx.line_to(23.6, 19.4)
        ctx.curve_to(23.6, 24.1, 20.3, 26.7, 15.8, 26.7)
        ctx.curve_to(11.3, 26.7, 8.3, 24.3, 7.1, 20.6)
        ctx.line_to(6.2, 17.4)
        ctx.curve_to(5.5, 15.2, 7.2, 13.4, 8.8, 14.0)
        ctx.close_path()
    _stroke_and_fill(ctx, theme, lw=1.55, gx0=5, gy0=5, gx1=23, gy1=26.5)
    # Smooth accent pill on palm
    ctx.move_to(11.8, 21.5)
    ctx.line_to(18.4, 21.5)
    ctx.set_source_rgba(*_rgba(theme, "accent", 0.80))
    ctx.set_line_width(1.65)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.stroke()
    ctx.restore()


def draw_fleur(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    ctx.translate(16.0, 16.0)
    # Modern 4-way move cursor with smooth rounded tips, wings, and inner fillets
    poly = [
        (0.0, -12.3), (4.4, -7.2), (1.95, -7.2), (1.95, -1.95),
        (7.2, -1.95), (7.2, -4.4), (12.3, 0.0), (7.2, 4.4),
        (7.2, 1.95), (1.95, 1.95), (1.95, 7.2), (4.4, 7.2),
        (0.0, 12.3), (-4.4, 7.2), (-1.95, 7.2), (-1.95, 1.95),
        (-7.2, 1.95), (-7.2, 4.4), (-12.3, 0.0), (-7.2, -4.4),
        (-7.2, -1.95), (-1.95, -1.95), (-1.95, -7.2), (-4.4, -7.2),
    ]
    # Per-vertex fillet radii: smooth tips (1.35), smooth wings (1.15), soft inner joints (1.0)
    radii = [
        1.35, 1.15, 0.95, 1.15,
        0.95, 1.15, 1.35, 1.15,
        0.95, 1.15, 0.95, 1.15,
        1.35, 1.15, 0.95, 1.15,
        0.95, 1.15, 1.35, 1.15,
        0.95, 1.15, 0.95, 1.15,
    ]
    _rounded_polygon(ctx, poly, radii)
    _stroke_and_fill(ctx, theme, lw=1.45, gx0=-12, gy0=-12, gx1=12, gy1=12)
    ctx.arc(0.0, 0.0, 1.85, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.fill()
    ctx.restore()


def draw_double_arrow(ctx: cairo.Context, theme: dict[str, object], angle_deg: float) -> None:
    ctx.save()
    ctx.translate(16.0, 16.0)
    ctx.rotate(math.radians(angle_deg))
    # Modern double-headed resize arrow with smoothly filleted tips, wings & inner notches
    poly = [
        (-12.4, 0.0), (-6.6, -4.9), (-6.6, -2.15),
        (6.6, -2.15), (6.6, -4.9), (12.4, 0.0),
        (6.6, 4.9), (6.6, 2.15), (-6.6, 2.15),
        (-6.6, 4.9),
    ]
    radii = [
        1.5, 1.25, 1.05,
        1.05, 1.25, 1.5,
        1.25, 1.05, 1.05,
        1.25,
    ]
    _rounded_polygon(ctx, poly, radii)
    _stroke_and_fill(ctx, theme, lw=1.45, gx0=-12, gy0=-5, gx1=12, gy1=5)
    # Smooth accent center pill
    ctx.move_to(-3.4, 0.0)
    ctx.line_to(3.4, 0.0)
    ctx.set_source_rgba(*_rgba(theme, "accent", 0.92))
    ctx.set_line_width(1.4)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.stroke()
    ctx.restore()


def draw_crosshair(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    # 4 crisp precision pill segments with open center reticle
    segs = [
        ((16.0, 4.6), (16.0, 12.0)),
        ((16.0, 20.0), (16.0, 27.4)),
        ((4.6, 16.0), (12.0, 16.0)),
        ((20.0, 16.0), (27.4, 16.0)),
    ]
    for (x0, y0), (x1, y1) in segs:
        ctx.move_to(x0, y0)
        ctx.line_to(x1, y1)
    ctx.set_source_rgba(*_rgba(theme, "stroke"))
    ctx.set_line_width(3.9)
    ctx.stroke()
    for (x0, y0), (x1, y1) in segs:
        ctx.move_to(x0, y0)
        ctx.line_to(x1, y1)
    ctx.set_source_rgba(*_rgba(theme, "fill"))
    ctx.set_line_width(1.75)
    ctx.stroke()

    # Center precision dot with crisp subtle ring
    ctx.arc(16.0, 16.0, 1.65, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.fill()
    ctx.restore()


def draw_cell(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    # Modern soft-rounded spreadsheet plus with filleted outer ends & concave inner corners
    poly = [
        (13.3, 5.0), (18.7, 5.0), (18.7, 13.3), (27.0, 13.3),
        (27.0, 18.7), (18.7, 18.7), (18.7, 27.0), (13.3, 27.0),
        (13.3, 18.7), (5.0, 18.7), (5.0, 13.3), (13.3, 13.3),
    ]
    radii = [
        2.1, 2.1, 1.6, 2.1,
        2.1, 1.6, 2.1, 2.1,
        1.6, 2.1, 2.1, 1.6,
    ]
    _rounded_polygon(ctx, poly, radii)
    _stroke_and_fill(ctx, theme, lw=1.55, gx0=5, gy0=5, gx1=27, gy1=27)
    ctx.restore()


def draw_spinner_ring(ctx: cairo.Context, theme: dict[str, object], cx: float, cy: float,
                      r: float, phase: float) -> None:
    ctx.save()
    # Dark translucent backing disc
    ctx.arc(cx, cy, r + 1.4, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "fill", 0.94))
    ctx.fill()
    ctx.arc(cx, cy, r + 1.4, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "stroke", 0.88))
    ctx.set_line_width(1.25)
    ctx.stroke()

    # Subtle track ring
    ctx.arc(cx, cy, r - 1.5, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "stroke", 0.18))
    ctx.set_line_width(max(1.8, r * 0.30))
    ctx.stroke()

    # Primary sweeping orbital arc
    a0 = phase
    a1 = phase + math.pi * 1.15
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.arc(cx, cy, r - 1.5, a0, a1)
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.set_line_width(max(2.0, r * 0.33))
    ctx.stroke()

    # Secondary complementary arc
    ctx.arc(cx, cy, r - 1.5, a1 + 0.55, a1 + 1.15)
    ctx.set_source_rgba(*_rgba(theme, "accent2", 0.72))
    ctx.set_line_width(max(1.5, r * 0.24))
    ctx.stroke()
    ctx.restore()


def draw_watch_frame(ctx: cairo.Context, theme: dict[str, object], frame_idx: int, total: int = 12) -> None:
    phase = (frame_idx / total) * math.tau - math.pi / 2.0
    draw_spinner_ring(ctx, theme, 16.0, 16.0, 9.6, phase)


def draw_progress_frame(ctx: cairo.Context, theme: dict[str, object], frame_idx: int, total: int = 12) -> None:
    draw_left_ptr(ctx, theme, scale=0.84, ox=-0.5, oy=-0.5)
    phase = (frame_idx / total) * math.tau - math.pi / 2.0
    draw_spinner_ring(ctx, theme, 21.8, 22.0, 6.4, phase)


def draw_not_allowed(ctx: cairo.Context, theme: dict[str, object]) -> None:
    ctx.save()
    ctx.arc(16.0, 16.0, 10.2, 0, math.tau)
    _stroke_and_fill(ctx, theme, lw=1.6, gx0=6, gy0=6, gx1=26, gy1=26)
    ctx.arc(16.0, 16.0, 6.8, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "danger"))
    ctx.set_line_width(2.4)
    ctx.stroke()
    ctx.move_to(11.3, 11.3)
    ctx.line_to(20.7, 20.7)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.set_line_width(2.5)
    ctx.stroke()
    ctx.restore()


def _draw_badge(ctx: cairo.Context, theme: dict[str, object], cx: float, cy: float,
                r: float, bg_key: str) -> None:
    ctx.arc(cx, cy, r, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, bg_key))
    ctx.fill()
    ctx.arc(cx, cy, r, 0, math.tau)
    ctx.set_source_rgba(*_rgba(theme, "stroke"))
    ctx.set_line_width(1.3)
    ctx.stroke()


def draw_question_arrow(ctx: cairo.Context, theme: dict[str, object]) -> None:
    draw_left_ptr(ctx, theme, scale=0.84, ox=-0.5, oy=-0.5)
    cx, cy = 22.0, 22.2
    _draw_badge(ctx, theme, cx, cy, 6.2, "accent")
    # Crisp "?" glyph
    ctx.save()
    ctx.set_source_rgba(1.0, 1.0, 1.0, 1.0)
    ctx.set_line_width(1.65)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.arc(cx, cy - 1.5, 2.0, math.radians(200), math.radians(40))
    ctx.line_to(cx, cy + 1.0)
    ctx.stroke()
    ctx.arc(cx, cy + 3.2, 0.95, 0, math.tau)
    ctx.fill()
    ctx.restore()


def draw_copy(ctx: cairo.Context, theme: dict[str, object]) -> None:
    draw_left_ptr(ctx, theme, scale=0.84, ox=-0.5, oy=-0.5)
    cx, cy = 22.0, 22.2
    _draw_badge(ctx, theme, cx, cy, 6.0, "success")
    ctx.save()
    ctx.set_source_rgba(1.0, 1.0, 1.0, 1.0)
    ctx.set_line_width(1.8)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.move_to(cx - 3.0, cy)
    ctx.line_to(cx + 3.0, cy)
    ctx.move_to(cx, cy - 3.0)
    ctx.line_to(cx, cy + 3.0)
    ctx.stroke()
    ctx.restore()


def draw_alias(ctx: cairo.Context, theme: dict[str, object]) -> None:
    draw_left_ptr(ctx, theme, scale=0.84, ox=-0.5, oy=-0.5)
    cx, cy = 22.0, 22.2
    _draw_badge(ctx, theme, cx, cy, 6.0, "accent")
    # Curved shortcut arrow
    ctx.save()
    ctx.set_source_rgba(1.0, 1.0, 1.0, 1.0)
    ctx.set_line_width(1.6)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.set_line_join(cairo.LINE_JOIN_ROUND)
    ctx.move_to(cx - 2.6, cy + 2.4)
    ctx.curve_to(cx - 2.4, cy - 1.2, cx - 0.2, cy - 2.0, cx + 2.4, cy - 2.0)
    ctx.stroke()
    ctx.move_to(cx + 0.6, cy - 3.6)
    ctx.line_to(cx + 2.7, cy - 2.0)
    ctx.line_to(cx + 0.6, cy - 0.2)
    ctx.stroke()
    ctx.restore()


def draw_context_menu(ctx: cairo.Context, theme: dict[str, object]) -> None:
    draw_left_ptr(ctx, theme, scale=0.84, ox=-0.5, oy=-0.5)
    ctx.save()
    x, y, w, h = 16.4, 16.8, 11.4, 10.6
    r = 2.8
    ctx.new_sub_path()
    ctx.arc(x + w - r, y + r, r, -math.pi / 2, 0)
    ctx.arc(x + w - r, y + h - r, r, 0, math.pi / 2)
    ctx.arc(x + r, y + h - r, r, math.pi / 2, math.pi)
    ctx.arc(x + r, y + r, r, math.pi, 3 * math.pi / 2)
    ctx.close_path()
    _stroke_and_fill(ctx, theme, lw=1.35, gx0=x, gy0=y, gx1=x + w, gy1=y + h)
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.set_line_width(1.3)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    for dy in (3.0, 5.4, 7.8):
        ctx.move_to(x + 2.6, y + dy)
        ctx.line_to(x + w - 2.6, y + dy)
    ctx.stroke()
    ctx.restore()


def draw_zoom(ctx: cairo.Context, theme: dict[str, object], zoom_in: bool = True) -> None:
    ctx.save()
    # Handle
    ctx.move_to(19.5, 19.5)
    ctx.line_to(26.8, 26.8)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.set_source_rgba(*_rgba(theme, "stroke"))
    ctx.set_line_width(5.0)
    ctx.stroke()
    ctx.move_to(19.5, 19.5)
    ctx.line_to(26.8, 26.8)
    ctx.set_source_rgba(*_rgba(theme, "fill"))
    ctx.set_line_width(2.4)
    ctx.stroke()

    # Lens
    ctx.arc(13.5, 13.5, 8.2, 0, math.tau)
    _stroke_and_fill(ctx, theme, lw=1.8, gx0=5, gy0=5, gx1=22, gy1=22)

    # +/- symbol
    ctx.set_source_rgba(*_rgba(theme, "accent"))
    ctx.set_line_width(2.0)
    ctx.set_line_cap(cairo.LINE_CAP_ROUND)
    ctx.move_to(10.0, 13.5)
    ctx.line_to(17.0, 13.5)
    if zoom_in:
        ctx.move_to(13.5, 10.0)
        ctx.line_to(13.5, 17.0)
    ctx.stroke()
    ctx.restore()


# ---------------------------------------------------------------------------
# Cursor Table: name -> (hotspot_32_x, hotspot_32_y, draw_fn_or_anim)
# ---------------------------------------------------------------------------

# Hotspots aligned to smooth rounded apex (5.2, 3.3) -> mirrors to (26.8, 3.3)
STATIC_CURSORS: dict[str, tuple[float, float, Callable[[cairo.Context, dict[str, object]], None]]] = {
    "left_ptr": (5.2, 3.3, draw_left_ptr),
    "right_ptr": (26.8, 3.3, draw_right_ptr),
    "hand2": (12.2, 3.8, draw_hand_pointer),
    "xterm": (16.0, 16.0, draw_xterm),
    "vertical-text": (16.0, 16.0, draw_vertical_text),
    "grab": (15.0, 14.0, lambda c, t: draw_grab(c, t, closed=False)),
    "grabbing": (15.0, 16.0, lambda c, t: draw_grab(c, t, closed=True)),
    "fleur": (16.0, 16.0, draw_fleur),
    "crosshair": (16.0, 16.0, draw_crosshair),
    "cell": (16.0, 16.0, draw_cell),
    "sb_h_double_arrow": (16.0, 16.0, lambda c, t: draw_double_arrow(c, t, 0.0)),
    "sb_v_double_arrow": (16.0, 16.0, lambda c, t: draw_double_arrow(c, t, 90.0)),
    "bd_double_arrow": (16.0, 16.0, lambda c, t: draw_double_arrow(c, t, 45.0)),
    "fd_double_arrow": (16.0, 16.0, lambda c, t: draw_double_arrow(c, t, -45.0)),
    "not-allowed": (16.0, 16.0, draw_not_allowed),
    "question_arrow": (4.0, 2.5, draw_question_arrow),
    "copy": (4.0, 2.5, draw_copy),
    "alias": (4.0, 2.5, draw_alias),
    "context-menu": (4.0, 2.5, draw_context_menu),
    "zoom-in": (13.5, 13.5, lambda c, t: draw_zoom(c, t, zoom_in=True)),
    "zoom-out": (13.5, 13.5, lambda c, t: draw_zoom(c, t, zoom_in=False)),
}

ANIMATED_CURSORS: dict[str, tuple[float, float, int, int, Callable[[cairo.Context, dict[str, object], int, int], None]]] = {
    "watch": (16.0, 16.0, 12, 60, draw_watch_frame),
    "left_ptr_watch": (4.0, 2.5, 12, 60, draw_progress_frame),
}


def _render_preview_png(theme: dict[str, object], out_path: Path) -> None:
    """Render a crisp 240x54 preview strip showing 6 signature cursors for lunar-settings."""
    w, h = 240, 54
    surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, w, h)
    ctx = cairo.Context(surf)
    ctx.set_antialias(cairo.ANTIALIAS_BEST)

    # Subtle dark-to-slate gradient background with tiny grid hint
    pat = cairo.LinearGradient(0, 0, w, h)
    pat.add_color_stop_rgba(0.0, 0.07, 0.09, 0.14, 1.0)
    pat.add_color_stop_rgba(0.65, 0.10, 0.13, 0.20, 1.0)
    pat.add_color_stop_rgba(1.0, 0.18, 0.22, 0.30, 1.0)
    ctx.set_source(pat)
    ctx.rectangle(0, 0, w, h)
    ctx.fill()

    # Subtle accent bar at bottom
    ctx.set_source_rgba(*_rgba(theme, "accent", 0.55))
    ctx.rectangle(0, h - 2.5, w, 2.5)
    ctx.fill()

    surf.flush()
    base = Image.frombuffer("RGBA", (w, h), bytes(surf.get_data()), "raw", "BGRA", 0, 1).copy()
    base = _unpremultiply_rgba(base)

    preview_fns: list[Callable[[cairo.Context, dict[str, object]], None]] = [
        draw_left_ptr,
        draw_hand_pointer,
        draw_xterm,
        draw_fleur,
        lambda c, t: draw_double_arrow(c, t, -45.0),
        lambda c, t: draw_watch_frame(c, t, 2, 12),
    ]
    icon_sz = 34
    step = (w - 16) // len(preview_fns)
    for i, fn in enumerate(preview_fns):
        bgra = _render_vector(icon_sz, theme, fn, shadow=True)
        im_pre = Image.frombytes("RGBA", (icon_sz, icon_sz), bgra, "raw", "BGRA")
        im_fg = _unpremultiply_rgba(im_pre)
        px = 8 + i * step + (step - icon_sz) // 2
        py = (h - 2 - icon_sz) // 2
        base.alpha_composite(im_fg, (px, py))

    base.save(out_path, format="PNG", optimize=True)


def build_theme(theme: dict[str, object]) -> None:
    tid = str(theme["id"])
    tdir = OUT_ROOT / tid
    cdir = tdir / "cursors"
    if tdir.exists():
        shutil.rmtree(tdir)
    cdir.mkdir(parents=True, exist_ok=True)

    # 1. Static cursors (multi-size 24, 32, 48)
    for cname, (hx, hy, draw_fn) in STATIC_CURSORS.items():
        frames = []
        for sz in SIZES:
            pixels = _render_vector(sz, theme, draw_fn, shadow=True)
            frames.append((sz, int(round(hx * sz / 32.0)), int(round(hy * sz / 32.0)), 0, pixels))
        _write_xcursor(cdir / cname, frames)

    # 2. Animated cursors (12 frames x 3 sizes)
    for cname, (hx, hy, nframes, delay_ms, anim_fn) in ANIMATED_CURSORS.items():
        frames = []
        for sz in SIZES:
            shx = int(round(hx * sz / 32.0))
            shy = int(round(hy * sz / 32.0))
            for fi in range(nframes):
                pixels = _render_vector(sz, theme, lambda c, t, _fi=fi: anim_fn(c, t, _fi, nframes), shadow=True)
                frames.append((sz, shx, shy, delay_ms, pixels))
        _write_xcursor(cdir / cname, frames)

    # 3. Standard symlinks
    for target, aliases in SYMLINKS.items():
        if not (cdir / target).exists():
            continue
        for alias in aliases:
            link_path = cdir / alias
            if link_path.exists() or link_path.is_symlink():
                link_path.unlink()
            os.symlink(target, link_path)

    # 4. index.theme & cursor.theme metadata
    idx_text = (
        "[Icon Theme]\n"
        f"Name={theme['name']}\n"
        f"Comment={theme['comment']}\n"
        "Inherits=Adwaita\n"
    )
    (tdir / "index.theme").write_text(idx_text, encoding="utf-8")
    (tdir / "cursor.theme").write_text(idx_text, encoding="utf-8")

    # 5. Visual preview strip for Lunar Settings
    _render_preview_png(theme, tdir / "preview.png")


def main() -> int:
    OUT_ROOT.mkdir(parents=True, exist_ok=True)
    for theme in THEMES:
        sys.stdout.write(f"[cursors] Building {theme['id']}...\n")
        sys.stdout.flush()
        build_theme(theme)

    # Also build a combined showcase grid PNG in /tmp for quick visual inspection
    total_bytes = sum(p.stat().st_size for p in OUT_ROOT.rglob("*") if p.is_file() and not p.is_symlink())
    print(f"[cursors] Built {len(THEMES)} Lunar DE cursor themes in {OUT_ROOT} ({total_bytes / (1024*1024):.2f} MiB total)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
