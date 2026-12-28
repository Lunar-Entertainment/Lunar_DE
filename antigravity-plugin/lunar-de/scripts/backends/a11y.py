"""Persistent AT-SPI2 worker client with watchdog respawn and X11 fallback."""

from __future__ import annotations

import atexit
import json
import select
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

from . import x11_fast
from .common import build_env, run_cmd

WORKER_PATH = Path(__file__).resolve().parent / "a11y_worker.py"

_LOCK = threading.Lock()
_PROC: subprocess.Popen[str] | None = None
_ENSURED_BUS = False


def ensure_a11y_enabled() -> bool:
    """Enable org.a11y.Status.IsEnabled=true (without starting screen reader) once lazily."""
    global _ENSURED_BUS
    if _ENSURED_BUS:
        return True
    _ENSURED_BUS = True

    def _enable_bg() -> None:
        run_cmd(
            [
                "gdbus", "call", "--session",
                "--dest", "org.a11y.Bus",
                "--object-path", "/org/a11y/bus",
                "--method", "org.freedesktop.DBus.Properties.Set",
                "org.a11y.Status", "IsEnabled", "<true>",
            ],
            timeout=2.0,
        )
        run_cmd(["gsettings", "set", "org.gnome.desktop.interface", "toolkit-accessibility", "true"], timeout=1.5)

    # Lunar DE session already enables AT-SPI2 at startup; run verification non-blocking
    threading.Thread(target=_enable_bg, name="a11y-ensure", daemon=True).start()
    return True


def shutdown_worker() -> None:
    global _PROC
    with _LOCK:
        proc = _PROC
        _PROC = None
    if proc is not None:
        try:
            proc.terminate()
            proc.wait(timeout=1.0)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass


atexit.register(shutdown_worker)


def _start_worker_locked(display: str | None = None) -> subprocess.Popen[str]:
    global _PROC
    env = build_env(display=display)
    proc = subprocess.Popen(
        [sys.executable, str(WORKER_PATH)],
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1,
    )
    if proc.stdout is None:
        proc.kill()
        raise RuntimeError("Failed to open a11y_worker stdout")
    ready, _, _ = select.select([proc.stdout], [], [], 3.0)
    if not ready:
        proc.kill()
        raise RuntimeError("a11y_worker timed out during startup")
    line = proc.stdout.readline().strip()
    if not line:
        proc.kill()
        raise RuntimeError("a11y_worker exited before ready")
    data = json.loads(line)
    if not data.get("ready"):
        proc.kill()
        raise RuntimeError(data.get("error") or "a11y_worker failed to initialize")
    _PROC = proc
    return proc


def _rpc(cmd: str, params: dict[str, Any] | None = None, *, timeout: float = 5.0, display: str | None = None) -> dict[str, Any]:
    global _PROC
    ensure_a11y_enabled()
    payload = json.dumps({"cmd": cmd, "params": params or {}}) + "\n"
    with _LOCK:
        proc = _PROC
        if proc is None or proc.poll() is not None:
            try:
                proc = _start_worker_locked(display=display)
            except Exception as exc:
                return {"ok": False, "error": str(exc)}
        try:
            assert proc.stdin is not None and proc.stdout is not None
            proc.stdin.write(payload)
            proc.stdin.flush()
            ready, _, _ = select.select([proc.stdout], [], [], timeout)
            if not ready:
                proc.kill()
                _PROC = None
                return {"ok": False, "error": f"AT-SPI2 call '{cmd}' timed out after {timeout}s (worker restarted)"}
            line = proc.stdout.readline()
            if not line:
                proc.kill()
                _PROC = None
                # Retry once on clean restart
                proc = _start_worker_locked(display=display)
                assert proc.stdin is not None and proc.stdout is not None
                proc.stdin.write(payload)
                proc.stdin.flush()
                ready, _, _ = select.select([proc.stdout], [], [], timeout)
                if not ready:
                    proc.kill()
                    _PROC = None
                    return {"ok": False, "error": f"AT-SPI2 retry '{cmd}' timed out"}
                line = proc.stdout.readline()
            return json.loads(line)
        except Exception as exc:
            if proc is not None:
                try:
                    proc.kill()
                except Exception:
                    pass
            _PROC = None
            return {"ok": False, "error": f"AT-SPI2 RPC error: {exc}"}


