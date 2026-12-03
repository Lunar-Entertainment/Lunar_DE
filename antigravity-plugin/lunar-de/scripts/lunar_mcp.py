#!/usr/bin/env python3
"""Lunar DE MCP Server (JSON-RPC 2.0 over stdio) for Antigravity."""

from __future__ import annotations

import ctypes
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

PROTOCOL_VERSION = "2024-11-05"
SERVER_INFO = {"name": "lunar-de", "version": "1.0.20"}

TOOLS: list[dict[str, Any]] = [
    {
        "name": "get_system_info",
        "description": "Get connected RandR monitors, memory/disk usage, audio volume, and active X11 display.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "display": {"type": "string", "description": "Optional X11 display (e.g. :0 or :2). Defaults to active DISPLAY."}
            },
        },
    },
    {
        "name": "list_windows",
        "description": "List visible X11 windows (window ID and title).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "display": {"type": "string", "description": "Optional X11 display (default :0 or current DISPLAY)."}
            },
        },
    },
    {
        "name": "launch_app",
        "description": "Search installed .desktop applications by name and launch the matching app on X11.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "name": {"type": "string", "description": "App name or keyword (e.g. brave, files, terminal, discord, settings)."},
                "display": {"type": "string", "description": "Optional X11 display (default current DISPLAY or :0)."},
            },
            "required": ["name"],
        },
    },
    {
        "name": "window_action",
        "description": "Focus, close, maximize, or snap (left/right) a window by title substring or X11 window ID.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "string", "description": "Window title substring or numeric X11 window ID."},
                "action": {
                    "type": "string",
                    "enum": ["focus", "close", "maximize", "snap_left", "snap_right"],
                    "description": "Action to perform on the window.",
                },
                "display": {"type": "string", "description": "Optional X11 display."},
            },
            "required": ["target", "action"],
        },
    },
    {
        "name": "take_screenshot",
        "description": "Capture the active X11 screen to a PNG file and return its path.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "display": {"type": "string", "description": "Optional X11 display (default current DISPLAY or :0)."},
                "output_path": {"type": "string", "description": "Optional output PNG path (defaults to /tmp/lunar-mcp-shot-<ts>.png)."},
            },
        },
    },
    {
        "name": "set_volume",
        "description": "Set system audio volume percentage (0-100) or toggle mute via pactl.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "percent": {"type": "integer", "minimum": 0, "maximum": 100, "description": "Volume percentage 0-100."},
                "mute": {"type": "boolean", "description": "Optional: true to mute, false to unmute."},
            },
        },
    },
    {
        "name": "set_wallpaper",
        "description": "List or switch static wallpapers ('list', keyword, path, or 'CYCLE_ALL'), or control live wallpapers ('live:list', 'live:<id|keyword|path|url>', 'live:off'/'live:stop').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {"type": "string", "description": "Wallpaper keyword, full path, 'CYCLE_ALL', 'list', or live wallpaper command ('live:list', 'live:<id|keyword|path|url>', 'live:off', 'live:stop')."}
            },
            "required": ["query"],
        },
    },
    {
        "name": "set_bar_layout",
        "description": "Switch Lunar DE bar layout between 'top' (compact Top Bar), 'taskbar' (centered bottom taskbar), 'taskbar-top' (centered top taskbar), 'floating-dock' (rounded bottom dock), 'classic-bottom' (left Apps + wide tasks), and 'compact-bottom' (minimal bottom bar).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "layout": {
                    "type": "string",
                    "enum": ["top", "taskbar", "taskbar-top", "floating-dock", "classic-bottom", "compact-bottom"],
                }
            },
            "required": ["layout"],
        },
    },
    {
        "name": "send_input",
        "description": "Send keystrokes, held keys, text, or a mouse click globally via xdotool, or directly to a specific background window via lunar-win without stealing focus.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "string", "description": "Optional target window title, WM_CLASS (e.g. 'sober', 'discord', 'brave'), or XID to message in the background without stealing focus."},
                "key": {"type": "string", "description": "Optional key chord (e.g. 'Super_L+g', 'w', 'space', 'Ctrl+a')."},
                "hold_seconds": {"type": "number", "description": "Optional seconds to hold 'key' down when 'target' is specified."},
                "text": {"type": "string", "description": "Optional text to type."},
                "enter": {"type": "boolean", "description": "Optional: press Return after typing 'text' (when 'target' is set)."},
                "click_x": {"type": "integer", "description": "Optional X coordinate to click (window-relative when 'target' is set, root-relative otherwise)."},
                "click_y": {"type": "integer", "description": "Optional Y coordinate to click (window-relative when 'target' is set, root-relative otherwise)."},
                "mode": {"type": "string", "enum": ["auto", "mpx", "sendevent", "focus"], "description": "Optional lunar-win backend when 'target' is set (default: auto)."},
                "display": {"type": "string", "description": "Optional X11 display."},
            },
        },
    },
    {
        "name": "gemini_live",
        "description": "Inspect or control the Lunar DE Gemini Live voice assistant (status, start, stop, toggle, toggle_vision, or send_prompt).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["status", "start", "stop", "toggle", "toggle_vision", "send_prompt"],
                    "description": "Action to perform on Gemini Live.",
                },
                "prompt": {
                    "type": "string",
                    "description": "Text prompt to send when action='send_prompt'.",
                },
            },
            "required": ["action"],
        },
    },
    {
        "name": "lunar_settings",
        "description": "Get or set Lunar DE settings in ~/.config/lunar-de/settings.ini and reload panel/WM live.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["get", "set"]},
                "key": {"type": "string"},
                "value": {"type": "string"},
                "display": {"type": "string"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "manage_background_apps",
        "description": "List running user background applications/processes or terminate one cleanly.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["list", "close"]},
                "pid": {"type": "integer"},
                "name": {"type": "string"},
                "force": {"type": "boolean"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "capture_screen",
        "description": "Take a screenshot or start/stop video screen recording using lunar-capture.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "mode": {"type": "string", "enum": ["screen", "area", "record", "record-area", "stop"]},
                "display": {"type": "string"},
            },
            "required": ["mode"],
        },
    },
    {
        "name": "lunar_connect",
        "description": "Inspect, pair-info, start, or stop the Lunar DE Connect Android companion service.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["status", "pair-info", "start", "stop", "rotate-pin"]},
            },
            "required": ["action"],
        },
    },
    {
        "name": "open_sandbox",
        "description": "Control the isolated Lunar DE Xephyr Testing Sandbox VM or list showcase scenarios.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["scenarios", "start", "run", "status", "reset", "stop"]},
                "scenario": {"type": "string"},
                "monitors": {"type": "integer"},
                "latest_only": {"type": "boolean"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "switch_workspace",
        "description": "Switch the active Lunar DE virtual workspace (1-based number 1..4, or 'next'/'prev').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "workspace": {
                    "description": "Target 1-based workspace number (1..4), or 'next' / 'prev'.",
                },
                "display": {"type": "string"},
            },
            "required": ["workspace"],
        },
    },
    {
        "name": "move_window_to_workspace",
        "description": "Move a window (by window_id, title/class target, or active window) to a virtual workspace (1..4) or 'sticky' across all workspaces.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "workspace": {
                    "description": "Target 1-based workspace number (1..4) or 'sticky' (0xFFFFFFFF).",
                },
                "window_id": {"type": "string", "description": "Optional hex/int X11 window ID."},
                "target": {"type": "string", "description": "Optional case-insensitive substring matching window title or WM_CLASS."},
                "follow": {"type": "boolean", "description": "If true, also switch to the target workspace after moving."},
                "display": {"type": "string"},
            },
            "required": ["workspace"],
        },
    },
]


