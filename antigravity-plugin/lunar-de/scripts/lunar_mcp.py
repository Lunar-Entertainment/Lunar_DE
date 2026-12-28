#!/usr/bin/env python3
"""Unified Accessibility-First Lunar DE MCP Server (JSON-RPC 2.0 over stdio).

Combines Lunar DE native shell control and general PC automation into ONE fast server:
- Persistent pre-warmed AT-SPI2 accessibility worker (no screenshots needed for normal UI)
- Persistent in-process libX11 + libXtst client (~1-3 ms window/workspace/input calls)
- Compact [e1], [e2] text element refs with direct DoAction / EditableText execution
- Optional screenshot fallback strictly for canvas/3D/game apps without AT-SPI2
"""

from __future__ import annotations

import concurrent.futures
import json
import os
import sys
import time
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from backends import a11y, common, media_sys, x11_fast  # noqa: E402

PROTOCOL_VERSION = "2024-11-05"
SERVER_INFO = {"name": "lunar-de", "version": "2.1.0"}

TOOLS: list[dict[str, Any]] = [
    # --- 1. Accessibility-First UI (Fast, Zero Images) ---
    {
        "name": "ui_snapshot",
        "description": "Fast semantic UI tree via persistent AT-SPI2 worker (no screenshot!). Returns compact element refs like [e1] push button \"Save\" (x,y) [states] {actions} for ui_click / ui_set_text / ui_action.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "scope": {"type": "string", "enum": ["active", "app", "all"], "description": "Default 'active' (fastest — inspects only the active window)."},
                "app": {"type": "string", "description": "Optional app name substring."},
                "query": {"type": "string", "description": "Optional case-insensitive filter across name/text/description/role."},
                "role": {"type": "string", "description": "Optional role filter (e.g. 'button', 'entry', 'menu item', 'link', 'tab')."},
                "only_interactive": {"type": "boolean", "description": "Return only interactive/actionable controls (default true)."},
                "only_visible": {"type": "boolean", "description": "Skip hidden/offscreen nodes (default true)."},
                "max_items": {"type": "integer", "description": "Max elements returned (default 80, max 250)."},
                "max_depth": {"type": "integer", "description": "Max tree depth (default 14)."},
                "format": {"type": "string", "enum": ["compact", "json"], "description": "Default 'compact' (minimal tokens)."},
                "timeout": {"type": "number", "description": "Timeout seconds (default 4.0)."},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "ui_click",
        "description": "Click/activate an element via AT-SPI2 DoAction (no screenshot or cursor guessing!). Pass 'ref' from ui_snapshot (fastest) or semantic 'query'/'role'. Falls back to X11 click at exact element center if DoAction isn't exposed.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "ref": {"type": "string", "description": "Element ref from ui_snapshot, e.g. 'e3'."},
                "query": {"type": "string", "description": "Element name/text/description substring."},
                "role": {"type": "string", "description": "Optional role filter."},
                "app": {"type": "string"},
                "index": {"type": "integer", "description": "0-based match index when multiple match."},
                "scope": {"type": "string", "enum": ["active", "app", "all"]},
                "button": {"type": "string", "enum": ["left", "right", "middle"]},
                "clicks": {"type": "integer", "minimum": 1, "maximum": 5},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "ui_set_text",
        "description": "Set or append text directly in an editable widget via AT-SPI2 EditableText (instant, no screenshots). Falls back to X11 focus + paste/type if EditableText isn't exposed.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "text": {"type": "string"},
                "ref": {"type": "string"},
                "query": {"type": "string"},
                "role": {"type": "string"},
                "app": {"type": "string"},
                "index": {"type": "integer"},
                "scope": {"type": "string", "enum": ["active", "app", "all"]},
                "clear": {"type": "boolean", "description": "Replace existing text (default true)."},
                "enter": {"type": "boolean", "description": "Press Return afterwards (default false)."},
                "display": {"type": "string"},
            },
            "required": ["text"],
        },
    },
    {
        "name": "ui_action",
        "description": "Perform a semantic AT-SPI2 action (focus, toggle, expand, collapse, scroll_to, get_value, set_value, activate, press, or custom action name) on an element by ref or query.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "description": "Action verb (e.g. focus, toggle, expand, scroll_to, get_value, set_value, click)."},
                "ref": {"type": "string"},
                "query": {"type": "string"},
                "role": {"type": "string"},
                "app": {"type": "string"},
                "index": {"type": "integer"},
                "scope": {"type": "string", "enum": ["active", "app", "all"]},
                "value": {"type": "number", "description": "Numeric value for set_value."},
                "display": {"type": "string"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "ui_wait_for",
        "description": "Wait for a UI accessibility condition (exists, gone, focused, enabled, checked, selected, or text_contains) instead of blind sleeps.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {"type": "string"},
                "role": {"type": "string"},
                "app": {"type": "string"},
                "scope": {"type": "string", "enum": ["active", "app", "all"]},
                "condition": {"type": "string", "enum": ["exists", "showing", "gone", "focused", "enabled", "checked", "selected", "text_contains"]},
                "text_contains": {"type": "string"},
                "timeout": {"type": "number", "description": "Max wait seconds (default 5.0)."},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "ui_batch",
        "description": "Execute multiple fast UI/input steps in a single MCP round-trip (ui_click, ui_set_text, ui_action, ui_wait_for, key_press, key_type, mouse_click, window_action, launch_app, sleep).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "steps": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "op": {"type": "string"},
                            "args": {"type": "object"},
                        },
                        "required": ["op"],
                    },
                },
                "stop_on_error": {"type": "boolean", "description": "Abort remaining steps if one fails (default true)."},
                "display": {"type": "string"},
            },
            "required": ["steps"],
        },
    },
    # --- 2. Fast Context, Windows & Workspaces (In-Process libX11) ---
    {
        "name": "get_context",
        "description": "Fast one-shot text snapshot of the desktop: active window, open windows, monitors, workspaces, cursor, AT-SPI2 app list, audio volume/mute, and active media (no screenshot!).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "include_ui": {"type": "boolean", "description": "Also include a compact ui_snapshot of the active window (default false)."},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "list_windows",
        "description": "List open X11 windows with ID, title, WM_CLASS, PID, workspace, geometry, monitor, and active flag (~1-3 ms in-process libX11).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "include_hidden": {"type": "boolean"},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "window_action",
        "description": "Control a window via in-process EWMH/X11 (focus, close, kill, minimize, maximize, unmaximize, fullscreen, always_on_top, snap_left, snap_right, top/bottom/corner snaps, center, fill, move, resize, move_to_workspace, move_to_monitor).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "string", "description": "Window ID, hex ID, 'active', or title/WM_CLASS substring."},
                "action": {"type": "string"},
                "x": {"type": "integer"},
                "y": {"type": "integer"},
                "width": {"type": "integer"},
                "height": {"type": "integer"},
                "workspace": {},
                "monitor": {"type": "string"},
                "follow": {"type": "boolean"},
                "display": {"type": "string"},
            },
            "required": ["target", "action"],
        },
    },
    {
        "name": "switch_workspace",
        "description": "Switch active Lunar DE virtual workspace (1..N, 'next', or 'prev').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "workspace": {"description": "1-based number, 'next', or 'prev'."},
                "display": {"type": "string"},
            },
            "required": ["workspace"],
        },
    },
    {
        "name": "move_window_to_workspace",
        "description": "Move a window to a virtual workspace (1..N) or 'sticky' across all workspaces.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "workspace": {},
                "window_id": {"type": "string"},
                "target": {"type": "string"},
                "follow": {"type": "boolean"},
                "display": {"type": "string"},
            },
            "required": ["workspace"],
        },
    },
    {
        "name": "launch_app",
        "description": "Launch an installed desktop app by name/keyword with AT-SPI2 accessibility enabled.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "name": {"type": "string"},
                "display": {"type": "string"},
            },
            "required": ["name"],
        },
    },
    # --- 3. Fast Input & Clipboard (In-Process libXtst + lunar-win) ---
    {
        "name": "send_input",
        "description": "Fast keyboard/mouse input via in-process libXtst (keys, hold, text, click, move, drag, scroll, button down/up), or non-focus-stealing background input via lunar-win when 'target' is set.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "string", "description": "Optional background window title/WM_CLASS/XID (uses lunar-win)."},
                "key": {"type": "string", "description": "Key chord like 'ctrl+l', 'Return', 'alt+Tab', 'super+Left'."},
                "repeat": {"type": "integer"},
                "hold_seconds": {"type": "number"},
                "text": {"type": "string"},
                "paste": {"type": "boolean"},
                "enter": {"type": "boolean"},
                "click_x": {"type": "number"},
                "click_y": {"type": "number"},
                "button": {"type": "string", "enum": ["left", "right", "middle", "back", "forward"]},
                "clicks": {"type": "integer"},
                "modifiers": {"type": "array", "items": {"type": "string"}},
                "move_x": {"type": "number"},
                "move_y": {"type": "number"},
                "relative": {"type": "boolean"},
                "smooth": {"type": "boolean"},
                "drag": {
                    "type": "object",
                    "properties": {
                        "x1": {"type": "number"},
                        "y1": {"type": "number"},
                        "x2": {"type": "number"},
                        "y2": {"type": "number"},
                        "duration": {"type": "number"},
                    },
                },
                "scroll_direction": {"type": "string", "enum": ["up", "down", "left", "right"]},
                "scroll_steps": {"type": "integer"},
                "mouse_button_action": {"type": "string", "enum": ["down", "up"]},
                "monitor": {"type": "string"},
                "mode": {"type": "string", "enum": ["auto", "mpx", "sendevent", "focus"]},
                "display": {"type": "string"},
            },
        },
    },
    {
        "name": "clipboard",
        "description": "Read, write, or clear the X11 clipboard.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["get", "set", "clear"]},
                "text": {"type": "string"},
                "selection": {"type": "string", "enum": ["clipboard", "primary", "secondary"]},
                "display": {"type": "string"},
            },
            "required": ["action"],
        },
    },
    # --- 4. Audio & Media ---
    {
        "name": "audio_control",
        "description": "Control PipeWire/PulseAudio master volume, mute, microphone, devices, and per-app audio streams.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["status", "set", "mute", "mic_mute", "set_mic_volume", "list_apps", "set_app_volume", "set_app_mute", "list_devices", "set_sink"],
                },
                "percent": {"type": "integer"},
                "delta": {"type": "integer"},
                "mute": {"type": "boolean"},
                "target": {"type": "string", "description": "App name, stream_id, or sink name."},
            },
            "required": ["action"],
        },
    },
    {
        "name": "media_control",
        "description": "Control MPRIS media players (status, list_players, play, pause, play_pause, stop, next, previous, seek).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["status", "list_players", "play", "pause", "play_pause", "stop", "next", "previous", "seek"]},
                "player": {"type": "string"},
                "seek_seconds": {"type": "number"},
            },
            "required": ["action"],
        },
    },
    # --- 5. Lunar DE Native Shell Controls ---
    {
        "name": "set_wallpaper",
        "description": "List or switch static wallpapers ('list', keyword, path, 'CYCLE_ALL') or live wallpapers ('live:list', 'live:<id|keyword|path|url>', 'live:off').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {"type": "string"},
                "display": {"type": "string"},
            },
            "required": ["query"],
        },
    },
    {
        "name": "set_bar_layout",
        "description": "Switch Lunar DE panel layout live.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "layout": {"type": "string", "enum": ["top", "taskbar", "taskbar-top", "floating-dock", "classic-bottom", "compact-bottom"]},
                "display": {"type": "string"},
            },
            "required": ["layout"],
        },
    },
    {
        "name": "lunar_settings",
        "description": "Get or set keys in ~/.config/lunar-de/settings.ini and live-reload lunar-wm / lunar-panel.",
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
        "name": "lunar_desktop_tools",
        "description": "Control Lunar DE subsystems: gemini_live (status/start/stop/toggle/toggle_vision/send_prompt), connect (status/pair-info/start/stop/rotate-pin), sandbox (scenarios/start/run/status/reset/stop), capture (screen/area/record/record-area/stop), or notify.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "tool": {"type": "string", "enum": ["gemini_live", "connect", "sandbox", "capture", "notify"]},
                "action": {"type": "string"},
                "prompt": {"type": "string"},
                "scenario": {"type": "string"},
                "monitors": {"type": "integer"},
                "latest_only": {"type": "boolean"},
                "title": {"type": "string"},
                "body": {"type": "string"},
                "urgency": {"type": "string", "enum": ["low", "normal", "critical"]},
                "display": {"type": "string"},
            },
            "required": ["tool", "action"],
        },
    },
    # --- 6. System, Files, Shell & Power ---
    {
        "name": "system_control",
        "description": "System telemetry & utilities: stats, shell, processes, kill_process, services, network, files_list, file_trash, open_path, audit_log, lock, logout/suspend/reboot/shutdown (confirm=true required for power/logout).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["stats", "shell", "processes", "kill_process", "services", "network", "files_list", "file_trash", "open_path", "audit_log", "lock", "logout", "suspend", "reboot", "shutdown"],
                },
                "command": {"type": "string"},
                "cwd": {"type": "string"},
                "timeout": {"type": "number"},
                "background": {"type": "boolean"},
                "query": {"type": "string"},
                "pid": {"type": "integer"},
                "name": {"type": "string"},
                "force": {"type": "boolean"},
                "service_action": {"type": "string", "enum": ["list", "status", "start", "stop", "restart"]},
                "unit": {"type": "string"},
                "user": {"type": "boolean"},
                "path": {"type": "string"},
                "limit": {"type": "integer"},
                "confirm": {"type": "boolean"},
                "display": {"type": "string"},
            },
            "required": ["action"],
        },
    },
    # --- 7. Fallback Screenshot (Strictly Opt-In) ---
    {
        "name": "take_screenshot",
        "description": "Fallback screenshot capture (maim/ffmpeg). Prefer ui_snapshot / ui_click (AT-SPI2) first — use take_screenshot only for raw canvas/3D/game apps or when the user explicitly requests an image.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "monitor": {"type": "string"},
                "window": {"type": "string"},
                "grid": {"type": "boolean"},
                "grid_step": {"type": "integer"},
                "show_cursor": {"type": "boolean"},
                "format": {"type": "string", "enum": ["png", "jpeg"]},
                "quality": {"type": "integer"},
                "max_width": {"type": "integer"},
                "include_image": {"type": "boolean"},
                "output_path": {"type": "string"},
                "display": {"type": "string"},
            },
        },
    },
]


