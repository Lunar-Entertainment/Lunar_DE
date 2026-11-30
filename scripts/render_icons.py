#!/usr/bin/env python3
"""Batch-rasterize SVG/XPM/ASAR desktop icons to cached PNGs using GdkPixbuf."""

import json
import os
import struct
import sys

try:
    import gi
    gi.require_version("GdkPixbuf", "2.0")
    from gi.repository import GdkPixbuf
except Exception:
    sys.exit(0)


def _walk_asar_pngs(node: dict, prefix: str = "") -> list[tuple[str, int, int]]:
    hits: list[tuple[str, int, int]] = []
    files = node.get("files")
    if not isinstance(files, dict):
        return hits
    for name, info in files.items():
        if not isinstance(info, dict):
            continue
        rel = f"{prefix}/{name}" if prefix else name
        if "files" in info:
            hits.extend(_walk_asar_pngs(info, rel))
        elif name.lower().endswith(".png") and "offset" in info and "size" in info:
            try:
                hits.append((rel, int(info["offset"]), int(info["size"])))
            except Exception:
                pass
    return hits


def _extract_asar_icon(asar_path: str, sz: int):
    with open(asar_path, "rb") as f:
        hdr = f.read(16)
        if len(hdr) < 16:
            return None
        _, header_size, _, str_len = struct.unpack("<IIII", hdr)
        raw_json = f.read(str_len)
        meta = json.loads(raw_json.decode("utf-8"))
        pngs = _walk_asar_pngs(meta)
        if not pngs:
            return None

        priority_names = (
            "icon.png",
            "resources/icon.png",
            "assets/icon.png",
            "resources/linux/icon.png",
        )
        by_low = {p.lower(): (p, off, size) for p, off, size in pngs}
        chosen = None
        for cand in priority_names:
            if cand in by_low:
                chosen = by_low[cand]
                break
        if chosen is None:
            icon_like = [
                (p, off, size)
                for p, off, size in pngs
                if ("icon" in p.lower() or "logo" in p.lower()) and 0 < size <= 2 * 1024 * 1024
            ]
            if icon_like:
                chosen = max(icon_like, key=lambda x: x[2])
        if chosen is None:
            return None

        _, offset, size = chosen
        if size <= 0 or size > 4 * 1024 * 1024:
            return None
        f.seek(8 + header_size + offset)
        data = f.read(size)

    loader = GdkPixbuf.PixbufLoader()
    loader.set_size(sz, sz)
    loader.write(data)
    loader.close()
    return loader.get_pixbuf()


def _save_atomic(pb: GdkPixbuf.Pixbuf, dst: str) -> None:
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = f"{dst}.tmp.{os.getpid()}"
    pb.savev(tmp, "png", [], [])
    os.replace(tmp, dst)


def main() -> int:
    for raw in sys.stdin:
        line = raw.rstrip("\r\n")
        if not line:
            continue
        parts = line.split("\t")
        if len(parts) != 3:
            continue
        src, dst, sz_str = parts
        try:
            sz = max(16, min(256, int(sz_str)))
            if os.path.exists(dst):
                continue
            if src.startswith("asar://"):
                pb = _extract_asar_icon(src[len("asar://"):], sz)
            else:
                pb = GdkPixbuf.Pixbuf.new_from_file_at_size(src, sz, sz)
            if pb is not None:
                _save_atomic(pb, dst)
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