_DISPLAY_RE = re.compile(r":[0-9]+(\.[0-9]+)?")


def resolve_display(arg: str | None) -> str:
    if arg and arg.strip():
        cand = arg.strip()
        if _DISPLAY_RE.fullmatch(cand):
            return cand
    env_disp = (os.environ.get("DISPLAY") or "").strip()
    if env_disp and _DISPLAY_RE.fullmatch(env_disp):
        return env_disp
    return ":0"


def run_cmd(cmd: list[str], display: str | None = None, timeout: int = 8) -> tuple[int, str, str]:
    env = os.environ.copy()
    if display:
        env["DISPLAY"] = display
    try:
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)
        return proc.returncode, proc.stdout.strip(), proc.stderr.strip()
    except Exception as exc:
        return 1, "", str(exc)


def cfg_dir() -> Path:
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = Path(xdg) if xdg else Path.home() / ".config"
    d = base / "lunar-de"
    d.mkdir(parents=True, exist_ok=True)
    return d


class _XClientMessageData(ctypes.Union):
    _fields_ = [("b", ctypes.c_char * 20), ("s", ctypes.c_short * 10), ("l", ctypes.c_long * 5)]


class _XClientMessageEvent(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int),
        ("serial", ctypes.c_ulong),
        ("send_event", ctypes.c_int),
        ("display", ctypes.c_void_p),
        ("window", ctypes.c_ulong),
        ("message_type", ctypes.c_ulong),
        ("format", ctypes.c_int),
        ("data", _XClientMessageData),
    ]


class _XEvent(ctypes.Union):
    _fields_ = [("xclient", _XClientMessageEvent), ("pad", ctypes.c_long * 24)]


_X11_ERR_CB: Any = None


def _send_x11_client_message(
    display: str,
    target_win: int,
    atom_name: str,
    d0: int = 0,
    d1: int = 0,
    d2: int = 0,
    propagate_to_root: bool = False,
) -> bool:
    global _X11_ERR_CB
    try:
        x11 = ctypes.cdll.LoadLibrary("libX11.so.6")
        if _X11_ERR_CB is None:
            err_cb_type = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
            _X11_ERR_CB = err_cb_type(lambda _d, _e: 0)
            x11.XSetErrorHandler.argtypes = [err_cb_type]
            x11.XSetErrorHandler.restype = ctypes.c_void_p
            x11.XSetErrorHandler(_X11_ERR_CB)
        x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        x11.XDefaultRootWindow.restype = ctypes.c_ulong
        x11.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        x11.XInternAtom.restype = ctypes.c_ulong
        x11.XSendEvent.argtypes = [
            ctypes.c_void_p,
            ctypes.c_ulong,
            ctypes.c_int,
            ctypes.c_long,
            ctypes.c_void_p,
        ]
        x11.XSendEvent.restype = ctypes.c_int
        x11.XFlush.argtypes = [ctypes.c_void_p]
        x11.XFlush.restype = ctypes.c_int
        x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        x11.XCloseDisplay.restype = ctypes.c_int
        dpy = x11.XOpenDisplay(display.encode("utf-8"))
        if not dpy:
            return False
        try:
            root = x11.XDefaultRootWindow(dpy)
            win = root if target_win == 0 else target_win
            atom = x11.XInternAtom(dpy, atom_name.encode("utf-8"), 0)
            xev = _XEvent()
            xev.xclient.type = 33
            xev.xclient.display = dpy
            xev.xclient.window = win
            xev.xclient.message_type = atom
            xev.xclient.format = 32
            xev.xclient.data.l[0] = d0
            xev.xclient.data.l[1] = d1
            xev.xclient.data.l[2] = d2
            mask = ((1 << 20) | (1 << 19)) if propagate_to_root else 0
            dest = root if propagate_to_root else win
            x11.XSendEvent(dpy, dest, 0, mask, ctypes.byref(xev))
            x11.XFlush(dpy)
            return True
        finally:
            x11.XCloseDisplay(dpy)
    except Exception:
        return False