def _run_batch(steps: list[dict[str, Any]], stop_on_error: bool, display: str | None) -> dict[str, Any]:
    t0 = time.monotonic()
    results: list[dict[str, Any]] = []
    ok_all = True
    for idx, step in enumerate(steps):
        op = str(step.get("op", "")).strip()
        sargs = dict(step.get("args") or {})
        if display and "display" not in sargs:
            sargs["display"] = display
        if op == "sleep":
            secs = max(0.01, min(10.0, float(sargs.get("seconds", 0.2))))
            time.sleep(secs)
            res: dict[str, Any] = {"ok": True, "slept": secs}
        elif op in {"key_press", "key_type", "mouse_click"}:
            if op == "key_press":
                res = x11_fast.key_press(str(sargs.get("key", "")), int(sargs.get("repeat", 1)), display=sargs.get("display"))
            elif op == "key_type":
                res = x11_fast.key_type(str(sargs.get("text", "")), paste=bool(sargs.get("paste", False)), enter=bool(sargs.get("enter", False)), display=sargs.get("display"))
            else:
                res = x11_fast.mouse_click(x=sargs.get("x"), y=sargs.get("y"), button=str(sargs.get("button", "left")), clicks=int(sargs.get("clicks", 1)), display=sargs.get("display"))
        else:
            res = handle_tool(op, sargs)
        results.append({"step": idx, "op": op, "result": res})
        if not res.get("ok", False):
            ok_all = False
            if stop_on_error:
                break
    return {
        "ok": ok_all,
        "completed": len(results),
        "total": len(steps),
        "duration_ms": round((time.monotonic() - t0) * 1000, 1),
        "results": results,
    }


