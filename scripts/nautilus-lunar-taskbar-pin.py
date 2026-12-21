# SPDX-License-Identifier: MIT
"""Nautilus / Nemo extension: right-click any executable to pin it directly to the Lunar DE taskbar."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys

import gi

gi.require_version("Gio", "2.0")
gi.require_version("GObject", "2.0")
from gi.repository import Gio, GObject

if "nemo" in sys.argv[0].lower():
    gi.require_version("Nemo", "3.0")
    from gi.repository import Nemo as FileManager
else:
    gi.require_version("Nautilus", "4.0")
    from gi.repository import Nautilus as FileManager


_NON_EXEC_EXTS = {
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".svg", ".ico",
    ".mp4", ".mkv", ".webm", ".avi", ".mov", ".mp3", ".wav", ".flac", ".ogg",
    ".pdf", ".txt", ".md", ".json", ".yaml", ".yml", ".toml", ".ini", ".cfg",
    ".conf", ".xml", ".html", ".htm", ".css", ".csv",
    ".zip", ".tar", ".gz", ".xz", ".zst", ".bz2", ".7z", ".rar",
    ".iso", ".deb", ".rpm", ".apk", ".ttf", ".otf", ".woff", ".woff2",
    ".so", ".a", ".o", ".c", ".cpp", ".h", ".hpp", ".pyc", ".log", ".lock",
}

_FORCE_EXEC_EXTS = {".appimage", ".desktop", ".run", ".bin", ".x86_64", ".x86"}

_EXEC_MIMES = {
    "application/x-executable",
    "application/x-pie-executable",
    "application/vnd.appimage",
    "application/x-iso9660-appimage",
    "application/x-desktop",
    "application/x-shellscript",
    "text/x-shellscript",
}

_STD_APP_DIRS = [
    os.path.expanduser("~/.local/share/applications"),
    "/usr/share/applications",
    os.path.expanduser("~/.local/share/flatpak/exports/share/applications"),
    "/var/lib/flatpak/exports/share/applications",
    "/var/lib/snapd/desktop/applications",
]


def _is_lunar_session() -> bool:
    for var in ("XDG_CURRENT_DESKTOP", "DESKTOP_SESSION", "XDG_SESSION_DESKTOP"):
        if "lunar" in os.environ.get(var, "").lower():
            return True
    try:
        for entry in os.scandir("/proc"):
            if not entry.name.isdigit():
                continue
            try:
                with open(os.path.join(entry.path, "comm"), "r", encoding="utf-8", errors="ignore") as f:
                    if f.read().strip() == "lunar-panel":
                        return True
            except Exception:
                pass
    except Exception:
        pass
    return False


def _taskbar_pins_path() -> str:
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = xdg if xdg else os.path.expanduser("~/.config")
    return os.path.join(base, "lunar-de", "taskbar_pins")


def _load_pinned_set() -> set[str]:
    pins: set[str] = set()
    p = _taskbar_pins_path()
    if not os.path.isfile(p):
        return pins
    try:
        with open(p, "r", encoding="utf-8", errors="ignore") as f:
            for raw in f:
                s = raw.rstrip("\r\n ")
                if not s:
                    continue
                pins.add(os.path.normpath(s) if s.startswith("/") else s)
    except Exception:
        pass
    return pins


def _pin_id_for_path(path: str) -> str:
    norm = os.path.normpath(os.path.abspath(path))
    if norm.lower().endswith(".desktop"):
        try:
            parent_real = os.path.realpath(os.path.dirname(norm))
            for d in _STD_APP_DIRS:
                if os.path.isdir(d) and os.path.realpath(d) == parent_real:
                    return os.path.basename(norm)
        except Exception:
            pass
    return norm


def _is_pin_eligible(path: str, mime: str | None) -> bool:
    if not path or not os.path.isfile(path):
        return False
    base = os.path.basename(path).lower()
    if ".so." in base:
        return False
    _, ext = os.path.splitext(base)
    if ext in _NON_EXEC_EXTS:
        return False
    if ext in _FORCE_EXEC_EXTS:
        return True
    if mime and mime.lower() in _EXEC_MIMES:
        return True
    return os.access(path, os.X_OK)


class LunarTaskbarPinExtension(GObject.Object, FileManager.MenuProvider):
    """Context menu action to pin/unpin an executable directly on the Lunar DE taskbar."""

    def __init__(self) -> None:
        GObject.Object.__init__(self)

    def _on_activate(self, _menu_item: FileManager.MenuItem, paths: list[str], subcmd: str) -> None:
        helper = "/usr/bin/lunar-desktop-action"
        if not os.access(helper, os.X_OK):
            helper = shutil.which("lunar-desktop-action") or helper
        cmd = [helper, subcmd]
        for p in paths:
            cmd.extend(["--path", p])
        try:
            subprocess.Popen(
                cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
        except Exception:
            pass

    def get_file_items(self, *args):
        files = args[-1]
        if not files or not _is_lunar_session():
            return ()

        paths: list[str] = []
        for f in files:
            try:
                if f.get_uri_scheme() != "file" or f.is_directory():
                    return ()
                gfile = Gio.File.new_for_uri(f.get_uri())
                path = gfile.get_path()
                if not path or not _is_pin_eligible(path, f.get_mime_type()):
                    return ()
                paths.append(os.path.normpath(os.path.abspath(path)))
            except Exception:
                return ()

        if not paths:
            return ()

        pinned = _load_pinned_set()
        all_pinned = all(_pin_id_for_path(p) in pinned for p in paths)
        subcmd = "unpin-taskbar" if all_pinned else "pin-taskbar"
        label = "Unpin from taskbar" if all_pinned else "Pin to taskbar"
        tip = (
            "Remove this executable from the Lunar DE taskbar"
            if all_pinned
            else "Pin this exact executable in-place to the Lunar DE taskbar"
        )

        item = FileManager.MenuItem(
            name=f"LunarTaskbarPin::{subcmd}",
            label=label,
            tip=tip,
        )
        item.connect("activate", self._on_activate, paths, subcmd)
        return (item,)