def _get_panel_window(display: str) -> int:
    rc, out, _ = run_cmd(["xprop", "-display", display, "-root", "_LUNAR_PANEL_WINDOW"], display=display)
    if rc != 0 or "#" not in out:
        return 0
    m = re.search(r"0x[0-9a-fA-F]+", out.split("#", 1)[1])
    return int(m.group(0), 16) if m else 0


def handle_tool(name: str, args: dict[str, Any]) -> dict[str, Any]:
    disp = resolve_display(args.get("display"))

    if name == "get_system_info":
        _, mons, _ = run_cmd(["xrandr", "--listmonitors"], display=disp)
        _, mem, _ = run_cmd(["free", "-h"])
        _, vol, _ = run_cmd(["pactl", "get-sink-volume", "@DEFAULT_SINK@"])
        _, mute, _ = run_cmd(["pactl", "get-sink-mute", "@DEFAULT_SINK@"])
        disk = shutil.disk_usage("/")
        lw_tool = next(
            (
                p for p in (
                    "/home/lunar/Lunar_DE/scripts/lunar-live-wallpaper",
                    "/usr/bin/lunar-live-wallpaper",
                    shutil.which("lunar-live-wallpaper") or "",
                )
                if p and Path(p).exists()
            ),
            "",
        )
        lw_status: Any = None
        if lw_tool:
            rc_lw, out_lw, _ = run_cmd([lw_tool, "status", "--json"], display=disp)
            if rc_lw == 0 and out_lw:
                try:
                    lw_status = json.loads(out_lw)
                except Exception:
                    lw_status = out_lw
        return {
            "display": disp,
            "monitors": mons,
            "memory": mem,
            "disk_free_gb": round(disk.free / (1024**3), 1),
            "disk_total_gb": round(disk.total / (1024**3), 1),
            "audio_volume": vol,
            "audio_mute": mute,
            "live_wallpaper": lw_status,
        }

    if name == "list_windows":
        rc, out, err = run_cmd(["xdotool", "search", "--onlyvisible", "--name", "."], display=disp)
        if rc != 0 and not out:
            return {"display": disp, "windows": [], "note": err or "No visible windows found"}
        wins = []
        for wid in out.splitlines():
            wid = wid.strip()
            if not wid:
                continue
            _, title, _ = run_cmd(["xdotool", "getwindowname", wid], display=disp)
            if title and title not in ("lunar-panel", "lunar-popup", "lunar-wm"):
                wins.append({"id": wid, "title": title})
        return {"display": disp, "windows": wins}

    if name == "launch_app":
        query = str(args.get("name", "")).strip().lower()
        if not query:
            return {"ok": False, "error": "Empty app name"}
        app_dirs = [
            Path.home() / ".local/share/applications",
            Path("/usr/share/applications"),
            Path.home() / ".local/share/flatpak/exports/share/applications",
            Path("/var/lib/flatpak/exports/share/applications"),
            Path("/var/lib/snapd/desktop/applications"),
        ]
        for d in app_dirs:
            if not d.exists():
                continue
            for p in sorted(d.glob("*.desktop")):
                try:
                    txt = p.read_text(encoding="utf-8", errors="ignore")
                except OSError:
                    continue
                app_name = ""
                exec_cmd = ""
                no_display = False
                hidden = False
                in_main = False
                for raw in txt.splitlines():
                    line = raw.strip()
                    if line.startswith("[") and line.endswith("]"):
                        if line == "[Desktop Entry]":
                            in_main = True
                        elif in_main:
                            break
                        continue
                    if not in_main or "=" not in line:
                        continue
                    k, v = line.split("=", 1)
                    k, v = k.strip(), v.strip()
                    if k == "Name" and not app_name:
                        app_name = v
                    elif k == "Exec" and not exec_cmd:
                        exec_cmd = v
                    elif k == "NoDisplay":
                        no_display = v.lower() == "true"
                    elif k == "Hidden":
                        hidden = v.lower() == "true"
                if no_display or hidden or not app_name or not exec_cmd:
                    continue
                if query in app_name.lower() or query in p.stem.lower():
                    for tok in ("--file-forwarding", "@@u", "@@"):
                        exec_cmd = exec_cmd.replace(tok, "")
                    exec_cmd = re.sub(r"(?<!%)%[fFuUdDnNickvm]", "", exec_cmd).strip()
                    if not _DISPLAY_RE.fullmatch(disp):
                        return {"ok": False, "error": f"Invalid display: {disp}"}
                    if "flatpak run" in exec_cmd:
                        extra = (
                            f" --env=DISPLAY={shlex.quote(disp)}"
                            " --env=GDK_BACKEND=x11 --env=QT_QPA_PLATFORM=xcb"
                            " --env=ELECTRON_OZONE_PLATFORM_HINT=x11"
                            " --env=NO_AT_BRIDGE=1 --env=GTK_A11Y=none"
                            " --env=XDG_CURRENT_DESKTOP=Lunar"
                            " --unset-env=WAYLAND_DISPLAY --unset-env=GTK_MODULES"
                            " --unset-env=GTK3_MODULES --unset-env=QT_ACCESSIBILITY"
                            " --unset-env=GIO_USE_VFS"
                        )
                        exec_cmd = exec_cmd.replace("flatpak run", f"flatpak run{extra}", 1)
                    env = os.environ.copy()
                    env["DISPLAY"] = disp
                    for var in (
                        "WAYLAND_DISPLAY",
                        "GTK_MODULES",
                        "GTK3_MODULES",
                        "QT_ACCESSIBILITY",
                        "GIO_USE_VFS",
                    ):
                        env.pop(var, None)
                    env["GDK_BACKEND"] = "x11"
                    env["QT_QPA_PLATFORM"] = "xcb"
                    env["ELECTRON_OZONE_PLATFORM_HINT"] = "x11"
                    env["GTK_USE_PORTAL"] = "0"
                    env["NO_AT_BRIDGE"] = "1"
                    env["GTK_A11Y"] = "none"
                    env["XDG_CURRENT_DESKTOP"] = "Lunar"
                    subprocess.Popen(
                        ["/bin/sh", "-c", exec_cmd],
                        env=env,
                        cwd=str(Path.home()),
                        stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL,
                        start_new_session=True,
                    )
                    return {"ok": True, "launched": app_name, "display": disp}
        return {"ok": False, "error": f"No application matching '{query}' found."}

    if name == "window_action":
        target = str(args.get("target", "")).strip()
        action = str(args.get("action", "")).strip()
        if target.isdigit():
            wid = target
        elif re.fullmatch(r"0[xX][0-9a-fA-F]+", target):
            wid = str(int(target, 16))
        else:
            wid = ""
        if not wid:
            _, out, _ = run_cmd(["xdotool", "search", "--onlyvisible", "--name", "--", target], display=disp)
            lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
            if not lines:
                return {"ok": False, "error": f"No window matching '{target}'"}
            wid = lines[0]
        if action == "focus":
            rc, _, err = run_cmd(["xdotool", "windowactivate", wid], display=disp)
        elif action == "close":
            rc, _, err = run_cmd(["xdotool", "windowclose", wid], display=disp)
        elif action == "maximize":
            rc, _, err = run_cmd(["xdotool", "windowactivate", "--sync", wid, "key", "Super_L+Up"], display=disp)
        elif action == "snap_left":
            rc, _, err = run_cmd(["xdotool", "windowactivate", "--sync", wid, "key", "Super_L+Left"], display=disp)
        elif action == "snap_right":
            rc, _, err = run_cmd(["xdotool", "windowactivate", "--sync", wid, "key", "Super_L+Right"], display=disp)
        else:
            return {"ok": False, "error": f"Unknown window_action: {action}"}
        res: dict[str, Any] = {"ok": rc == 0, "window_id": wid, "action": action, "display": disp}
        if rc != 0 and err:
            res["error"] = err
        return res

    if name == "take_screenshot":
        out_path = str(args.get("output_path") or f"/tmp/lunar-mcp-shot-{int(time.time())}.png")
        _, dim_out, _ = run_cmd(["xdpyinfo", "-display", disp])
        m = re.search(r"dimensions:\s+(\d+x\d+)", dim_out)
        dim = m.group(1) if m else "1920x1080"
        grab_input = disp if "." in disp.split(":")[-1] else f"{disp}.0"
        rc, _, err = run_cmd(
            ["ffmpeg", "-y", "-video_size", dim, "-f", "x11grab", "-i", grab_input, "-vframes", "1", out_path],
            display=disp,
            timeout=10,
        )
        if rc == 0 and Path(out_path).exists():
            return {"ok": True, "path": out_path, "dimensions": dim, "display": disp}
        return {"ok": False, "error": err or "ffmpeg screenshot failed"}

    if name == "set_volume":
        ok = True
        errors: list[str] = []
        if "percent" in args and args["percent"] is not None:
            pct = max(0, min(100, int(args["percent"])))
            rc, _, err = run_cmd(["pactl", "set-sink-volume", "@DEFAULT_SINK@", f"{pct}%"])
            if rc != 0:
                ok = False
                errors.append(err or "pactl set-sink-volume failed")
        if "mute" in args and args["mute"] is not None:
            rc, _, err = run_cmd(["pactl", "set-sink-mute", "@DEFAULT_SINK@", "1" if args["mute"] else "0"])
            if rc != 0:
                ok = False
                errors.append(err or "pactl set-sink-mute failed")
        rc_v, vol, err_v = run_cmd(["pactl", "get-sink-volume", "@DEFAULT_SINK@"])
        if rc_v != 0:
            ok = False
            errors.append(err_v or "pactl get-sink-volume failed")
        res = {"ok": ok, "volume": vol}
        if errors:
            res["error"] = "; ".join(errors)
        return res

    if name == "set_wallpaper":
        query = str(args.get("query", "")).strip()
        lw_bin = next(
            (
                p
                for p in (
                    "/home/lunar/Lunar_DE/scripts/lunar-live-wallpaper",
                    "/usr/bin/lunar-live-wallpaper",
                    shutil.which("lunar-live-wallpaper") or "",
                )
                if p and Path(p).exists()
            ),
            "lunar-live-wallpaper",
        )
        q_lower = query.lower()
        if q_lower in ("live:off", "live:stop"):
            rc, out, err = run_cmd([lw_bin, "stop"], display=disp, timeout=8)
            return {"ok": rc == 0, "live_wallpaper": False, "message": out or err or "Stopped"}
        if q_lower == "live:list":
            rc, out, err = run_cmd([lw_bin, "list", "--json"], display=disp, timeout=8)
            if rc == 0 and out:
                try:
                    items = json.loads(out)
                    return {"ok": True, "count": len(items), "live_wallpapers": items}
                except Exception:
                    pass
            return {"ok": rc == 0, "raw": out, "error": err}
        if q_lower.startswith("live:"):
            target = query[5:].strip()
            if not target:
                return {"ok": False, "error": "Missing live wallpaper target after 'live:'"}
            rc, out, err = run_cmd([lw_bin, "set", target], display=disp, timeout=15)
            return {"ok": rc == 0, "live_wallpaper": target, "message": out or err}
        wp_dirs = [
            Path("/usr/share/lunar-de/assets/wallpapers"),
            Path("/usr/local/share/lunar-de/assets/wallpapers"),
            Path("/home/lunar/Lunar_DE/assets/wallpapers"),
            Path("/usr/share/backgrounds"),
            Path.home() / "Pictures",
        ]
        all_wps: list[Path] = []
        seen: set[str] = set()
        for d in wp_dirs:
            if not d.exists():
                continue
            for p in sorted(d.iterdir()):
                if p.is_file() and p.suffix.lower() in (".jpg", ".jpeg", ".png") and p.name not in seen:
                    seen.add(p.name)
                    all_wps.append(p.resolve())
        if q_lower == "list":
            return {"ok": True, "count": len(all_wps), "wallpapers": [p.name for p in all_wps[:50]]}
        if query.upper() == "CYCLE_ALL":
            run_cmd([lw_bin, "stop"], display=disp, timeout=6)
            (cfg_dir() / "wallpaper").write_text("CYCLE_ALL\n", encoding="utf-8")
            _send_x11_client_message(disp, 0, "_LUNAR_WM_ACTION", 2, propagate_to_root=True)
            panel_win = _get_panel_window(disp)
            if panel_win:
                _send_x11_client_message(disp, panel_win, "_LUNAR_PANEL_ACTION", 6)
            return {"ok": True, "wallpaper": "CYCLE_ALL"}
        matched = Path(query).resolve() if Path(query).is_file() else None
        if not matched:
            q_low = q_lower.replace("_", " ")
            for p in all_wps:
                if q_low in p.stem.lower().replace("_", " "):
                    matched = p
                    break
        if matched:
            run_cmd([lw_bin, "stop"], display=disp, timeout=6)
            (cfg_dir() / "wallpaper").write_text(str(matched) + "\n", encoding="utf-8")
            _send_x11_client_message(disp, 0, "_LUNAR_WM_ACTION", 2, propagate_to_root=True)
            panel_win = _get_panel_window(disp)
            if panel_win:
                _send_x11_client_message(disp, panel_win, "_LUNAR_PANEL_ACTION", 6)
            return {"ok": True, "wallpaper": str(matched)}
        return {"ok": False, "error": f"No wallpaper matching '{query}'"}

    if name == "set_bar_layout":
        layout = str(args.get("layout", "top")).strip().lower()
        valid_layouts = ("top", "taskbar", "taskbar-top", "floating-dock", "classic-bottom", "compact-bottom")
        if layout not in valid_layouts:
            return {"ok": False, "error": f"layout must be one of: {', '.join(valid_layouts)}"}
        cdir = cfg_dir()
        cdir.mkdir(parents=True, exist_ok=True)
        ini_path = cdir / "settings.ini"
        ini_lines: list[str] = []
        replaced = False
        if ini_path.exists():
            for line in ini_path.read_text(encoding="utf-8", errors="ignore").splitlines():
                if re.match(r"^\s*panel_layout\s*=", line, re.IGNORECASE):
                    ini_lines.append(f"panel_layout={layout}")
                    replaced = True
                else:
                    ini_lines.append(line)
        if not replaced:
            ini_lines.append(f"panel_layout={layout}")
        tmp = ini_path.with_name(f"{ini_path.name}.tmp.{os.getpid()}")
        tmp.write_text("\n".join(ini_lines) + "\n", encoding="utf-8")
        os.replace(tmp, ini_path)
        (cdir / "panel_layout").write_text(layout + "\n", encoding="utf-8")
        _send_x11_client_message(disp, 0, "_LUNAR_WM_ACTION", 6, 0, 0, propagate_to_root=True)
        panel_win = _get_panel_window(disp)
        if panel_win:
            _send_x11_client_message(disp, panel_win, "_LUNAR_PANEL_ACTION", 12)
        return {"ok": True, "layout": layout, "note": "Applied panel layout live."}

    if name == "send_input":
        target = str(args.get("target") or "").strip()
        if target:
            tool = next(
                (
                    p for p in (
                        "/home/lunar/Lunar_DE/scripts/lunar-win",
                        "/usr/bin/lunar-win",
                        shutil.which("lunar-win") or "",
                    )
                    if p and Path(p).exists()
                ),
                "lunar-win",
            )
            base = [tool, "--display", disp]
            mode = str(args.get("mode") or "").strip()
            if mode:
                base += ["--mode", mode]
            if args.get("click_x") is not None and args.get("click_y") is not None:
                rc, _, err = run_cmd(
                    base + ["click", target, str(int(args["click_x"])), str(int(args["click_y"]))],
                    display=disp,
                )
                if rc != 0:
                    return {"ok": False, "error": err or "lunar-win click failed"}
            if args.get("key"):
                key_spec = str(args["key"])
                hold_s = args.get("hold_seconds")
                if hold_s is not None and float(hold_s) > 0:
                    rc, _, err = run_cmd(
                        base + ["hold", target, key_spec, str(float(hold_s))],
                        display=disp,
                        timeout=max(8, int(float(hold_s)) + 5),
                    )
                else:
                    rc, _, err = run_cmd(base + ["key", target, key_spec], display=disp)
                if rc != 0:
                    return {"ok": False, "error": err or "lunar-win key failed"}
            if args.get("text"):
                txt = str(args["text"])
                tcmd = base + ["type", target, txt]
                if args.get("enter"):
                    tcmd.append("--enter")
                rc, _, err = run_cmd(tcmd, display=disp, timeout=max(10, int(len(txt) * 0.05) + 8))
                if rc != 0:
                    return {"ok": False, "error": err or "lunar-win type failed"}
            return {"ok": True, "display": disp, "target": target}

        ok = True
        errors: list[str] = []
        if args.get("click_x") is not None and args.get("click_y") is not None:
            rc, _, err = run_cmd(
                ["xdotool", "mousemove", str(int(args["click_x"])), str(int(args["click_y"])), "click", "1"],
                display=disp,
            )
            if rc != 0:
                ok = False
                errors.append(err or "xdotool click failed")
        if args.get("key"):
            rc, _, err = run_cmd(["xdotool", "key", "--", str(args["key"])], display=disp)
            if rc != 0:
                ok = False
                errors.append(err or "xdotool key failed")
        if args.get("text"):
            rc, _, err = run_cmd(["xdotool", "type", "--delay", "20", "--", str(args["text"])], display=disp)
            if rc != 0:
                ok = False
                errors.append(err or "xdotool type failed")
        res = {"ok": ok, "display": disp}
        if errors:
            res["error"] = "; ".join(errors)
        return res

    if name == "gemini_live":
        action = str(args.get("action", "status")).strip()
        env_rt = os.environ.get("LUNAR_LIVE_TMP_DIR", "").strip()
        xdg_rt = os.environ.get("XDG_RUNTIME_DIR", "").strip()
        if env_rt:
            live_dir = Path(env_rt)
        elif xdg_rt and Path(xdg_rt).is_dir() and (
            (Path(xdg_rt) / "lunar-live-state.json").exists() or not Path("/tmp/lunar-live-state.json").exists()
        ):
            live_dir = Path(xdg_rt)
        else:
            live_dir = Path("/tmp")
        state_path = live_dir / "lunar-live-state.json"
        cmd_path = live_dir / "lunar-live-cmd"

        def _read_state() -> dict[str, Any]:
            if state_path.exists():
                try:
                    return json.loads(state_path.read_text(encoding="utf-8"))
                except Exception:
                    pass
            return {"status": "not_running"}

        if action == "status":
            return {"ok": True, "state": _read_state()}

        cmd_map = {
            "start": "start_live",
            "stop": "stop_live",
            "toggle": "toggle_live",
            "toggle_vision": "toggle_vision",
        }
        if action in cmd_map:
            with cmd_path.open("a", encoding="utf-8") as fh:
                fh.write(cmd_map[action] + "\n")
            return {"ok": True, "sent": cmd_map[action], "state": _read_state()}

        if action == "send_prompt":
            prompt_text = str(args.get("prompt", "")).strip()
            if not prompt_text:
                return {"ok": False, "error": "Missing 'prompt' for action='send_prompt'"}
            single_line = " ".join(prompt_text.splitlines()).strip()
            with cmd_path.open("a", encoding="utf-8") as fh:
                fh.write(f"prompt:{single_line}\n")
            return {"ok": True, "sent": "prompt", "prompt": single_line, "state": _read_state()}

        return {"ok": False, "error": f"Unknown gemini_live action: {action}"}

    def _find_lunar_bin(bname: str) -> str:
        for cand in (
            f"/home/lunar/Lunar_DE/scripts/{bname}",
            f"/usr/local/bin/{bname}",
            f"/usr/bin/{bname}",
            shutil.which(bname) or "",
        ):
            if cand and Path(cand).exists():
                return cand
        return bname

    if name == "lunar_settings":
        xdg = os.environ.get("XDG_CONFIG_HOME")
        ini = (Path(xdg) if xdg else Path.home() / ".config") / "lunar-de" / "settings.ini"

        def _read_flat_ini(path: Path) -> tuple[list[str], dict[str, str]]:
            raw_lines: list[str] = []
            vals: dict[str, str] = {}
            if path.is_file():
                raw_lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
                for ln in raw_lines:
                    s = ln.strip()
                    if not s or s.startswith(("#", ";", "[")) or "=" not in s:
                        continue
                    rk, rv = s.split("=", 1)
                    vals[rk.strip().lower()] = rv.strip()
            return raw_lines, vals

        raw_lines, vals = _read_flat_ini(ini)
        act = str(args.get("action", "get")).strip()
        k = str(args.get("key", "")).strip()
        k_low = k.lower()
        if act == "get":
            if k:
                return {"ok": True, "key": k, "value": vals.get(k_low, "")}
            return {"ok": True, "settings": vals}
        if act == "set":
            if not k:
                return {"ok": False, "error": "Missing key"}
            v = str(args.get("value", "")).strip()
            ini.parent.mkdir(parents=True, exist_ok=True)
            out_lines: list[str] = []
            replaced = False
            for ln in raw_lines:
                s = ln.strip()
                if s and not s.startswith(("#", ";", "[")) and "=" in s:
                    if s.split("=", 1)[0].strip().lower() == k_low:
                        out_lines.append(f"{k_low}={v}")
                        replaced = True
                        continue
                out_lines.append(ln)
            if not replaced:
                out_lines.append(f"{k_low}={v}")
            tmp = ini.with_name(f"{ini.name}.tmp.{os.getpid()}")
            tmp.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
            os.replace(tmp, ini)
            if k_low == "panel_layout":
                (ini.parent / "panel_layout").write_text(v + "\n", encoding="utf-8")
            _send_x11_client_message(disp, 0, "_LUNAR_WM_ACTION", 6, 0, 0, propagate_to_root=True)
            pwin = _get_panel_window(disp)
            if pwin:
                _send_x11_client_message(disp, pwin, "_LUNAR_PANEL_ACTION", 12, 0, 0)
            return {"ok": True, "key": k_low, "value": v}
        return {"ok": False, "error": f"Unknown lunar_settings action: {act}"}

    if name == "manage_background_apps":
        import signal
        act = str(args.get("action", "list")).strip()
        if act == "list":
            rc, out, err = run_cmd(["ps", "-u", str(os.getuid()), "-o", "pid=,%mem=,comm="])
            procs = []
            for ln in out.splitlines():
                parts = ln.strip().split(None, 2)
                if len(parts) >= 3:
                    try:
                        pid_val = int(parts[0])
                    except ValueError:
                        continue
                    procs.append({"pid": pid_val, "name": parts[2], "mem": parts[1]})
            return {"ok": rc == 0, "processes": procs[:45], "error": err}
        sig = signal.SIGKILL if args.get("force") else signal.SIGTERM
        protected = {
            "lunar-wm",
            "lunar-panel",
            "lunar-session",
            "xorg",
            "picom",
            "systemd",
            "dbus-daemon",
            "lunar-notify",
        }
        killed = []
        if args.get("pid") is not None:
            try:
                p = int(args["pid"])
            except (ValueError, TypeError):
                return {"ok": False, "error": f"Invalid pid: {args.get('pid')}"}
            if p <= 1:
                return {"ok": False, "error": f"Refusing to terminate invalid/system PID {p}"}
            if p == os.getpid():
                return {"ok": False, "error": "Refusing to terminate MCP server process"}
            try:
                comm = Path(f"/proc/{p}/comm").read_text(encoding="utf-8", errors="ignore").strip().lower()
            except OSError:
                comm = ""
            if comm in protected:
                return {"ok": False, "error": f"Refusing to terminate protected daemon '{comm}' (PID {p})"}
            try:
                os.kill(p, sig)
                killed.append(p)
            except OSError as exc:
                return {"ok": False, "error": str(exc)}
        elif args.get("name"):
            needle = str(args["name"]).strip().lower()
            if not needle:
                return {"ok": False, "error": "Missing process name"}
            rc, out, _ = run_cmd(["ps", "-u", str(os.getuid()), "-o", "pid=,comm="])
            for ln in out.splitlines():
                parts = ln.split(None, 1)
                if len(parts) < 2:
                    continue
                try:
                    p = int(parts[0])
                except ValueError:
                    continue
                comm = parts[1].strip().lower()
                if p <= 1 or p == os.getpid() or comm in protected:
                    continue
                if comm == needle or (len(needle) >= 3 and needle in comm):
                    try:
                        os.kill(p, sig)
                        killed.append(p)
                    except OSError:
                        pass
        return {"ok": True, "killed": killed}

    if name == "capture_screen":
        mode = str(args.get("mode", "screen")).strip()
        tool = _find_lunar_bin("lunar-capture")
        if mode in ("area", "record-area", "record"):
            env = os.environ.copy()
            if disp:
                env["DISPLAY"] = disp
            try:
                proc = subprocess.Popen(
                    [tool, mode],
                    env=env,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    start_new_session=True,
                )
                return {"ok": True, "mode": mode, "pid": proc.pid, "launched": True}
            except Exception as exc:
                return {"ok": False, "mode": mode, "error": str(exc)}
        rc, out, err = run_cmd([tool, mode], display=disp, timeout=10)
        return {"ok": rc == 0, "mode": mode, "stdout": out, "error": err}

    if name == "lunar_connect":
        act = str(args.get("action", "status")).strip()
        tool = _find_lunar_bin("lunar-connect")
        cmd = [tool, act]
        if act in ("status", "pair-info"):
            cmd.append("--json")
        rc, out, err = run_cmd(cmd, timeout=6)
        try:
            return {"ok": rc == 0, **json.loads(out)}
        except Exception:
            return {"ok": rc == 0, "stdout": out, "error": err}

    if name == "open_sandbox":
        act = str(args.get("action", "status")).strip()
        tool = _find_lunar_bin("lunar-sandbox")
        cmd = [tool, act]
        if act == "scenarios":
            cmd.append("--json")
            if args.get("latest_only"):
                cmd.append("--latest-only")
        elif act == "status":
            cmd.append("--json")
        elif act == "start":
            if args.get("monitors"):
                cmd += ["--monitors", str(int(args["monitors"]))]
            if args.get("scenario"):
                cmd += ["--scenario", str(args["scenario"])]
        elif act in ("run", "reset"):
            if args.get("monitors"):
                cmd += ["--monitors", str(int(args["monitors"]))]
            if act == "run" and args.get("scenario"):
                cmd.append(str(args["scenario"]))
        rc, out, err = run_cmd(cmd, timeout=12)
        try:
            return {"ok": rc == 0, **json.loads(out)}
        except Exception:
            return {"ok": rc == 0, "stdout": out, "error": err}

    if name == "switch_workspace":
        def _read_root_cardinal(atom: str, default: int) -> int:
            rc_p, out_p, _ = run_cmd(["xprop", "-display", disp, "-root", atom], display=disp)
            if rc_p == 0 and "=" in out_p:
                m = re.search(r"(\d+)", out_p.split("=", 1)[1])
                if m:
                    return int(m.group(1))
            return default

        num_desks = max(1, min(16, _read_root_cardinal("_NET_NUMBER_OF_DESKTOPS", 4)))
        cur_desk = _read_root_cardinal("_NET_CURRENT_DESKTOP", 0)
        raw_ws = args.get("workspace")
        target_idx: int | None = None
        if isinstance(raw_ws, int):
            target_idx = raw_ws - 1
        elif isinstance(raw_ws, str):
            low = raw_ws.strip().lower()
            if low == "next":
                target_idx = (cur_desk + 1) % num_desks
            elif low == "prev":
                target_idx = (cur_desk + num_desks - 1) % num_desks
            elif low.isdigit():
                target_idx = int(low) - 1
        if target_idx is None or target_idx < 0 or target_idx >= num_desks:
            return {"ok": False, "error": f"Invalid workspace '{raw_ws}' (valid 1..{num_desks}, 'next', 'prev')"}
        ok = _send_x11_client_message(disp, 0, "_NET_CURRENT_DESKTOP", target_idx, 0, 0, propagate_to_root=True)
        return {
            "ok": ok,
            "previous_workspace": cur_desk + 1,
            "workspace": target_idx + 1,
            "num_workspaces": num_desks,
        }

    if name == "move_window_to_workspace":
        def _read_root_cardinal(atom: str, default: int) -> int:
            rc_p, out_p, _ = run_cmd(["xprop", "-display", disp, "-root", atom], display=disp)
            if rc_p == 0 and "=" in out_p:
                m = re.search(r"(\d+)", out_p.split("=", 1)[1])
                if m:
                    return int(m.group(1))
            return default

        num_desks = max(1, min(16, _read_root_cardinal("_NET_NUMBER_OF_DESKTOPS", 4)))
        raw_ws = args.get("workspace")
        sticky = False
        target_desk: int | None = None
        if isinstance(raw_ws, int):
            if raw_ws == 0xFFFFFFFF:
                sticky = True
                target_desk = 0xFFFFFFFF
            elif 1 <= raw_ws <= num_desks:
                target_desk = raw_ws - 1
        elif isinstance(raw_ws, str):
            low = raw_ws.strip().lower()
            if low in ("sticky", "all", "pin", "0xffffffff"):
                sticky = True
                target_desk = 0xFFFFFFFF
            elif low.isdigit() and 1 <= int(low) <= num_desks:
                target_desk = int(low) - 1
        if target_desk is None:
            return {"ok": False, "error": f"Invalid workspace '{raw_ws}' (valid 1..{num_desks} or 'sticky')"}

        wid = 0
        raw_wid = args.get("window_id")
        if raw_wid is not None and str(raw_wid).strip():
            try:
                wid = int(str(raw_wid).strip(), 0)
            except ValueError:
                return {"ok": False, "error": f"Invalid window_id: {raw_wid}"}
        elif args.get("target"):
            needle = str(args["target"]).strip().lower()
            rc_l, out_l, _ = run_cmd(["xprop", "-display", disp, "-root", "_NET_CLIENT_LIST"], display=disp)
            if rc_l == 0 and "#" in out_l:
                for hx in re.findall(r"0x[0-9a-fA-F]+", out_l.split("#", 1)[1]):
                    rc_w, out_w, _ = run_cmd(["xprop", "-display", disp, "-id", hx, "_NET_WM_NAME", "WM_NAME", "WM_CLASS"], display=disp)
                    if rc_w == 0 and needle in out_w.lower():
                        wid = int(hx, 16)
                        break
        else:
            rc_a, out_a, _ = run_cmd(["xprop", "-display", disp, "-root", "_NET_ACTIVE_WINDOW"], display=disp)
            if rc_a == 0 and "#" in out_a:
                m = re.search(r"0x[0-9a-fA-F]+", out_a.split("#", 1)[1])
                if m:
                    wid = int(m.group(0), 16)

        if wid <= 0:
            return {"ok": False, "error": "Could not resolve target window (provide window_id or target, or focus a window)"}

        ok = _send_x11_client_message(disp, wid, "_NET_WM_DESKTOP", target_desk, 2, 0, propagate_to_root=True)
        if ok and bool(args.get("follow", False)) and not sticky:
            _send_x11_client_message(disp, 0, "_NET_CURRENT_DESKTOP", target_desk, 0, 0, propagate_to_root=True)
        return {
            "ok": ok,
            "window_id": hex(wid),
            "workspace": "sticky" if sticky else (target_desk + 1),
            "sticky": sticky,
            "followed": bool(args.get("follow", False)) and not sticky,
        }

    return {"ok": False, "error": f"Unknown tool: {name}"}