def handle_tool(name: str, args: dict[str, Any]) -> dict[str, Any]:
    disp = common.resolve_display(args.get("display"))

    if name == "ui_snapshot":
        return a11y.ui_snapshot(
            scope=str(args.get("scope", "active")),
            app=args.get("app"),
            query=args.get("query"),
            role=args.get("role"),
            only_interactive=bool(args.get("only_interactive", True)),
            only_visible=bool(args.get("only_visible", True)),
            max_items=int(args.get("max_items", 80)),
            max_depth=int(args.get("max_depth", 14)),
            fmt=str(args.get("format", "compact")),
            timeout=float(args.get("timeout", 4.0)),
            display=disp,
        )

    if name == "ui_click":
        return a11y.ui_action(
            ref=args.get("ref"),
            query=args.get("query"),
            role=args.get("role"),
            app=args.get("app"),
            index=int(args.get("index", 0)),
            scope=str(args.get("scope", "active")),
            action="click",
            button=str(args.get("button", "left")),
            clicks=int(args.get("clicks", 1)),
            display=disp,
        )

    if name == "ui_set_text":
        return a11y.ui_set_text(
            str(args.get("text", "")),
            ref=args.get("ref"),
            query=args.get("query"),
            role=args.get("role"),
            app=args.get("app"),
            index=int(args.get("index", 0)),
            scope=str(args.get("scope", "active")),
            clear=bool(args.get("clear", True)),
            enter=bool(args.get("enter", False)),
            display=disp,
        )

    if name == "ui_action":
        return a11y.ui_action(
            ref=args.get("ref"),
            query=args.get("query"),
            role=args.get("role"),
            app=args.get("app"),
            index=int(args.get("index", 0)),
            scope=str(args.get("scope", "active")),
            action=str(args.get("action", "click")),
            value=args.get("value"),
            display=disp,
        )

    if name == "ui_wait_for":
        return a11y.ui_wait_for(
            query=args.get("query"),
            role=args.get("role"),
            app=args.get("app"),
            scope=str(args.get("scope", "active")),
            condition=str(args.get("condition", "exists")),
            text_contains=args.get("text_contains"),
            timeout=float(args.get("timeout", 5.0)),
            display=disp,
        )

    if name == "ui_batch":
        return _run_batch(list(args.get("steps") or []), bool(args.get("stop_on_error", True)), disp)

    if name == "get_context":
        t0 = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            f_a11y = pool.submit(a11y.status, disp)
            f_audio = pool.submit(media_sys.audio_control, "status")
            f_media = pool.submit(media_sys.media_control, "status")
            wins = x11_fast.list_windows(disp)
            act = x11_fast.get_active_window(disp)
            ws = x11_fast.get_workspaces(disp)
            mons = common.list_monitors(disp)
            cur = x11_fast.get_cursor(disp)
            a11y_st = f_a11y.result()
            audio_st = f_audio.result()
            media_st = f_media.result()
        ctx: dict[str, Any] = {
            "ok": True,
            "display": disp,
            "workspace": ws,
            "active_window": act,
            "windows": wins.get("windows", []),
            "monitors": mons,
            "cursor": cur,
            "a11y": a11y_st,
            "audio": audio_st,
            "media": media_st,
        }
        if args.get("include_ui"):
            ctx["ui"] = a11y.ui_snapshot(scope="active", display=disp)
        ctx["duration_ms"] = round((time.monotonic() - t0) * 1000, 1)
        return ctx

    if name == "list_windows":
        return x11_fast.list_windows(disp, include_hidden=bool(args.get("include_hidden", False)))

    if name == "window_action":
        return x11_fast.window_action(
            args.get("target"),
            str(args.get("action", "focus")),
            x=args.get("x"),
            y=args.get("y"),
            width=args.get("width"),
            height=args.get("height"),
            workspace=args.get("workspace"),
            monitor=args.get("monitor"),
            follow=bool(args.get("follow", False)),
            display=disp,
        )

    if name == "switch_workspace":
        return x11_fast.switch_workspace(args.get("workspace"), display=disp)

    if name == "move_window_to_workspace":
        return x11_fast.move_window_to_workspace(
            args.get("workspace"),
            window_id=args.get("window_id"),
            target=args.get("target"),
            follow=bool(args.get("follow", False)),
            display=disp,
        )

    if name == "launch_app":
        return media_sys.launch_app(str(args.get("name", "")), display=disp)

    if name == "send_input":
        target = str(args.get("target") or "").strip()
        if target:
            return x11_fast.send_background_input(
                target,
                key=args.get("key"),
                hold_seconds=args.get("hold_seconds"),
                text=args.get("text"),
                enter=bool(args.get("enter", False)),
                click_x=int(args["click_x"]) if args.get("click_x") is not None else None,
                click_y=int(args["click_y"]) if args.get("click_y") is not None else None,
                mode=str(args.get("mode") or "auto"),
                display=disp,
            )
        results: dict[str, Any] = {"ok": True, "display": disp}
        if args.get("mouse_button_action"):
            r = x11_fast.mouse_button(str(args["mouse_button_action"]), str(args.get("button", "left")), display=disp)
            results["mouse_button"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("drag"):
            d = args["drag"]
            r = x11_fast.mouse_drag(d["x1"], d["y1"], d["x2"], d["y2"], button=str(args.get("button", "left")), duration=float(d.get("duration", 0.25)), monitor=args.get("monitor"), display=disp)
            results["drag"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("move_x") is not None and args.get("move_y") is not None:
            r = x11_fast.mouse_move(args["move_x"], args["move_y"], relative=bool(args.get("relative", False)), smooth=bool(args.get("smooth", False)), monitor=args.get("monitor"), display=disp)
            results["move"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("click_x") is not None and args.get("click_y") is not None:
            r = x11_fast.mouse_click(x=args["click_x"], y=args["click_y"], button=str(args.get("button", "left")), clicks=int(args.get("clicks", 1)), modifiers=args.get("modifiers"), monitor=args.get("monitor"), display=disp)
            results["click"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("scroll_direction"):
            r = x11_fast.mouse_scroll(str(args["scroll_direction"]), int(args.get("scroll_steps", 3)), monitor=args.get("monitor"), display=disp)
            results["scroll"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("key"):
            if args.get("hold_seconds") is not None and float(args["hold_seconds"]) > 0:
                r = x11_fast.key_hold(str(args["key"]), float(args["hold_seconds"]), display=disp)
            else:
                r = x11_fast.key_press(str(args["key"]), int(args.get("repeat", 1)), display=disp)
            results["key"] = r
            if not r.get("ok"):
                results["ok"] = False
        if args.get("text") or args.get("enter"):
            r = x11_fast.key_type(str(args.get("text") or ""), paste=bool(args.get("paste", False)), enter=bool(args.get("enter", False)), display=disp)
            results["type"] = r
            if not r.get("ok"):
                results["ok"] = False
        return results

    if name == "clipboard":
        return media_sys.clipboard_op(str(args.get("action", "get")), str(args.get("text", "")), str(args.get("selection", "clipboard")), display=disp)

    if name == "audio_control":
        return media_sys.audio_control(
            str(args.get("action", "status")),
            percent=args.get("percent"),
            mute=args.get("mute"),
            target=args.get("target"),
            delta=args.get("delta"),
        )

    if name == "media_control":
        return media_sys.media_control(
            str(args.get("action", "status")),
            player=args.get("player"),
            seek_seconds=args.get("seek_seconds"),
        )

    if name == "set_wallpaper":
        return media_sys.set_wallpaper(str(args.get("query", "")), display=disp)

    if name == "set_bar_layout":
        return media_sys.set_bar_layout(str(args.get("layout", "top")), display=disp)

    if name == "lunar_settings":
        return media_sys.lunar_settings(str(args.get("action", "get")), key=str(args.get("key", "")), value=str(args.get("value", "")), display=disp)

    if name == "lunar_desktop_tools":
        return media_sys.lunar_desktop_tools(str(args.get("tool", "")), str(args.get("action", "")), args, display=disp)

    if name == "system_control":
        return media_sys.system_control(str(args.get("action", "stats")), args, display=disp)

    if name == "take_screenshot":
        return media_sys.take_screenshot(
            monitor=args.get("monitor"),
            window=args.get("window"),
            grid=bool(args.get("grid", False)),
            grid_step=int(args.get("grid_step", 100)),
            show_cursor=bool(args.get("show_cursor", False)),
            fmt=str(args.get("format", "png")),
            quality=int(args.get("quality", 85)),
            max_width=int(args.get("max_width", 1400)),
            include_image=bool(args.get("include_image", True)),
            output_path=args.get("output_path"),
            display=disp,
        )

    return {"ok": False, "error": f"Unknown tool: {name}"}


def send_response(msg: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(msg, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def main() -> int:
    # Ensure accessibility env inside server process
    os.environ["NO_AT_BRIDGE"] = "0"
    os.environ["GTK_A11Y"] = "atspi"
    os.environ["QT_ACCESSIBILITY"] = "1"
    os.environ["ACCESSIBILITY_ENABLED"] = "1"

    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError:
            continue

        if not isinstance(req, dict):
            send_response({"jsonrpc": "2.0", "id": None, "error": {"code": -32600, "message": "Invalid Request"}})
            continue

        req_id = req.get("id")
        method = req.get("method", "")
        params = req.get("params") or {}
        if not isinstance(params, dict):
            send_response({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32602, "message": "Invalid params"}})
            continue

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
            tname = str(params.get("name", ""))
            targs = params.get("arguments") or {}
            if not isinstance(targs, dict):
                send_response({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32602, "message": "Invalid tool arguments"}})
                continue
            t0 = time.monotonic()
            try:
                res = handle_tool(tname, targs)
            except Exception as exc:
                res = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
            dur_ms = (time.monotonic() - t0) * 1000
            inline_img = res.pop("_inline_image", None)
            common.log_audit(tname, targs, bool(res.get("ok", True)), dur_ms, res.get("error"))
            content: list[dict[str, Any]] = [{"type": "text", "text": json.dumps(res, separators=(",", ":"))}]
            if inline_img and inline_img.get("data"):
                content.append({"type": "image", "data": inline_img["data"], "mimeType": inline_img.get("mimeType", "image/png")})
            send_response(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": content,
                        "isError": not res.get("ok", True),
                    },
                }
            )
        elif req_id is not None:
            send_response({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32601, "message": f"Method not found: {method}"}})
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
