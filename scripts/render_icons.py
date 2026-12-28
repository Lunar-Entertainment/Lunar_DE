#!/usr/bin/env python3
"""Batch-rasterize SVG/XPM/ICO/ASAR/AppImage desktop icons to cached PNGs using GdkPixbuf."""

import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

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


def _find_appimage_squashfs_offset(path: str) -> int | None:
    try:
        with open(path, "rb") as f:
            head = f.read(64)
            if len(head) < 16 or head[:4] != b"\x7fELF":
                return None
            # Scan first 2 MB for SquashFS little-endian magic 'hsqs'
            f.seek(0)
            chunk = f.read(2 * 1024 * 1024)
            pos = 0
            while True:
                idx = chunk.find(b"hsqs", pos)
                if idx < 0:
                    return None
                if idx + 32 <= len(chunk):
                    ver_maj, ver_min = struct.unpack_from("<HH", chunk, idx + 28)
                    if ver_maj == 4 and ver_min == 0:
                        return idx
                pos = idx + 4
    except OSError:
        return None


def _extract_appimage_icon(appimage_path: str, sz: int):
    if not shutil.which("unsquashfs"):
        return None
    sq_offset = _find_appimage_squashfs_offset(appimage_path)
    if sq_offset is None:
        return None
    try:
        with tempfile.TemporaryDirectory(prefix="lunar-ai-icon-") as tmpdir:
            tmp_root = Path(tmpdir) / "sq"
            lp = subprocess.run(
                ["unsquashfs", "-o", str(sq_offset), "-l", appimage_path],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=3.5,
                check=False,
            )
            rels: list[str] = []
            for raw in (lp.stdout or "").splitlines():
                s = raw.strip()
                if s.startswith("squashfs-root/"):
                    rel = s[len("squashfs-root/"):]
                    if rel:
                        rels.append(rel)
            top_desktops = [r for r in rels if "/" not in r and r.lower().endswith(".desktop")]
            top_icons = [
                r for r in rels
                if r == ".DirIcon" or ("/" not in r and r.lower().endswith((".png", ".svg", ".ico", ".xpm")))
            ]
            targets = top_desktops[:1] + top_icons[:12]
            if targets:
                subprocess.run(
                    ["unsquashfs", "-o", str(sq_offset), "-L", "-no-exit-code", "-d", str(tmp_root), appimage_path, *targets],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=4.0,
                    check=False,
                )
            icon_hint = ""
            for df in sorted(tmp_root.glob("*.desktop")):
                try:
                    for ln in df.read_text(encoding="utf-8", errors="ignore").splitlines():
                        if ln.startswith("Icon="):
                            icon_hint = ln.split("=", 1)[1].strip()
                            break
                except OSError:
                    pass
                if icon_hint:
                    break
            if icon_hint:
                hint_stem = os.path.splitext(os.path.basename(icon_hint).lower())[0]
                extra = [
                    r for r in rels
                    if r not in targets
                    and r.lower().endswith((".png", ".svg", ".ico", ".xpm"))
                    and os.path.splitext(os.path.basename(r).lower())[0] == hint_stem
                ]
                if extra:
                    subprocess.run(
                        ["unsquashfs", "-o", str(sq_offset), "-L", "-no-exit-code", "-d", str(tmp_root), appimage_path, *extra[:8]],
                        stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL,
                        timeout=4.0,
                        check=False,
                    )
            cands: list[Path] = []
            if icon_hint:
                hint_stem = os.path.splitext(os.path.basename(icon_hint).lower())[0]
                for p in tmp_root.rglob("*"):
                    if p.is_file() and p.suffix.lower() in {".png", ".svg", ".ico", ".xpm"} and p.stem.lower() == hint_stem:
                        cands.append(p)
            diricon = tmp_root / ".DirIcon"
            if diricon.is_file() or diricon.is_symlink():
                res = diricon.resolve()
                if res.is_file():
                    cands.append(res)
            for p in tmp_root.glob("*"):
                if p.is_file() and p.suffix.lower() in {".png", ".svg", ".ico", ".xpm"}:
                    cands.append(p)
            cands.sort(key=lambda p: (0 if p.suffix.lower() == ".png" else 1, -p.stat().st_size))
            for cand in cands:
                try:
                    pb = GdkPixbuf.Pixbuf.new_from_file_at_size(str(cand), sz, sz)
                    if pb is not None:
                        return pb
                except Exception:
                    continue
    except Exception:
        return None
    return None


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
            elif src.startswith("appimage://"):
                pb = _extract_appimage_icon(src[len("appimage://"):], sz)
            else:
                pb = GdkPixbuf.Pixbuf.new_from_file_at_size(src, sz, sz)
            if pb is not None:
                _save_atomic(pb, dst)
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