def status(display: str | None = None) -> dict[str, Any]:
    return _rpc("status", timeout=3.0, display=display)


def _inject_active_hint(params: dict[str, Any], display: str | None) -> dict[str, Any]:
    out = dict(params)
    if out.get("scope", "active") == "active" and not out.get("app"):
        act = x11_fast.get_active_window(display)
        if act:
            out.setdefault("active_title", act.get("title", ""))
            if act.get("pid"):
                out.setdefault("active_pid", act["pid"])
    return out


def ui_snapshot(
    *,
    scope: str = "active",
    app: str | None = None,
    query: str | None = None,
    role: str | None = None,
    only_interactive: bool = True,
    only_visible: bool = True,
    max_items: int = 80,
    max_depth: int = 14,
    fmt: str = "compact",
    timeout: float = 4.0,
    display: str | None = None,
) -> dict[str, Any]:
    params = _inject_active_hint(
        {
            "scope": scope,
            "app": app,
            "query": query,
            "role": role,
            "only_interactive": only_interactive,
            "only_visible": only_visible,
            "max_items": max_items,
            "max_depth": max_depth,
            "format": fmt,
            "deadline": max(0.8, timeout - 0.8),
        },
        display,
    )
    return _rpc("snapshot", params, timeout=timeout, display=display)


def ui_action(
    *,
    ref: str | None = None,
    query: str | None = None,
    role: str | None = None,
    app: str | None = None,
    index: int = 0,
    scope: str = "active",
    action: str = "click",
    value: float | None = None,
    button: str = "left",
    clicks: int = 1,
    display: str | None = None,
) -> dict[str, Any]:
    params = _inject_active_hint(
        {
            "ref": ref,
            "query": query,
            "role": role,
            "app": app,
            "index": index,
            "scope": scope,
            "action": action,
            "value": value,
        },
        display,
    )
    res = _rpc("do_action", params, timeout=4.0, display=display)
    if res.get("ok") and res.get("needs_x11_click") and res.get("center"):
        c = res["center"]
        clk = x11_fast.mouse_click(x=c["x"], y=c["y"], button=button, clicks=clicks, display=display)
        return {
            "ok": clk.get("ok", False),
            "method": "x11_fallback_click",
            "name": res.get("name"),
            "role": res.get("role"),
            "center": c,
            "duration_ms": res.get("duration_ms"),
            "error": clk.get("error"),
        }
    return res


def ui_set_text(
    text: str,
    *,
    ref: str | None = None,
    query: str | None = None,
    role: str | None = None,
    app: str | None = None,
    index: int = 0,
    scope: str = "active",
    clear: bool = True,
    enter: bool = False,
    display: str | None = None,
) -> dict[str, Any]:
    params = _inject_active_hint(
        {
            "ref": ref,
            "query": query,
            "role": role,
            "app": app,
            "index": index,
            "scope": scope,
            "text": text,
            "clear": clear,
        },
        display,
    )
    res = _rpc("set_text", params, timeout=4.5, display=display)
    if res.get("ok") and res.get("needs_x11_type") and res.get("center"):
        c = res["center"]
        x11_fast.mouse_click(x=c["x"], y=c["y"], display=display)
        time.sleep(0.03)
        if clear:
            x11_fast.key_press("ctrl+a", display=display)
            time.sleep(0.02)
        typed = x11_fast.key_type(text, enter=enter, display=display)
        return {
            "ok": typed.get("ok", False),
            "method": f"x11_fallback_{typed.get('method', 'type')}",
            "name": res.get("name"),
            "role": res.get("role"),
            "chars": len(text),
            "enter": enter,
            "error": typed.get("error"),
        }
    if res.get("ok") and enter:
        x11_fast.key_press("Return", display=display)
        res["enter"] = True
    return res


def ui_wait_for(
    *,
    query: str | None = None,
    role: str | None = None,
    app: str | None = None,
    scope: str = "active",
    condition: str = "exists",
    text_contains: str | None = None,
    timeout: float = 5.0,
    interval: float = 0.06,
    display: str | None = None,
) -> dict[str, Any]:
    params = _inject_active_hint(
        {
            "query": query,
            "role": role,
            "app": app,
            "scope": scope,
            "condition": condition,
            "text_contains": text_contains,
            "timeout": timeout,
            "interval": interval,
        },
        display,
    )
    return _rpc("wait_for", params, timeout=timeout + 1.5, display=display)