def send_response(msg: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()


def main() -> int:
    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError:
            continue

        if not isinstance(req, dict):
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": None,
                    "error": {"code": -32600, "message": "Invalid Request: expected JSON object"},
                }
            )
            continue

        req_id = req.get("id")
        method = req.get("method", "")
        raw_params = req.get("params")
        if raw_params is not None and not isinstance(raw_params, dict):
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32602, "message": "Invalid params: expected JSON object"},
                }
            )
            continue
        params = raw_params or {}

        if method == "initialize":
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "protocolVersion": PROTOCOL_VERSION,
                        "capabilities": {"tools": {}},
                        "serverInfo": SERVER_INFO,
                    },
                }
            )
        elif method == "notifications/initialized":
            continue
        elif method == "tools/list":
            send_response({"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            tname = params.get("name", "")
            raw_targs = params.get("arguments")
            if raw_targs is not None and not isinstance(raw_targs, dict):
                send_response(
                    {
                        "jsonrpc": "2.0",
                        "id": req_id,
                        "error": {"code": -32602, "message": "Invalid tool arguments: expected JSON object"},
                    }
                )
                continue
            targs = raw_targs or {}
            try:
                res = handle_tool(tname, targs)
            except Exception as exc:
                res = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps(res, indent=2)}],
                        "isError": not res.get("ok", True),
                    },
                }
            )
        elif req_id is not None:
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32601, "message": f"Method not found: {method}"},
                }
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
